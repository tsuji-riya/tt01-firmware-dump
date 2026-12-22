# TT01 (Hi3798CV200 / bigfish, kernel 4.9.44) — CVE-2019-2215 root 調査記録

対象: ドコモ TT01、Android 8.0.0、armv7l、SELinux Enforcing、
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

## Mali GPU 経路（有望・調査中）— カーネルオフセット不要
- GPU = Mali-T720 (t72x, Midgard)。ドライバ = `mali_kbase`。/dev/mali0 = crw-rw-rw-（誰でも開ける）。
- ユーザーランド DDK バージョン = **Midgard "r21p0-01rel0"**（libGLES_mali.so より）。カーネルドライバも ≈r21p0。
- 適用判定: CVE-2021-28664（r8p0〜r30p0）= 該当✓ / CVE-2022-38181（r4p0〜r32p0）= 該当✓。
  どちらも Mali kbase の脆弱性で **kallsyms/vmlinux 不要** → binder 経路の壁を回避できる。
- 公開 PoC あり（GHSL-2022-054、GitHub blog "Pwning Pixel 6 with a leftover patch"、FireTV Cube 移植版など）。
- SELinux: /dev/mali0 を shell が open しても mali の avc 拒否は出ず（shell→mali_device は概ね許可の見込み。
  確証は version-check ioctl を叩く小バイナリが必要）。
- ビルド課題: この Mac に ARM クロスコンパイラ/NDK 無し（Apple clang は arm64-darwin のみ）。
  proot rootfs(/data/local/tmp/linux)にも gcc/clang 無し。既存 exploit は別環境で ARM Linux static(EABI5) 
  クロスビルド済み。→ NDK(~1GB) か musl-cross を用意する必要。
- PoC 事情: arm32 Mali-T720(Midgard) 向けの公開 PoC は見当たらない（公開は arm64 Pixel / 特定タブレット向け）。
  → 研究記事(GHSL/Project Zero)を元に、この GPU/アーキへ exploit を移植・新規開発する大作業。成功は不確実。
- 妥当な最初のマイルストーン: ツールチェーン用意 → /dev/mali0 open + KBASE_IOCTL_VERSION_CHECK の最小プローブを
  ビルド＆実行（shell から GPU ドライバと会話できるか＝全前提の確定。exploit ではない安全な検証）。

### プローブ結果（実施）— ビルド経路確立＋SELinux 関門を発見
- ツールチェーン: brew messense/macos-cross-toolchains。glibc(gnueabihf) は「kernel too old」(min 5.10 > 端末4.9)で起動不可。
  **musl(arm-unknown-linux-musleabihf) 静的ビルドが 4.9 端末で動作**（既存 exploit が GNU/Linux static だったのと同じ形式）。
- mali ioctl 定義: Midgard 新API。KBASE_IOCTL_TYPE=0x80、VERSION_CHECK=_IOWR(0x80,0,{u16 major,u16 minor})、
  SET_FLAGS=_IOW(0x80,1,{u32})。ヘッダは rockchip midgard から取得（mali/mali_kbase_ioctl.h）。
- 実行結果: **open /dev/mali0 → EACCES。avc: denied {read write} ... scontext=u:r:shell:s0 tcontext=mali_device
  tclass=chr_file permissive=0**。→ **SELinux が shell→mali を禁止。exploit は untrusted_app(アプリ)で走らせる必要。**
- 次の関門: 最小 APK を作り、同梱した native exploit を app が exec（exec 後は untrusted_app ドメイン＝mali 可）。
  → Android SDK build-tools（aapt/apksigner/署名鍵/android.jar）が必要。
- 生成物: mali/mali_probe.c, mali/mali_probe_musl（static ARM、端末で動作確認済み）, mali/mali_kbase_ioctl.h。

### APK 経路（着手）— advisor 助言を反映
- サードパーティ/デバッグ可能アプリは 0 件（pm list packages -3 空）→ run-as 用に自前 debuggable APK が必要。
- 方針（advisor）: Java/dex 不要の **manifest-only APK**（hasCode=false, debuggable=true）→ install →
  `run-as com.tt01.mali` でアプリ(untrusted_app)ドメインの shell → バイナリは stdin 経由で投入し exec。
  これで「どのアプリドメインが mali 可か」「ioctl allowlist(allowxperm) で kbase コマンドが弾かれないか」を実証で確定。
- /sepolicy はバイナリ(433KB)。mac で setools 不可（libsepol 依存）→ ポリシー手解析はせず実証テストで判断。
- ツール状況: JDK17 OK(/opt/homebrew/opt/openjdk@17)、sdkmanager OK。build-tools/platform/aapt2/apksigner は未取得
  → sdkmanager で取得＝**ライセンス同意が必要（ユーザー実施）**。NDK は不要（musl バイナリを run-as で exec）。
- 生成物: mali/AndroidManifest.xml, mali/build_apk.sh（aapt2 link→zipalign→apksigner→install）, mali/run_in_app.sh。
- 留意: Android 8.0 は untrusted_app が app_data_file を exec 可（O は W^X 前）＝run-as 配下で musl バイナリ実行可の見込み。
  targetSdk は 26（API26 端末→untrusted_app）。run-as の id -Z でドメイン確認し必要なら調整。

### ★足場確立（実証成功）— 2026-12-19
- APK(com.tt01.mali) install 成功。`run-as com.tt01.mali id -Z` → **u:r:untrusted_app:s0:c512,c768**。
- run-as のデータディレクトリ /data/data/com.tt01.mali は書込・chmod・exec 可（musl バイナリを exec できる）。
  注意: `adb shell run-as PKG sh -c "..."` は adb が引数再分割するため -c ペイロードは単一引用符で囲む
  （run_in_app.sh 参照）。
- **プローブ(アプリドメイン)結果: open /dev/mali0 ok / VERSION_CHECK ret=0 → kernel UK version = 11.0 /
  SET_FLAGS ret=0 / avc 拒否なし。** → untrusted_app から kbase と完全ハンドシェイク可。ioctl allowlist は
  VERSION_CHECK/SET_FLAGS を通す（exploit 必要 ioctl も通る見込み、要個別確認）。
- カーネル UK version = 11.0（userspace の r21p0 とは別指標。CVE 選定・修正差分照合はこの 11.0 基準で）。
- 足場スクリプト: build_apk.sh（ビルド～install）, run_in_app.sh（stdin 経由で run-as 実行）。再現可能。

### 次フェーズ（本体 exploit 移植）
- CVE 選定: CVE-2021-28664 / CVE-2022-38181 の修正コミット差分を UK11.0/この driver に照合して決める（advisor: arm64 Pixel PoC から始めない）。
- プローブ拡張で GET_GPUPROPS（GPU id=T720 と arch rev 確認）と exploit 必要 ioctl（MEM_ALLOC/MEM_IMPORT/JOB_SUBMIT 等）が allowlist を通るか実証してから移植着手。

### ★プローブv2 結果（実証）— GPU 確定＋攻撃面オープン
- GET_GPUPROPS: **PRODUCT_ID=0x720（Mali-T720）, MAJOR/MINOR_REV=1/1, RAW_GPU_ID=0x7201010**（= T720 r1p1）。
- **MEM_ALLOC ok（gpu_va=0x102000000, flags=0xf）, MEM_QUERY ok**。avc 拒否なし。
  → exploit 必須の allocator ioctl（MEM_ALLOC=nr5, MEM_QUERY=nr6）は untrusted_app から通る。ioctl allowlist は攻撃面を塞いでいない。
- 生成物: mali/mali_probe2.c, mali/mali_probe2（static ARM, 動作確認済み）。

### ★CVE 選定（決定）
- バージョン範囲（WebSearch 複数ソース）: **CVE-2021-28664 / CVE-2021-28663 は Midgard r8p0〜r30p0 該当・r31p0 で修正**
  → 我々の r21p0 は両方とも範囲内。CVE-2022-38181 は fix r40p0（JIT/evictable UAF + reclaim レース依存で最難・最後）。
