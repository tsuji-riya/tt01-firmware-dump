# TT01 (Hi3798CV200 / bigfish, kernel 4.9.44) — CVE-2019-2215 root 調査記録

対象: HUAWEI MediaQ M380-60 / ドコモ TT01、Android 8.0.0、armv7l、SELinux Enforcing、
パッチ 2019-02-05、ビルド 1.1.93.107。adb 接続先 192.168.1.191:5555、shell=uid 2000。

## 到達点サマリ
- ✅ ファイル単位のファーム本体ダンプ（/system・/vendor、約3,000ファイル、ハッシュ照合済み）
- ✅ exploit チェーンの offset 解析と read-only 実証（wait=0x50 / task=0x130、reclaim 100%、task leak 100%）
- ❌ root（phase2 = カーネル内部レイアウト依存の壁で決定的にフリーズ）
- ❌ 生パーティションの bit-exact ダンプ、Linux 化（どちらも root が前提）

---

## 1. ファイル単位ダンプ（達成）
- パーティション: eMMC 14.6GB。system=mmcblk0p16(1.5GB,使用0.9GB)、vendor=p19(512MB)、data=p22。
  /product /odm /oem は無し。`/dev/block/platform/*/by-name` も無し。
- 端末側 tar は toybox の挙動で壊れたため、`adb pull` をファイル単位・並列で実施。
  取得 3,020 / 3,062、失敗 35（shell 権限で読めない: toybox, vold, netd, keystore,
  vendor/build.prop, vendor/etc/init.bigfish.sh 等。一覧 = failed.txt）。
- サンプル照合一致: build.prop / framework.jar / libc.so の SHA-256 が端末側と一致。
- 保存先: dump/files/ 。bit-exact ではなく、boot/recovery/modem/userdata は含まない。

## 2. カーネル情報の確定（モジュールから、端末ノータッチ）
- vendor/lib/modules の .ko vermagic = `4.9.44_hi3798cv2x SMP preempt modversions ARMv7 p2v8`。
- lockdep / spinlock-debug は OFF（どの .ko にもデバッグロック系シンボル参照なし）→ 構造体は最小レイアウト。
- binder は android-4.9-o の rework 版（Oreo/Treble 要件）。ソース: aosp-mirror kernel_common `e324565`。

## 3. オフセット確定（当初の壁＝解決）
- 計算（binder_offset.py、自己検証付き、ARM32・デバッグ無し）:
  - **offsetof(binder_thread, wait) = 0x50**（wait.lock@0x50, wait.task_list@0x54）。
  - mainline 4.9.44 なら 0x2c だが、Treble 要件で不採用。
- binder_stats = (br18+bc19+7+7)*4 = 204B(0xCC)（uapi binder.h の BR/BC 番号から厳密化）。
  binder_thread 末尾: wait@0x50, stats@0x5c, tmp_ref@0x128, is_dead@0x12c, **task@0x130**、sizeof=0x134。
- 実測（bb_leak、読み取り専用・カーネル書き込みゼロ）:
  - WQ=0x54 → 288B 全ゼロ（前回の「全ゼロ」。4バイト高く task_list を指していた）。
  - WQ=0x50 → 実カーネルヒープポインタ（~0xd4bbc2xx）を leak。**0x50 が正しい**と確定。
  - リークのバイト列が計算レイアウトと field 単位で一致（is_dead=1、**task=0xd4431800**）。
  - カーネル VA 基底は約 0xd4000000（bb_leak の候補検出が空だったのは 0xc0000000 前提マスクのため）。
- reclaim 信頼性: bb_leak WQ=0x50 を20回 → 20/20 成功、端末も生存。**reclaim ほぼ 100%**。

## 4. root 書き込み段（試行 → 決定的にフリーズ）
- stageB3_root（非 stripped）。関数: leak_phase1 / leak_phase2_stack / clobber_data / kread / kwrite。
  フラグ: --selftest-write --probe --no-shell --no-dump --dump --base --size。
- 試行1 `--selftest-write`: leak gate 通過(task=0xd4737800)後にフリーズ。adbd は生きるが shell 起動不可(rc=124)。
  逆アセンブル: selftest は leak_phase1→clobber_data で phase2 を飛ばす（誤アドレスへ addr_limit 書き込み→フリーズ）。
- 試行2 フル root `--no-dump --no-shell`: phase1 OK(task=0xde4b9200) → **phase2(leak task->stack) attempt1 でフリーズ**。
- 試行3 同上を再実行: phase1 OK(task=0xd6669e00) → **同じく phase2 attempt1 でフリーズ**。
  → **フリーズは決定的**（運ではない）。毎回同じ場所。
- leak_phase2_stack 解析: 単一の task->stack オフセットノブではなく、iovec 配列の再 spray/再 leak。
  baked-in 定数は iovec サイズ(#0x1000,#0x8000,#0x130,#124,#128)。オフセットの env/引数指定なし。

## 5. 結論（壁）
- phase2 はこのカーネルの task_struct / thread_info レイアウト（おそらく wake 関数の TEXT アドレスも）を
  前提にするが、その値は kallsyms / vmlinux / カーネルソースが無いと取得できない。
- そのソースは公開物なし＋GPL 請求は拒否済み。config.gz / kallsyms / カーネルイメージは端末から読めない。
- よって root は、計算でも read-only leak でも埋められない情報不足で停止。当てずっぽうは決定的フリーズにより
  ほぼ無駄撃ちと実測で確認。root が前提の生ダンプ・Linux 化も到達不可。
- 仮に root できても Linux 化にはセキュアブート（未確認、同系 Hi3798 で署名検証ありの前例）の壁が残る。

## 残る現実的ルート（いずれも本セッションのソフトだけでは完結しない）
- ハードウェア: UART で U-Boot/bootargs/署名検証の有無を確認、または eMMC 直読みでカーネル吸い出し
  （→ task_struct レイアウト確定 → phase2 修正）。※以前「ハードは無し」との方針。
- 同型機の GPL ソース/ダンプが将来入手できれば phase2 のオフセット確定が可能。

## 生成物
- dump/files/ … /system・/vendor のファイル群（約3,000）
- dump/failed.txt … 読めなかった35ファイル
- dump/binder_offset.py … オフセット計算（自己検証付き）
- dump/findings.md … 本記録
- 端末 /data/local/tmp に既存の exploit 一式（bb_leak, stageB3_root ほか）と leak.bin が残置。