- **入口は対の CVE-2021-28663（カーネルメモリ・リーク）に決定**。理由: 公開 PoC（github lntrx/CVE-2021-28663）が存在し、
  手順が短くノーレース、使う ioctl（MEM_ALLOC=5, MEM_ALIAS=21, MEM_FLAGS_CHANGE=23）番号は我々のヘッダと一致、
  カーネルオフセット/シンボル不要。これで**カーネルアドレスをリーク→これまで欠けていたオフセットを自前で導出**できる
  （binder 経路の壁＝シンボル欠如を解消）。
- lntrx PoC 手順: VERSION_CHECK→SET_FLAGS→mmap(MAP_TRACKING_HANDLE=3<<12)→MEM_ALLOC(SAME_VA|PROT_*, va=commit=0xa0000000>>12)
  →mmap(gpu_va)→MEM_ALIAS(nents=1, stride=ALLOC>>12, info→gpu_va)→MEM_FLAGS_CHANGE(MODIFIABLE|DONT_NEED)
  →mmap(alias, PROT_READ)→0xffffff8000000000 マスクで 64bit 値スキャン→dump。
  フラグ: DONT_NEED=1<<17, SAME_VA=1<<13, PROT_CPU_RD/WR=1/2, PROT_GPU_RD/WR=4/8。
- **移植課題（32bit 化）**: PoC は arm64（マスク 0xffffff80_00000000、8B ストライド、mali_poc_64）。32bit では
  カーネル VA マスク（実機の KVA base≈0xd400_0000 を既知、下記）とポインタ幅を 32bit スキャナに作り替える。
  struct レイアウト/フラグは我々の mali_kbase_ioctl.h で検証（MEM_ALIAS=21, MEM_FLAGS_CHANGE=23 の struct 要確認）。
- その後 **CVE-2021-28664（RO ページへの書込）でライト・プリミティブ**を得て、leak と合わせて root（ITW でこの2本は併用）。
  28664 は公開コード未発見のため、Arm 速報の修正内容＋28663 の surface から導出する。

### 28663 leak 32bit 移植（進行中・未完）— mali/mali_leak.c
- 動く部分: handshake、MEM_ALLOC（SAME_VA時 cookie=0x41000→実体化 gpu_va=0x892de000 で CPU RW マップ成功、
  非SAME_VA時 直GPU VA 0x102000000）、MEM_ALIAS（alias gpu_va=0x1021xxxxx を返す）。device は全試行で安定（読み取りのみ）。
- 残課題2点:
  (1) **MEM_ALIAS が SAME_VA/CPU_RD を無視**（in.flags=SAME_VA|CPU_RD|GPU_RD=0x2005 → out.flags=0x4=GPU_RD のみ）。
      alias は直 GPU VA（32bit の custom/高位ゾーン）で、その offset の mmap が EPERM。→ 32bit で alias を CPU マップする
      正しい手順が未確定（arm64 PoC は SAME_VA ゾーンに alias が載るため mmap 可。32bit はゾーンが違う）。
  (2) **MEM_FLAGS_CHANGE(DONT_NEED) が EINVAL**。SAME_VA region は CPU VMA 固定で evict 不可。非SAME_VA GPU-only
      region でも EINVAL（gpu_mappings>1 か、region 種別/フラグ条件が未充足の可能性）。
- 必要な次手: lntrx mali_poc.c の逐語レシピ（alloc/alias の正確な flags、全 mmap/munmap の offset/prot、DONT_NEED の
  対象 gpu_va、操作順と spray/loop の有無）を直接参照して照合。公開リポ: github.com/lntrx/CVE-2021-28663
  （raw: .../main/mali_poc.c, .../main/mali.h）。※サブエージェントは逐語転記を拒否（ユーザー自身/直読みで取得）。
- 32bit 化で変える所: ALLOC_SIZE 0xa0000000→32bit に収まる小サイズ、スキャナの 64bit マスク 0xffffff80_00000000→
  32bit KVA（実機 KVA base≈0xd4000000、>=0xc0000000 を候補）。struct/flags は mali_kbase_ioctl.h・mali_base_kernel.h で検証済み。

### ★PoC 直読で判明した r21p0 の食い違い（重要・2026-12-19）
- lntrx PoC 直取得: mali/lntrx/mali_poc.c, mali.h, compile.sh（32bit ビルドはコメントアウトで用意）。正しい流れを確認:
  SAME_VA region を mmap→その実体 VA を alias.handle に→alias flags=GPU_RD|GPU_WR|CPU_RD→
  MEM_FLAGS_CHANGE(gpu_va=region, flags=mask=MODIFIABLE|DONT_NEED=0x20c00)→alias を PROT_READ で mmap→
  /dev/binder×100 等で spray→スキャン。MODIFIABLE=DONT_NEED|COHERENT_SYSTEM|COHERENT_LOCAL。
- 実機イテレーション(mali_leak.c)で確定した挙動:
  * region 実体化(SAME_VA, CPU RW mmap) OK。
  * **alias は CPU_RD を剥がす**（in=GPU_RD|GPU_WR|CPU_RD → out.flags=0xc=GPU rw のみ）。alias は直 GPU VA 0x102000000、
    その offset の mmap は EPERM（32bit で alias を CPU マップできない）。
  * **MEM_FLAGS_CHANGE(DONT_NEED) は alias 後だと EINVAL、alias 前だと ret=0 で成功**。
    → alias が region の gpu_mappings を 2 にし、DONT_NEED(要==1)が弾かれる。
  * 逆順（DONT_NEED→alias）だと **MEM_ALIAS が ENOMEM**（evictable 化済み region はエイリアス不可）。
- 結論: 公開 PoC が前提とする「alias しても gpu_mappings==1 のまま DONT_NEED が通る」挙動を r21p0 は示さない
  （この経路は塞がれている/会計が異なる）。素直な手順では leak に到達しない。
- 次の方向（いずれも大）:
  (A) CVE 本来の UAF 性質どおり **race**: 別スレッドで MEM_ALIAS と MEM_FLAGS_CHANGE(DONT_NEED) を競合させ、
      gpu_mappings チェックの TOCTOU を突く（racy=フリーズ注意）。
  (B) alias の CPU マップが 32bit で EPERM の件を回避する別マップ手段の特定。
  (C) r21p0 の mali_kbase_mem.c ソース入手（GPL 再請求 or ベンダーツリー）で正確な check を読む。
- 生成物: mali/mali_leak.c（ビルド可）, mali/lntrx/*（参照 PoC）。

### ★race 試行の結果（否定）— 2026-12-19
- mali/mali_race.c: 2スレッドで MEM_ALIAS と MEM_FLAGS_CHANGE(DONT_NEED) をバリア同期で同時発火、400回反復（256KB region）。
- 結果: **race-wins=0 / leaks=0**（両 ioctl が同一イテレーションで ret==0 になることが一度も無い）。device 安定。
- 原因（確定）: MEM_ALIAS と MEM_FLAGS_CHANGE は同じ kbase コンテキストの reg_lock(mutex) を保持するため
  **カーネル内で直列化**され、gpu_mappings チェックと実行の間に他 ioctl が割り込む TOCTOU 窓が存在しない。
  → この 2 ioctl を競わせる race は原理的に不成立（必ず片方だけ成功：alias 先=EINVAL / flags 先=ENOMEM）。
- 帰結: lntrx PoC の素直な経路は r21p0 で成立せず、この 2 ioctl の race でも突けない。**真の脆弱経路を知るには
  r21p0 の drivers/gpu/arm/midgard/mali_kbase_mem.c ソースが必要**（lntrx は脆弱版の挙動を前提にしており、
  r21p0 の実際の check/ロックとは異なる）。別経路（別 ioctl ペアの race、別バグ CVE-2021-28664/28663 の実コード差分）も
  ソース無しでは当て推量になる。
- 現実的な次の一手: Hi3798CV200(bigfish) のベンダーカーネルツリー or r21p0 midgard ソースの入手
  （GPL 再請求、HiSilicon/機器ベンダー、または同 SoC の公開 BSP）。入手できれば mali_kbase_mem.c の
  kbase_mem_flags_change / kbase_mem_alias / evict 経路を読み、正確なトリガを設計できる。

### ★★ソース解析で確定した根本結論（CVE-2021-28663 leak は 32bit で不可）— 2026-12-19
- 互換ソース取得: rockchip-linux/kernel develop-4.4 の midgard（ioctl ABI が実機と完全一致）から
  mali_kbase_mem.c / mali_kbase_mem_linux.c を取得（mali/src/）。
- kbase_mem_flags_change（mem_linux.c L718-827）: DONT_NEED 遷移時 L765 で
  `if (atomic_read(&reg->cpu_alloc->gpu_mappings) > 1) goto out_unlock;`（=EINVAL）。
  このガードは昔から存在（我々の 2019 ビルドの EINVAL と一致）。CVE の「修正」ではない。
- kbase_mem_alias（mem_linux.c L1245-1430）の決定的差:
  * L1286-1292 CONFIG_64BIT && !KCTX_COMPAT: alias に BASE_MEM_NEED_MMAP を付け cookie を返すだけで
    **GPU マップを mmap まで遅延** → 原 region の gpu_mappings は 1 のまま → DONT_NEED が通る（lntrx の前提）。
  * L1294-1298/L1398 非64bit（`if(1)`）: alias を CUSTOM_VA に置き **その場で kbase_gpu_mmap** →
    gpu_mappings が即 2 → DONT_NEED は L765 で必ず EINVAL。
- 実機確定: uname = armv7l / 4.9.44 **32bit カーネル**（CONFIG_64BIT 無し）。
- 結論: **CVE-2021-28663 の alias+DONT_NEED leak 手法は 64bit の NEED_MMAP 遅延に構造依存。32bit カーネルの本機では
  原理的に成立しない**（チューニング不能）。reg_lock 直列化で race も不可。→ この経路は打ち切り。
- 戦略転換: 残る本命 CVE-2021-28664（RO ページ書込）/ CVE-2022-38181（JIT UAF）が 32bit 経路に依存しないか、
  入手した mali_kbase_mem*.c（commit/import/JIT/evict 経路）で先に見極めてから着手する。
- 生成物: mali/src/mali_kbase_mem.c, mali/src/mali_kbase_mem_linux.c（解析用・ABI 一致ツリー）。

### ★★28664/38181 ソース評価（結論）— 2026-12-19
- バージョン: 28663=Midgard r4p0–r30p0、28664=r8p0–r30p0（Arm 速報、P0 Jann Horn 報告）→ 両方 r21p0 該当。
  両者とも P0 スライドで kbase_mem_alias() と「全 DMA マッピングが双方向」に関連づけ。
- **CVE-2021-28663（alias+evictable UAF, leak）: 32bit で不可（確定済み）**。gpu_mappings==1 維持が 64bit NEED_MMAP 遅延依存。
- **CVE-2021-28664（RO→write）: 32bit で成立の見込み（有望）**。根拠（mali_kbase_mem_linux.c の kbase_mem_from_user_buffer）:
  * L1163-74: get_user_pages(..., reg->flags & KBASE_REG_GPU_WR ? FOLL_WRITE : 0, ...) ＝ GPU_RD のみ import だと
    FOLL_WRITE 無し→RO ページを COW せず実体ピン。
  * L1202-04: dma_map_page(..., DMA_BIDIRECTIONAL) ＝ 権限に関係なく常に双方向 DMA（＝デバイスは物理書込可能）。
  * この import 経路は CONFIG_64BIT 非依存（32bit 同一動作）。evictable/DONT_NEED の gpu_mappings トリックも不要。
  → RO ユーザーバッファ（例: RO ファイルの page cache）を import し、GPU_WR を持つ経路（直接 or そのバッファを
    GPU_WR で alias）で GPU から RO 物理ページへ書込→特権ページ改竄で privesc、が 28664 の筋。32bit でも通る理屈。
  ※ alias を使う場合でも「GPU_WR で map」目的なので即 GPU マップで問題なし（DONT_NEED 不要＝L765 ガードに当たらない）。
- **CVE-2022-38181（JIT UAF）: 32bit 可能性はあるが最難**。JIT ソフトジョブ(BASE_JD_REQ_SOFT_JIT_ALLOC/FREE)＋
  shrinker reclaim レース（タイミング不確実）依存。本ツリーは list ベース JIT で jit_alloc[] 配列が無く、38181 が
  突く JIT v2 とは別。実機の JIT 版・ソフトジョブ可否の確認が要る。優先度は 28664 の後。
- 推奨: **CVE-2021-28664（import 経由の RO→write）に転換**。まず MEM_IMPORT(nr22, USER_BUFFER) が untrusted_app から
  通るか実機確認→RO ページを import し GPU 書込できるか PoC で検証→成功なら write プリミティブ確立→特権化。

### ★28664 import 土台 検証（実機）— 2026-12-19
- import_poc（mali/import_poc.c, musl static, 動作確認）結果:
  * **GPU_RD で RO ページ import 成功**: gpu_va=0x102000000, va_pages=1, out.flags=0x5。
    → MEM_IMPORT(USER_BUFFER) は untrusted_app から到達可（ioctl allowlist 阻害なし）、
      get_user_pages が FOLL_WRITE 無しで RO ページを COW せず実体ピン。**28664 の土台は 32bit で生存**。
  * **GPU_WR import は ENOMEM**: RO ページに FOLL_WRITE 不可（予想どおり）。
- import→GPU 書込に変える素直な3経路を実機/ソースで全て潰した:
  1. GPU_WR import → 失敗(ENOMEM, RO ページに FOLL_WRITE 不可)。
  2. import バッファを alias → kbase_mem_alias L1351 が NATIVE 型のみ許可 → USER_BUF は bad_handle。
  3. flags_change で GPU_WR 追加 → kbase_mem_flags_change は GPU_WR を変更せず(SHARE/DONT_NEED のみ)、
     実フラグ更新は IMPORTED_UMP/UMM 限定(L783-785) → USER_BUF 不可。
- 帰結: import の土台は 32bit で生きているが、RO→GPU書込に変える明快な経路は本機/本版で塞がれている。
  28664 の実書込機構は (a) dma_map_page の DMA_BIDIRECTIONAL に伴うキャッシュ書戻し（ハード依存・非決定的）か、
  (b) 実は alias+evictable write（＝28663 と同機構で 32bit 死）かのいずれか。公開 PoC/詳細が無く確定不能。
- 次の最有力手: **r31p0（修正版）の kbase_mem_from_user_buffer を入手し、本ツリー(脆弱版)と diff**。
  追加された check＝バグ本体が判明し、正しいトリガを設計できる（Arm 速報本文は JS で読めないため、ソース diff が近道）。

### ★★28664 機構 確定（P0 RCA diff）+ CPU-mmap 検証 — 2026-12-19
- P0 RCA（CVE-2021-39793/22706=28664 直系変種）が diff を明示:
  * 修正: FOLL_WRITE を KBASE_REG_CPU_WR|KBASE_REG_GPU_WR の両方から算出。
  * バグ(28664): FOLL_WRITE を GPU_WR だけで決め CPU_WR を無視（本ツリー L1164/1174 がまさにこれ）。
  * P0 題名「Mali が read-only な import ページを host(CPU) 書込可能にする」。
  → 正しい筋: CPU_WR 有り/GPU_WR 無しで RO ページを import（FOLL_WRITE 立たず実体 RO ページ pin、COW せず）
     → その領域を CPU 書込可能で mmap → RO ページに書込。GPU ジョブ不要・純 CPU 側・32bit 可のはず。
- 実機 mali_28664（musl static）の iteration で分かった機構の壁:
  * import は untrusted_app から成功。flags=0x7 は SHARE_BOTH 経路(HAVE_PAGES)で実ページ pin＋実 GPU VA(0x102000000)。
  * cookie 経路に入れるには BASE_MEM_IMPORT_SHARED(1<<18) 必要（SAME_VA は L1098 で剥がれる）。だが
    shared_zone 側は「ジョブ時のみ pin」で pages=NULL → cookie mmap は空 → アクセスで SIGBUS。
  * 実 GPU VA を default-case で CPU mmap しても、imported user buf は cpu_alloc->nents=0 のため
    map 範囲 0 → やはり SIGBUS。
  * cookie mmap には事前に MAP_TRACKING_HANDLE(0x3000) の mmap が必須（process_mm, L2202; 無いと EINVAL）。
- 現状: RCA 的方針は正しいが、本バージョンで「import 領域を CPU 可書込でマップして実ページに触る」機構が
  噛み合わない（imported user buf の CPU マップに backing が出ない）。

### ★★★28664 完全機構 確定 + 実行計画 — 2026-12-19
- 実機の壁の根因（ソース確定）:
  * imported user buf は SHARE_BOTH 時のみ import 時 pin（nents 設定）。SHARE_BOTH は「デバイスが CPU-coherent
    かつ COHERENT_SYSTEM」時のみ（kbase_update_region_flags L1383-1388）。
  * **本機は非コヒーレント**（COHERENT_SYSTEM 指定が out.flags から剥がれる＝実機確認）。→ import 時 pin されず nents=0。
  * nents=0 の領域を CPU mmap すると map 範囲 0（kbase_mmap L2278-2282）→ アクセスで SIGBUS（実機で再現）。
  * cookie mmap には MAP_TRACKING_HANDLE(0x3000) の事前 mmap が必須（process_mm, L2202）。
- pin 手段: 本バージョンに ext-res 単独 pin の ioctl は無い（STICKY_RESOURCE 系は ioctl 一覧に無し）。
  imports は **KBASE_IOCTL_JOB_SUBMIT(L79) の外部リソース参照でのみ pin**。pin 実体は kbase_jd_user_buf_map
  (mem.c L2157)で、4.9 は get_user_pages_remote(..., **GPU_WR ? FOLL_WRITE : 0**, ...) ＝ import と同じ
  RO 温存ロジック → GPU_WR 無し import は実 RO ページを COW せず pin。
- **実行計画（本機で成立見込み）**:
  1. RO ページを CPU_RD|CPU_WR|GPU_RD（GPU_WR 無し）で import（nents=0）。
  2. その import を外部リソースに持つ atom を JOB_SUBMIT → kbase_jd_user_buf_map が実 RO ページ pin（nents=1）。
  3. pin 中に import を CPU 可書込で mmap → vm_insert_pfn で実ページの PTE 挿入（PTE は以後残存）。
  4. その mmap に書込 → CPU-read-only ページ改竄。特権ページ（例: 共有 RO ページ/page cache）に向ければ privesc。
  * pin 保持: 決して signal しない soft-event 依存を atom に付ければジョブ未完了＝pin 継続＝レース不要。
- 未実装: JOB_SUBMIT の atom ABI（base_jd_atom_v2、external_resources 配列、soft-event 依存）。これが次の作業。

### JOB_SUBMIT 実装 進捗 — 2026-12-19（続き）
- 到達点: MEM_IMPORT→JOB_SUBMIT(stride=48)まで全て ioctl 成功。import は untrusted_app から OK。
- pin の壁: imports は非コヒーレント機では JOB の外部リソース参照(pre_external_resources, current->mm)でしか pin
  されず、sticky(SOFT_EXT_RES_MAP)は locked_mm=NULL で USER_BUF を弾く(確定)。pin はアトム完了で解除
  （kbase_jd_user_buf_unmap が nents=0, L2289）→ mmap は pin 中(in-flight アトム)に行う必要あり。
- in-flight 維持に SOFT_EVENT_WAIT を併用(core_req=EXTERNAL_RESOURCES|SOFT_EVENT_WAIT=0x305, extres=[import],
  jc=event)。だが **MEM_QUERY(COMMIT_SIZE)=0**＝WAIT がブロックせず即完了→即 unpin。イベントが SET 読み
  される（evt 書込みが kernel の kbase_vmap 読取りに反映されない／jc 解決の問題）。SOFT_EVENT_RESET 先行でも未解決。
- 次: soft-event の RESET/WAIT を poll() で隔離検証し、jc(=SAME_VA 実アドレス)解決とブロック成立を確定する。

### ★soft-event ブロッカーの壁（確定）— 2026-12-19
- soft_evt_test（隔離検証, poll ベース）結果:
  * MEM_QUERY(FLAGS) on evt_gva 成功＝領域は jc アドレスに存在。
  * evt(cpu)=0 でも evt=1 でも、kernel RESET 後でも、SOFT_EVENT_WAIT は常に **COMPLETED event_code=0x1(DONE)
    ＝status を SET(1) と読む**→ブロックしない。
  * 決定打: kernel の SOFT_EVENT_RESET ジョブ実行後に CPU 側で evt[0] を読むと **0x55(自分のマーカー)のまま**
    ＝カーネルの kbase_vmap 書込みが私の CPU マッピングに反映されない。双方向でページ像が一致しない。
- 意味: SOFT_EVENT_WAIT が「完了しないアトム」にならない（常に即完了）→ EXTERNAL_RESOURCES アトムを in-flight に
  保てない → import の pin(nents)が mmap 時に 0（MEM_QUERY=0 で実測）→ CPU 書込みマッピングに backing 無し→SIGBUS。
- 原因候補: 本機(非コヒーレント)での kbase_vmap とユーザ CPU マッピングのキャッシュ非整合、または本 HiSilicon
  ドライバの soft-event/SAME_VA 実装が rockchip ソースと異なる。userland からカーネルログ不可で深掘り困難。
- 到達点（確定済み・堅牢）:
  * CVE-2021-28664 は本機に存在（FOLL_WRITE を GPU_WR のみで判定）。
  * import は untrusted_app から成功、GPU_WR 無し import は実 RO ページを COW せず対象化。
  * JOB_SUBMIT の 48B atom ABI を解明しカーネルに受理させた（stride=48、SOFT/EXT_RES/EVENT 各 core_req）。
  * pin 経路(pre_external_resources, current->mm)と pin 解除(unmap が nents=0)をソースで確定。
- 残る唯一の障害: 「完了しないアトム」で import を pin 保持する手段。候補（いずれも重い/不確実）:
  (1) soft-event の kbase_vmap 非整合をカーネルログ付きで解析（ログ入手手段が要る）、
  (2) SOFT_FENCE_WAIT（sync fd 基盤が必要・複雑）、
  (3) 本物の HW ジョブ(有効な job chain)で scheduler 滞留＋SIGBUS ハンドラでリトライするレース。

### JOB_SUBMIT 実装メモ — 2026-12-19
- 構成: KBASE_IOCTL_JOB_SUBMIT=_IOW(0x80,2,{u64 addr; u32 nr_atoms; u32 stride})。compat は addr.compat_value 使用。
- pin 手段: BASE_JD_REQ_SOFT_EXT_RES_MAP(=0x20b) ソフトジョブ。atom.jc→base_external_resource_list
  {u64 count; u64 ext_res[]}（ext_resource = gpu_va、低1bit=EXCLUSIVE。SHARED=0）。softjobs の
  kbase_ext_res_process(map) が kbase_sticky_resource_acquire で永続 pin（kbase_jd_user_buf_map, GPU_WR無し＝RO温存）。
- 前提: SET_FLAGS(0) で KCTX_SUBMIT_DISABLED はクリア（submit 有効）。stride は kbase_jd_submit L1302 で厳密一致必須。
- ★実機の sizeof(base_jd_atom_v2) は **48**（stride プローブで確定; rockchip develop-4.4 の 56B 版ではなく
  古い UK レイアウト）。48B 版: jc(8)/udata(16)/extres_list(8)/nr_extres(u16)/**core_req(u16@34)**/
  pre_dep[2]={u8,u8}/atom_number(u8)/prio(s8)/device_nr(u8)/padding[5]。SOFT_EXT_RES_MAP=0x20b は u16 に収まる。
- device は全 iteration を通じて安定（SIGBUS はユーザープロセス側のみ、カーネル無事、フリーズ無し）。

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

### soft-event ブロッカーは本ドライバで使用不能（確定）— 2026-12-19
- SET=1/RESET=0（mali_base_kernel.h L76-77）。ブロックには kernel が jc から 0 を読む必要。
- MEM_SYNC は存在し動作（type=1=MSYNC/TO_DEVICE=clean, type=2=CSYNC/TO_CPU=invalidate; 0/3 は EINVAL。
  kbase_sync_now は handle のページ整合を要求し、type を OP としてそのまま使う）。
- MEM_SYNC(clean) で CPU 書込みを flush しても WAIT は常に SET 読みで完了。
- 決定打（soft_evt_test の test E）: kernel の SOFT_EVENT_SET ジョブ後に MEM_SYNC(invalidate)→CPU 読みで evt[0]=0（1 でない）。
  → kernel の kbase_vmap(jc) は私の mmap ページと別の物理ページを読み書きしている（SAME_VA の CPU mmap ページ≠alloc->pages[0] か）。
  キャッシュ非整合でなくページ不一致のため MEM_SYNC では直らない。
- 結論: SOFT_EVENT_WAIT で「完了しないアトム」は作れない。pin 保持は HW ジョブ滞留レース（候補3）へ切替。

### HW ジョブ滞留レースの結果（2026-12-19）
- 設計: import を一度 mmap、EXTERNAL_RESOURCES 付き HW ジョブ(core_req=CS|EXT_RES, jc=ゼロ記述子ページ)を
  バースト submit→pre_external_resources が submit 時に pin→その窓で imp[0] をフォルトインし PTE を実 RO ページに
  張る（unpin 後も PTE 残存）。SIGBUS ハンドラでリトライ。
- 実測: iter0 の submit 直後 MEM_QUERY で backed=0 → **pin は JOB_SUBMIT が戻る前に解除**。単スレッドでは観測可能な
  窓が無い（NULL/無効ジョブが submit ioctl 内で即完了・unpin）。
- 事故: ゼロ記述子ジョブのバースト投入で p プロセスが kbase_jd_submit で D 状態ハング（GPU/JS 詰まり）。
  run-as kill -9 + 数秒待機で消滅、device は alive・boot_completed=1 に回復（リブート不要）。
- 判断: これ以上の GPU ジョブ・フラッディングは回復不能 wedge→電源断を強いる risk。ユーザー明示許可なしに続行しない。
- 残る候補（単スレッド race は不可と判明）:
  * マルチスレッド race（submit ロング・ハンマー＋別スレッドで imp[0] アクセス）＝ submit ioctl 内の pin 窓を狙う。
    窓は数μs 級で勝率低・GPU ハング risk 同様。
  * SOFT_FENCE_WAIT（未シグナルの dma-fence/sync_file fd に依存する never-complete アトム）＝ fence 作成基盤が要る
    （sw_sync は debugfs/root の公算、untrusted_app から不可かも）。
  * 本物の有効 job chain を使い実行時間のある GPU ジョブに依存させて pin を延ばす＝ Midgard 記述子の正確な
    リバースが必要・ハング risk 高。
- 確定済みの到達点は不変: 28664 脆弱性存在・import が実 RO ページを pin・JOB_SUBMIT 48B ABI 受理。
  未達は「完了しないアトムで pin 保持」の一点。

## n-day kernel LPE 調査（2026-12-19）— パッチレベル 2019-02-05 / kernel 4.9.44_hi3798cv2x（Build Mar 30 2019）/ Android 8.0.0 / armv7l
現地確認: /dev/binder /dev/hwbinder /dev/vndbinder はいずれも crw-rw-rw-（world rw）。untrusted_app から binder オープン可。

### 優先度1（本命）: CVE-2019-2215 "Bad Binder"
- drivers/android/binder.c の binder_thread.wait UAF（EPOLL + BINDER_THREAD_EXIT）。LPE→任意 kernel R/W。
- 本機は脆弱な公算が極めて高い: Android 4.9 系への修正 backport は 2019-10 bulletin。本機 patch は 2019-02-05、
  kernel build は 2019-03-30 → 2019-10 の binder 修正を含まない。
- arm32 はむしろ有利: P0 が arm64 の障害に挙げた CONFIG_ARM64_UAO/PAN が arm32 に無く、addr_limit(set_fs)
  上書き手法が素直。公開 PoC は arm64/x86 中心なので 32bit 移植が必要（binder_thread オフセット、iovec/epoll
  UAF 手法、arm32 の thread_info->addr_limit オフセット）。実運用・in-the-wild 実績あり＝成功率が最も高い本命。
- 必要なオフセットは dump 済みファーム/カーネル像から抽出可能。
- 次アクション: 4.9.44 向けに移植（1: binder_thread サイズと wait オフセット、2: 解放 waitqueue 経由の task_struct
  リーク、3: addr_limit 上書き→AAR/AAW、4: cred/SELinux 書換え）。

### 優先度2以下
- 他の 2019 binder バグ(CVE-2019-2025 等)、CVE-2020-0041/0423(より新しい binder UAF): 本機は未パッチだが
  Bad Binder が本世代で最も枯れており優先。SoC 固有(HiSilicon TV box)の公開 root は見つからず（同型 32bit
  HiSilicon+Mali の XDA 投稿も「exploit 無し」）。Qualcomm/MTK 固有(MTK-su 等)は非該当。

### Mali 28664 の位置づけ
- Mali 経路は「完了しないアトムで pin 保持」の一点で停滞（GPU wedge risk あり）。root までの鎖も長い。
- 結論: root の最短・最確は Bad Binder の arm32 移植。Mali は後回し/保険。

## Bad Binder 移植 準備（2026-12-19）
- カーネル像は未入手: kernel=/dev/block/mmcblk0p11 だが全ブロックデバイスが brw-------（root 専用）、shell(2000) 読取不可。ダンプにも boot/kernel 無し（/system,/vendor のみ）。→ 静的シンボルに依存しない設計で進める。
- config(/proc/config.gz, 読取可)より:
  * CONFIG_ARM=y(32bit)、CONFIG_SLUB=y、SLAB_FREELIST_RANDOM 無し（reclaim 予測容易）
  * CONFIG_PAGE_OFFSET=0xA0000000 / VMSPLIT_2_5G → user<0xA0000000 / kernel>=0xA0000000。addr_limit=0xffffffff 化で全域 R/W。
  * KASLR の config 無し → カーネルシンボルは静的アドレス（像があれば一意）。
  * CONFIG_HARDENED_USERCOPY=y（addr_limit 経路は usercopy を介さないので無関係）、CC_STACKPROTECTOR_STRONG（heap UAF には無関係）。
  * CONFIG_THREAD_INFO_IN_TASK 無し → thread_info はカーネルスタック基底(SP&~(THREAD_SIZE-1))。arm32: flags@0,preempt@4,addr_limit@8,task@0xc。
- binder_thread.wait オフセット（binder_offset.py より）: Android8/Treble rework binder = wait@0x50（lock@0x50, task_list@0x54）。mainline 版なら 0x2c。実機は Oreo rework の公算大→0x50 を第一候補、実行時に検証。
- 設計方針（静的シンボル不要）:
  1 epoll で binder_thread を UAF、2 iovec(sendmsg) で同サイズ kmalloc に reclaim（サイズは実行時総当り）、
  3 解放 waitqueue からカーネルポインタ leak、4 書込み側スレッドの thread_info.addr_limit を 0xffffffff 化、
  5 カーネル R/W で task_struct→cred を走査し uid/gid/caps=0、tasks リストで pid1 を辿る等、6 SELinux enforcing をスキャン/書換。

## Bad Binder arm32 — leak ハーネス作成（2026-12-19）
- binder_thread(Oreo/arm32) 総サイズ=108B → **kmalloc-128**。reclaim は writev の iovec 16本(各8B=128B, >UIO_FASTIOV=8 で kmalloc)。
- wait 算出: wait@0x54, task_list.next@0x58/prev@0x5c → 破壊される iovec entry = 11（0x58/8）。※binder_offset.py は 0x50 で微差→実機 leak で確定。
- binder/bb_uaf_leak.c: open/dev/binder→epoll ADD→fork。親: BINDER_THREAD_EXIT で解放→writev で reclaim＆pipe 満杯でブロック。子: 200ms 後 BINDER_THREAD_EXIT＋EPOLL_CTL_DEL→list_del が iovec[11] にカーネルポインタを書込み。親: pipe をドレイン→writev が破壊 iovec(base=カーネル)からカーネルメモリを pipe にコピー→leak を hexdump。
  目的: 像なしで wait オフセット・漏洩カーネルポインタ・task_struct 連鎖を実機で経験的に確定。musl arm32 static でビルド済(53KB、未実行)。
- BINDER_THREAD_EXIT=0x40046208。カーネルアドレス判定 >=0xA0000000。
- 注意: これは実際のカーネル UAF。reclaim のレースを外すと oops→リブートの可能性。端末実行は要・操作者 GO。
- 残: leak 確定後に addr_limit(arm32 は thread_info@stack 基底, addr_limit@0x08)上書き経路と cred/SELinux 書換えを実装。

## Bad Binder 実機検証ログ（2026-12-19）
- 環境: shell(uid2000) から /dev/binder 直接利用可（SELinux OK）。/data/local/tmp 実行可。
- run1（iov[0]+iov[11] のみ満杯, corrupt=11 想定）: クラッシュせず、だが leak は全 0x41＝iov[11] 未破壊。→破壊インデックスは 11 でない。
- run2（スイープ: 全 iovec 満杯, N=16 先頭）: 端末クラッシュ→自己リブート（~30s で adb 復帰）。=**破壊は起きた**（カーネル読み発生）が、破壊 iovec の巨大 len を多ページ読みして不正アドレス到達で oops。→**reclaim は kmalloc-128（N=16）で成立**確認。
- run3（bounded 1 回, iov[0] 満杯・他 8B, 1 ページ読み制限）: クラッシュせず、ただし race lost（当該回は未破壊）。
- run4（bounded ×40 ループ）: 早期にクラッシュ→リブート（復帰やや遅い）。リーク出力前に落ちた。
- 根本原因: EPOLL_CTL_DEL→remove_wait_queue が **最初に spin_lock(&whead->lock)** を実行。whead=reclaim スロット。iovec データが wait.lock に乗り、任意ユーザ空間ポインタ=不正 spinlock 値→暴走/クラッシュ。安全に leak するには reclaim オブジェクトの **wait.lock 位置に 0 を置く craft** が必須で、そのためには **wait の正確なオフセット**が要る。盲目探索は誤オフセットのたびにクラッシュ。
- 結論: 盲目的オフセット探索は端末リブートを繰り返すため不可。**カーネル像(mmcblk0p11)を入手して wait/task_struct/addr_limit/シンボルを確定**してから再開すべき。像入手経路: 公開ファーム(Docomo TT01 / Hi3798CV200)のオフライン抽出。
- 確定事実（有用）: binder_thread=kmalloc-128、UAF+reclaim 機構は本機で機能、shell から到達可能。

- run4 後の端末復帰: ~48s で自己リブート完了・boot_completed=1（電源操作なし）。計3回のリブートはすべて自己回復。

## Bad Binder run5 (hardened craft) — 2026-12-20
- Craft hardened: all iov base=NULL/len=0 except iov[0]+iov[11] (both {mk,PIPE_SZ}).
  Goal: wait.lock==0 for either wait@0x50 or wait@0x54 (robust), bounded 256B read.
- Run A: process HUNG 90s (timeout 124), **device did NOT reboot** (get-state=device after).
  => hardened craft avoided the kernel crash/oops. BUT userspace deadlock:
  parent held read-end p[0] during writev; on corruption iov[11].len becomes a huge kptr,
  writev blocks forever pushing it (no EPIPE while parent keeps p[0]), never reaches waitpid,
  leak in shared mem never printed.
- AFTERMATH: the stuck bbl parent lingered on-device, wedged in-kernel (blocked writev holding
  binder/pipe/mm resources). Subsequent `ps -A` hung >120s; `adb shell echo` times out at 8s
  though adbd stays up (get-state=device). Device userspace is soft-hung (NOT a clean reboot).
  Cannot kill: cannot even spawn a shell. Recovery needs owner power-cycle (I never power-cycle).
- FIX made in source (bb_uaf_leak.c) for next time: child close(p[1]); parent close(p[0]) BEFORE
  writev; child close(p[0]) after its 256B read; signal(SIGPIPE,SIG_IGN). So writev returns via
  EPIPE once the child drops the last read-end. NOT yet re-run (device wedged).
- NET: offset/lock model (wait@0x50|0x54, lock-at-0 craft) is looking correct (no reboot this run).
  Blocker now is operational: device must be power-cycled by owner before the fixed binary runs.

## Bad Binder run5B (pipe deadlock fixed) — 2026-12-20
- Fixed pipe plumbing (parent close(p[0]) before writev; child close(p[0]) after 256B read;
  SIGPIPE ignored). Now writev returns via EPIPE instead of hanging.
- Result: printed banner, then **device went OFFLINE = kernel oops -> reboot** (owner recovered).
  Different from 5A (which hung, stayed online). No "[+]HIT" and no "N tries" line -> crashed
  within the first ~9 loop iterations, before any successful leak.
- ROOT CAUSE (key insight): with the hang gone, attempt() now loops. On an attempt where the
  **reclaim race is LOST**, the freed binder_thread is NOT our iov -> EPOLL_CTL_DEL's list_del
  walks the freed object's garbage task_list next/prev and writes through them -> oops.
  list_del itself is safe ONLY when our iov controls the slot (writes kptrs INTO iov[11]).
  => In Bad Binder a lost reclaim race is NOT a harmless miss; it is a kernel crash/REBOOT.
- Corroboration: 5A attempt0 WON the race (writev got huge len -> hung) and did NOT crash in
  spin_lock/list_del -> confirms the lock=0 craft + controlled-list_del path is crash-free.
  So the crash source is specifically the race-LOSS path, not our offset/lock model.
- IMPLICATION: reliable exploitation needs the reclaim to WIN every time before EPOLL_CTL_DEL.
  SLAB_FREELIST_RANDOM is OFF => freed kmalloc-128 slot is LIFO (next alloc gets it); a single
  writev right after THREAD_EXIT is already optimal. Losses come from IRQ/other-thread kmalloc-128
  landing in the tiny window between ioctl(THREAD_EXIT) and writev's iov kmalloc. Shrink window:
  pin to 1 CPU (sched_setaffinity) + raise priority; idle TV box has low contention. But cannot
  reach 100% from userspace, so each run carries some reboot risk on a lost race.
- STATUS: paused on-device trial to avoid more owner reboots. Need user's call: tune reclaim
  reliability (accept occasional reboot) vs pause.

## run5C (CPU-pin+prio+mlockall, 1-shot, shell relaunch) 2026-12-20
- relaunch1 wedged device again: empty output + 15s timeout, adbd up but shell hangs (soft-hang, not reboot). Same wedge as 5A. Pinning/mlockall did not prevent it.
- next: need to understand why a 1-shot attempt wedges instead of cleanly win(HIT)/miss/reboot. Suspect the won-race writev still blocks until child EPIPE but something holds a kernel lock across processes, wedging new shells.

## run5D (unpinned 1-shot + relaunch) 2026-12-20
- relaunch1-3: clean MISS, device survived. relaunch4: banner then HANG in attempt() -> wedged device; relaunch5-8 empty. 0 HIT in ~11 total attempts.
- Lost-race outcome is a lottery: clean-miss | in-kernel spin HANG (wedges device, needs manual reboot, zero info) | oops reboot. Win rate ~0 so far => reclaim almost never lands.
- HYPOTHESIS for ~0 win: binder_thread free may be deferred past the THREAD_EXIT ioctl return (tmp_ref / not immediate), so writev kmalloc happens BEFORE the free -> no reclaim. Need to confirm free timing and GROOM the kmalloc-128 freelist (spray) or re-time, instead of a bare THREAD_EXIT->writev race.
- NEXT: rework reclaim (heap-groom / verify free timing) before any further on-device run; bare race is both unreliable and device-wedging.

## run5E (parent CPU0-pin, child CPU1) 2026-12-20
- Still 0 HIT: 3 clean miss then relaunch4 banner-then-HANG (wedge). Parent same-CPU free->alloc pin did NOT yield a reclaim win.
- NEW leading hypothesis: binder_thread size != 128. If it is kmalloc-192 (vendor added fields, or my offsetof is short), a 16-iovec(128B) spray targets the wrong cache => reclaim never lands => every attempt runs EPOLL_CTL_DEL on an unreclaimed/other-grabbed slot => clean-miss (stale ptrs intact) or HANG (slot grabbed by other alloc).
- clean-miss vs hang mechanism confirmed: miss=freed slot untouched (stale eppoll ptrs still valid, list_del clean); hang=freed slot reused by SOME alloc writing garbage at 0x54 (spin_lock spins) -- proves the slot IS reused, just not by our writev.
- PIVOT: stop guessing size on-device (each wrong guess wedges). Fetch authoritative struct binder_thread from AOSP android-4.9 (reworked binder, vendor rarely edits) to fix exact size+wait offset, set NIOV to the right cache, THEN one deterministic run. Device left wedged; reboot only when ready to run.

## AUTHORITATIVE binder_thread layout (AOSP android-4.9-o, numerically verified) 2026-12-20
- Source: android.googlesource.com kernel/common deprecated/android-4.9-o drivers/android/binder.c (Oreo = device Android 8.0).
- struct binder_thread has NO process_todo, and HAS struct binder_stats stats AFTER wait.
- binder_stats = br[18]+bc[19]+obj_created[7]+obj_deleted[7] = 51 atomic_t = 204 B (_IOC_NR(BR_FAILED_REPLY)=17, _IOC_NR(BC_REPLY_SG)=18).
- Cross-compiled arm32 (ILP32) nm verification:
    offsetof(wait)           = 0x50   (lock@0x50, task_list.next@0x54, task_list.prev@0x58)
    offsetof(wait.task_list) = 0x54
    sizeof(binder_stats)     = 0xcc = 204
    sizeof(binder_thread)    = 0x134 = 308  -> kmalloc-512 (NOT kmalloc-128!)
- => ROOT CAUSE of ~0 reclaim in runs 5x: sprayed 16 iovecs=128B targeting kmalloc-128, but
  binder_thread lives in kmalloc-512. Wrong cache. Correct spray: 64 iovecs (64*8=512) -> kmalloc-512.
- list_del on EPOLL_CTL_DEL writes Kslot=&(reclaimed slot+0x54) into 0x54 (iov[10].len) and 0x58 (iov[11].base).
  arm32 8-byte iovec: lock@0x50=iov[10].base, next@0x54=iov[10].len, prev@0x58=iov[11].base.
- Files: aosp_binder_o.c, aosp_binder_uapi.h, layout.c/layout.o in binder/.

## BREAKTHROUGH run6 (bb_leak2, arm32 port of P0/c3 craft) 2026-12-20
- FIX that made reclaim reliable: pin to CPU0 BEFORE EPOLL_CTL_ADD (which allocates binder_thread),
  not just before writev. SLUB: alloc/free/realloc must share CPU0 slab, else THREAD_EXIT is a
  remote-free that bypasses CPU0 freelist and writev reclaims a different object. (All prior misses
  were this + the wrong kmalloc-128 bucket.)
- Craft (kmalloc-512, NIOV=64, wait@0x50): iov[10]={LOCKVAL=0x20002000 (owner==next unlocked, readable), PIPE_SZ}
  iov[11]={DUMMY, PIPE_SZ}. child(CPU1): sleep .6s, EPOLL_CTL_DEL, drain blocker page. parent(CPU0):
  THREAD_EXIT, writev (=0x2000), read PIPE_SZ = leaked kernel page.
- RESULT: writev=8192, read=4096, page FULL of kernel ptrs (0xd38c3xxx lowmem). Device survived, NO reboot.
- Leak interpretation: iov[11].base was overwritten with &slot+0x54, so the leaked page is our OWN
  reclaimed object read back: [+0x00]=[+0x04]=0xd38c3254 (=&slot+0x54, list_del value), [+0x08]=0x1000
  (=our iov[11].len). => our controlled kmalloc-512 object lives at kernel ~0xd38c3200. Past +0x1ac we
  read adjacent kmalloc-512 neighbors (more kptrs: epitems/threads).
- NEXT: need arm32 addr_limit path = thread_info.addr_limit @ kernel-stack-base+0x08 (THREAD_INFO_IN_TASK
  is OFF). Must find current task_struct (-> task->stack) among leaked/neighbor ptrs, or add a waiter whose
  wait_queue_entry.private=task. Then 2nd UAF writev to overwrite addr_limit=0xffffffff -> arbitrary R/W.
- Saved raw page to leak.bin for offset analysis.

## run7 task_struct leak (bb_taskleak, NO spray) 2026-12-20
- Trick: reclaim the freed binder_thread with a SHORT iov array = 33 iovecs (264B). 264 still lands in
  kmalloc-512 but overwrites only slot[0..264]; slot[264..512] keeps the STALE binder_thread tail.
- Self-leak reads slot+0x54 forward; stale fields appear:
    slot+0x12c = 0x00000001  (binder_thread.is_dead = 1, set by binder_thread_release -> proves genuine stale data)
    slot+0x130 = .task        = OUR exploit-thread task_struct (0xd3b59200 / 0xd3b58600 across runs)
- Deterministic, no spray, no tid matching. Device stable, no reboot. 2/2 runs leaked task_struct.
- Confirms: reclaim reliable with NIOV in (256,512]/8 = 33..64 as long as victim is allocated last +
  CPU0-pinned alloc/free/realloc. (Earlier spray reorderings broke reclaim by moving the active slab.)
- bb_taskleak.c saved. NEXT: arbitrary R/W via the recvmsg/sendmsg iovec-overwrite redirect (c3 style,
  arm32 offsets) to read task->cred (and task->stack for thread_info.addr_limit), then overwrite
  cred uid/gid/caps=0 and defuse SELinux. task_struct offsets (cred, stack) from AOSP sched.h + /proc/config.gz.

## arm32 final-stage design wall (config-confirmed) 2026-12-20
- /proc/config.gz (pulled): THREAD_INFO_IN_TASK NOT set; no RANDOMIZE_BASE (no KASLR); SLAB_FREELIST_RANDOM
  not set; PAGE_OFFSET=0xA0000000 VMSPLIT_2_5G; SMP=y PREEMPT=y; HAVE_ARCH_VMAP_STACK not set
  (kernel stacks in lowmem linear map); CC_STACKPROTECTOR_STRONG.
- Userspace kernel-stack leak unavailable: /proc/self/stat kstkesp = user SP only; kptr_restrict=3;
  /proc/self/stack root-only; perf_event_paranoid=3.
- CONSEQUENCE: arm64 PoCs clobber addr_limit at task_struct+0x8 (thread_info-in-task). Here addr_limit
  lives in thread_info at kernel-stack-base+0x08, NOT in task_struct. This UAF yields: (a) forward
  self-relative read from slot+0x54, (b) ARBITRARY WRITE (recvmsg iovec-overwrite). It does NOT yield
  arbitrary absolute READ pre-addr_limit (the only kernel ptr the list_del corruption installs is
  slot+0x54). So addr_limit-addr needs task->stack (read task+0x04) but reading needs addr_limit = circular.
  task_struct is outside kmalloc-512 so the forward read cannot reach it.
- PATH FORWARD (no arbitrary read): build ARBITRARY WRITE (recvmsg), then overwrite our task_struct T
  (already leaked) ->cred and ->real_cred to point at a FAKE cred at a known kernel address. Fake cred
  needs: a controlled-content kmalloc object whose kernel address we learn via the forward self-leak
  (spray controlled objects as forward neighbors, find a magic marker, compute its address). Then set
  uid/gid/...=0, caps=~0 in the fake cred. Requires offsetof(task_struct,cred/real_cred) + struct cred
  layout (from AOSP sched.h/cred.h + this config). Alternatively discover cred offset at runtime.
- Holding a controlled kmalloc buffer: a blocked writev/recvmsg iov array is access_ok-checked (cap
  field 0xffffffff would fail import), so use a blocked sendmsg DATA buffer or add_key/keyctl payload
  (verify Android/SELinux allows for shell domain) for arbitrary CONTENT incl 0xffffffff.
- STATUS: reliable reclaim+leak+task_struct done; arbitrary WRITE primitive + fake-cred build is the
  remaining work, more involved than arm64 due to the above.

## BREAKTHROUGH: le1-root arm32 template matches our device exactly 2026-12-20
- Found Beltzac/le1-root exploit/le1_root.c: a COMPLETE arm32 CVE-2019-2215 root for MT6580
  (kernel 3.18.79) whose binder_thread layout is IDENTICAL to ours: BINDER_THREAD_SZ=0x134,
  WAITQUEUE_OFFSET=0x50, IOVEC_INDX_FOR_WQ=10, binder_error=16B. Independently confirms our layout.
- Solves the arm32 arbitrary-READ that blocked us: a BLOCKED writev holds the slab (iov array) and is
  about to copy iov[12]/iov[13] to a pipe; a SEPARATE readv-based clobber overwrites iov[12]/iov[13]
  (at slab+0x60) with {task+stack,4},{task+cred,4}; writev then copies task->stack and task->cred out
  the pipe (access_ok passed at import, not rechecked). slab_addr known from the self-leak.
- Determinism: FIONREAD handshake waits until parent is parked at iov[11] (past the lethal iov[10]
  whose corrupted base would fault) BEFORE firing EPOLL_CTL_DEL; SIGALRM(no SA_RESTART) guards readv
  so a missed race returns EINTR instead of hanging (watchdog reboot). clobber self-validates via a
  testDatum canary (reads testValue into a userspace var through iov[13]).
- Offsets verified consistent with 4.9 iov_iter (iov_offset model, preUafBytes=1 -> leak starts at
  slab+0x55; taskOff=0xDB; listPrev at kern+3 = slab+0x58 -> slab=listPrev-0x54; clobber slab+0x60).
- cred: phase2 value is only a hint; after addr_limit=0xFFFFFFFF, find_cred SCANS the task page for a
  kernel ptr whose +4/+8 == our uid/gid (DEBUG_CREDENTIALS off, so no magic field) -> offset-free.
- Our config confirms compatibility: SLUB, NR_CPUS=4, DEBUG_LIST/SPINLOCK off, DEBUG_CREDENTIALS off,
  HARDENED_USERCOPY on (pipe R/W still works). PAGE_OFFSET=0xA0000000 -> only change isKernelPointer
  to 0xa0000000..0xf0000000 (observed ptrs ~0xd3xx).
- PLAN: port le1_root.c minimally (isKernelPointer + strip device-specific post-root to a root proof).

## *** ROOT ACHIEVED *** 2026-12-20
- Ported le1_root.c -> le1_mq.c (le1), ran on device. Full chain worked first try:
    phase1 task=0xd5044200; phase2 slab=0xd38c4600 clobber OK (attempt7) stack=0xd6c36000 cred=0xd3d31a00
    addr_limit @0xd6c36008 clobbered to 0xFFFFFFFF -> arbitrary kernel R/W via pipe
    cred uid/gid/suid/sgid/euid/egid/fsuid/fsgid zeroed (cred+0x04,32B); caps=~0 (cred+0x28..0x48);
    securebits cleared -> getuid()=0, setresuid(0,0,0) OK. Device stayed healthy (no reboot).
- cred ptr from phase2 (0xd3d31a00) was already valid (isKernelPointer), so find_cred scan not needed;
  phase2 cred read via the clobbered iov[13] worked -> our 4.9 cred offset hint happened to resolve, but
  find_cred remains as fallback.
- REMAINING BARRIER: SELinux still Enforcing (/sys/fs/selinux/enforce = 1), domain u:r:shell:s0. As uid=0
  the le1 process still gets EACCES on file writes (/data/local/tmp/ROOTED_OK) and reads (/data/system)
  -> MAC denies even root. DAC root done; MAC bypass is the next stage.
- cred patch is PER-PROCESS (le1 only); a fresh adb shell is still uid 2000. For a usable root session the
  exploit process must do the privileged work itself (or disable SELinux + spawn a root shell) in-process.
- NEXT: with arbitrary kernel R/W, set selinux_enforcing=0 (locate it without symbols: scan kernel .data,
  or patch via a known SELinux struct), then from the rooted+permissive process do partition work toward
  replacing Android with Linux. Keep le1 as the one-shot root primitive.

## SELinux disable primitive located 2026-12-20
- Dumped kernel from memory (le1x __kread) covering _text(0xA0008000)..0xA1800000; reconstructed symbols
  with vmlinux-to-elf (in docker python:3.11). kallsyms BASE_RELATIVE, relative_base=0xA0008000, 56067 syms.
- selinux_enforcing is a DATA symbol (KALLSYMS_ALL=n so not in kallsyms). Found via disassembly of
  sel_read_enforce (0xa0479b40): it does scnprintf(buf,12,"%d",selinux_enforcing); the literal loaded into
  lr (ldr lr,[pc,#0x58] @0xa0479b60 -> lit@0xa0479bc0) is &selinux_enforcing. Cross-checked: the "%d" fmt
  literal (0xa12fb2a0) reads as "%d\0"; __stack_chk_guard literal separated (0xa1715548).
- **selinux_enforcing = 0xa196fae0**. Live read via kernel R/W: *(0xa196fae0)=0x00000001 (enforcing). Writing
  0 there = system-wide permissive (reversible; reboot restores). Needed because SELinux blocks block-device
  reads even as uid=0 (confirmed: dd on every /dev/block/* -> EACCES while enforcing).
- Key kernel symbols (base 0xA0008000, no KASLR, stable across reboots): sel_read_enforce=0xa0479b40,
  sel_write_enforce=0xa047b2e0, selinux_status_update_setenforce=0xa048ca9c, avc_denied=0xa046f3e0.
- eMMC: mmcblk0 total = 15,388,672 KB (~14.67 GB). Big: p22=12.14GB (userdata), p16=1.5GB (system?),
  p19=512MB, p21=256MB. Also mmcblk0boot0/boot1/rpmb (4MB each), mtdblock0/romblock0 (6MB, block2mtd of eMMC p7, not SPI flash).
- Artifacts: dump/kernel/{kfull.bin(24MB raw),kfull.elf(symbols),lowmem16.bin,vectors.bin}.

## Block-device backup 2026-12-20
- SELinux set permissive (selinux_enforcing=0 @0xa196fae0) -> dd of block devices works as root.
- Dumped all partitions except p22 on-device to /data/local/tmp/kdump (root dd), chmod 0644, adb pull to
  host dump/device_partitions/ (2.6GB, 24 imgs). rpmb FAILED (RPMB needs special ioctl, not dd).
- p22 (/data, 13GB) streamed directly host-side via `adb exec-out le1x __permissive sh -c dd ... 2>/dev/null`
  (device-side stderr suppressed; first attempt was corrupted because adb exec-out merges stdout+stderr and
  le1x log lines leaked into the image -> fixed with 2>/dev/null on the device command). NOT committed to git.
- Partition map in device_partitions/PARTITIONS.md. No GPT (HiSilicon proprietary table). p3/p11 = Android
  boot images (ADVCA-signed, ANDROID!@0x2000); p16=/system p19=/vendor p21=/cache p22=/data; mtdblock0==
  romblock0==p7 (block2mtd on eMMC, not a separate SPI NOR). Images are .gitignored (too large / userdata privacy).
