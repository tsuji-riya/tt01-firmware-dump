# Goal — NTT Docomo TT01 (HiSilicon Hi3798CV200 "bigfish")

対象: 自己所有の Android TV box。Cortex-A53 x4 (純正は AArch32 で動作), RAM 3GB, Android 8.0.0 (API26),
kernel 4.9.44_hi3798cv2x, SELinux Enforcing, security patch 2019-02-05。adb 経由 (`adb -s 192.168.1.191:5555`, shell=uid2000)。

## 最終目的
Android を Linux に置換し、**arm64 (AArch64) の mainline Linux で GUI デスクトップ (KDE Plasma など) が使える**状態にする
(Linux-under-Android ではない。ハードウェア接続=UART/eMMC 直結は不可)。

必須とする機能:
- **arm64**: カーネル・userland とも AArch64 (aarch64 ディストリビューション)。4 コア・全 RAM。
- **DRM ドライバ**: VO/VDP + HDMI TX を mainline の DRM/KMS ドライバとして動かす
  (モード設定・解像度変更・HDMI ホットプラグ)。それまでのつなぎに simple-framebuffer + simpledrm で HDMI コンソール。
- **GPU**: Mali-T720 (Midgard, `arm,malit720` @0xf9200000, IRQ JOB/MMU/GPU = SPI 142/141/143, clk CRG 0x124)
  を mainline **panfrost** + Mesa で動かし、DRM ドライバと組み合わせて GPU 合成のデスクトップにする。
- 有線 LAN, USB (EHCI/OHCI/xHCI), USB ストレージから rootfs 起動。
- 映像デコード (vfmw/VDEC): H.264 は linux-tt01 の `hi3798cv200_vdh` (V4L2 stateless) と
  `tools/tt01_vaapi.c` (VA-API) で動作。詳細は [vdec.md](vdec.md)。VP9/HEVC は未対応。

## 段階
1. [done] ファームのファイルシステム dump (dump/files, filelist.txt)。
2. [done] **ROOT 取得** — CVE-2019-2215 Bad Binder を arm32 移植 (`le1x`)。cred 改竄で uid=0 + 全 capability + カーネル任意 R/W。
3. [done] **SELinux permissive 化** (`le1x __permissive`)。
4. [done] **内部ダンプ** — eMMC 全パーティション (device_partitions/), live DT (dt/), kallsyms/config (live/)。
5. [done] **soft-kexec で自前 Linux (arm32)** — `kexec_tt01.ko` で Linux 7.3 (linux-tt01 `hi3798cv200-tt01`) に切替。
   全 RAM, 4 CPU (PSCI 無しの独自 SMP), 有線 LAN, USB3 ストレージの Alpine (armhf) を起動。eMMC/NAND 書き込み無し。
6. [done] **arm64 起動** — セキュア側から PERI_CTRL (AArch64 モード bit, RVBAR) を設定し、
   CPU を AArch64/EL3 でリセット。自作 EL3 ラッパー (`kexecmod/a64/bootwrap.S`、このリポジトリには未収録) → EL2 で arm64 カーネル (spin-table SMP)。
   2026-12-22 に実機で initramfs のシェルまで起動 (telnet, 有線 LAN, 約 9 秒)。CPU は 4 個すべて動作 (下の「CPU0 を arm64 で起動する方法」)。
   ジャンプ直後のリセットは、`device_shutdown()` で PCIe のクロックが止まった後に設定領域を読んだのが原因。PCI デバイスのドライバを先に外し、DMA も先に止めるよう修正済み。
   それでもジャンプ前に Android 側で止まることがまれにある (原因不明)。その場合は約 60 秒でウォッチドッグが再起動する。
7. [done] **HDMI コンソール** (1920x1080。2026-12-22 に画面表示を目視で確認) — ジャンプ直前に VDP の GFX レイヤ 0 を物理アドレスへ向け直して書き戻し (WBC) を止め、simple-framebuffer で使う (詳細は hdmi.md)。
8. [done] **arm64 rootfs** — Debian 13 (trixie) arm64 を USB (`/dev/sda`、ext4 をディスク全体に直接) から起動。
   2026-12-22 に実機で確認: ジャンプから SSH まで約 10 秒、systemd は `running` で失敗ユニット 0、NTP と `apt` も動作。
   ログインは SSH 鍵のみ (root のパスワードは未設定)。旧 armhf 版 Alpine は同じ USB の `/alpine-armv7` に保存。
   - 純正 Android は起動のたびに USB を書き込みマウントし、`/` を uid 1023・770 に変える。ジャンプ前に `sm unmount` し、init でも権限を戻す。
   - `/.dockerenv` があると systemd がコンテナと誤判定し、時刻同期などを止める。
   - `reboot` は SP805 に 0 を書くと約 179 秒待つ (カウンタ一周)。最小値の 1 に変えて解消 (Android に戻るまで約 36 秒)。
   - USB への書き込みは 12.8 MB/s、読み出しは 167 MB/s。
9. [完了] **GPU** — 2026-12-23 に実機で Mesa 25.0.7 (Debian 13) + panfrost の描画に成功。GLES 2.0、HDMI への `kmscube` 表示も目視で確認。
   - 自作テスト (1024x1024 の全画素を計算値と比較) は 4001 フレーム、4 プロセス並列とも一致。glmark2 は画面外の 15 シーンが完走 (build 約 113、phong 約 73、refract 約 11、terrain 約 3 fps、200 MHz)。
   - 修正 1 (RAM 破壊): Android の LAN ドライバ (higmac) には shutdown 処理がなく、ジャンプ後も旧リング (0xba608000) へ DMA を続けてページテーブルなどを壊していた。kexec モジュールがジャンプ直前に MAC を止めてリセットに固定する。修正後、最大 2.3 GB の監視で書き換わりなし。
   - 修正 2 (GPU タイムアウト): panfrost は MMU 割り込みを runtime resume でしか許可しないため、`CONFIG_PM` なし、または最初の省電力移行前だと、タイラーヒープの拡張で止まる。`CONFIG_PM=y` と、`panfrost_mmu_init()` での割り込み許可を追加。ドライバ再読み込み直後の初回テストは修正前 6/6 失敗、修正後 6/6 成功。
10. [完了] **DRM ドライバ** — `drivers/gpu/drm/hisilicon/hi3798cv200_vdp.c` (atomic KMS)。2026-12-23 に実機で動作。
   - simpledrm から自動で引き継ぐ。XRGB8888/ARGB8888、垂直同期つきページフリップ、fbcon、panfrost との連携。
   - 719 回のフリップが 16.679-16.687 ms 間隔、取りこぼし 0 (GPU・USB 負荷中も同じ)。`glmark2-es2-drm` の `-22` も解消。
   - 2026-12-26 に追加: EDID、解像度変更 (640x480 から 1920x1080、25-165 MHz)、HDMI 信号の停止、接続検知 (10 秒ごとの確認)。
     手元のディスプレイの 26 モードすべてを設定し、送信側の実測タイミングとリフレッシュレートが設定値と一致。EDID は 20 回連続で同じ内容。
   - Android の HDCP 2 エンジンが 56 ms ごとに DDC を使い続け、EDID 読み出しを妨げる。初期化時に止める。
   - 1080p60、1080p50、1680x1050、1280x720、1024x768、720x480、640x480 は目視でも確認。
     1920x1080 以外で出ていた黒い横線は、合成部 GP0 の寸法も変えるようにして解消。
   - HDMI ケーブルの抜き差し後も画面が戻ることを目視で確認。
   - 2026-12-26: 340 MHz まで拡張。1080p の 100/120/144 Hz を追加し、120 Hz (297 MHz) と 144 Hz (338.15 MHz) は目視でも確認。
     各 10 秒のフリップで 119.999 / 143.996 Hz、取りこぼし 0。
   - 未確認: 解像度変更後の HDMI 音声。未実装: 4K、カーソル用プレーン、HPD 割り込み (10 秒以内の差し替えは検知できない)。
11. [完了] **GUI** — Debian 13 + KDE Plasma (Wayland, KWin は panfrost の OpenGL で合成)。2026-12-26 に実機で動作。
   - 500 GB の USB-SATA ディスク (`174c:1153` AS2115) から起動。日本語表示、fcitx5 + Mozc、Firefox を導入。
   - **GPU の `INSTR_INVALID_PC`**: フラグメントシェーダからは同じ 16 MB 区画のブレンドシェーダしか呼べない。panfrost が離れた場所に
     置くと描画が失敗する (別区画に置く試験で 20/20 失敗、同じ区画で 0)。実行可能バッファを 1 区画にまとめて解消。
   - **AS2115 は SuperSpeed だと読み出しがすべて失敗** (原因は未調査)。initramfs が USB 3 ポートを切り、USB 2.0 で読む (約 27 MB/s)。
   - USB 2.0 ハブの先のマウスが `EBUSY` で開けない: 帯域割り当ての不足。`CONFIG_USB_EHCI_TT_NEWSCHED=y` で解消。
   - GPU を 200 MHz から 400 MHz に変更。glmark2 の全画面 (144 Hz、KWin 経由) は 50 → 85-98 FPS、800x600 の窓は 69 → 117 FPS。
     純正の表は 200-500 MHz が 0.88 V、600 MHz が 0.92 V、675 MHz が 0.98 V。
   - その後 500 MHz / 0.98 V に変更。500 MHz は純正どおりの 0.88 V だと CPU 全コア負荷中に GPU が固まり (`AS_ACTIVE bit stuck`)、
     再起動まで戻らない。0.92 V と 0.98 V では同じ試験 (各 24 秒を 2 回) でエラー 0。675 MHz は 0.98 V でも 2 回固まった。600 MHz の全コア負荷は未確認。
   - AS2115 が SuperSpeed で切断と再接続を繰り返すと、カーネルが init の前で止まる。`usb-storage` をモジュールにし、
     initramfs がこのブリッジの USB 3 ポートを切ってから読み込む。
   - **Firefox は GPU で描画する** (WebRender、WebGL 2): GLES 3.0 が必要だが、Debian の Mesa は T720 で 2.0 まで。
     `tools/mesa-25.0.7-t720-gles3.patch` を当てた Mesa を `/opt/mesa-es3` に置き、`/usr/local/bin/firefox-esr` だけが使う
     (`PAN_MESA_DEBUG=gl3`)。KDE は Debian の Mesa のまま。スクロール試験 (ロック解除時) は 37 → 45〜53 FPS、
     CPU 使用率 74 → 30〜56 %、GPU エラー 0。
     - T720 はテクスチャ入力とロード/ストアが r26/r27 を共有し、レジスタ割り当てに失敗して壊れたシェーダーを出していた。
     - 4x MSAA は書き出し先の surface stride が未設定で、色と深度が壊れていた。
     - 制限: 描画先は 1 枚だけ。2 枚目以降への出力 (MRT) は捨てるので、それを使う WebGL 2 のページは正しく映らない。
   - 圧縮スワップ: zram 1.5 GB (lz4)。Debian 側の `tt01-zram.service` で有効化。
12. [完了] **CPU の速度** — `drivers/cpufreq/hi3798cv200-cpufreq.c`。以前は Android が残した 1.2 GHz に固定だった。
   - 0.8 / 1.2 / 1.5 / 1.6 GHz を自動で切り替える。電圧は純正の範囲の上限 (0.87 / 0.99 / 1.10 / 1.15 V)。
     純正のハードウェア自動調整 (AVS) は使わない。有効にすると 1.5 GHz で 0.96 V まで下がり、実機が停止した。
   - 1.6 GHz は 40 秒の全コア負荷で計算ミス 0、約 65°C。80°C で自動的に遅くする。
   - 定格外: 1.7 GHz は `/sys/devices/system/cpu/cpufreq/boost` に 1 を書いたときだけ使う。1.8 GHz は 10 秒の試験に合格、1.85 GHz は計算ミスが出た。
13. [最終] 自力起動 — 毎回の Android → le1x → kexec をやめる (u-boot/ブートチェーン変更。書き込み前に要再確認)。

## ドライバ対応状況 (arm64, linux-tt01 の `hi3798cv200-tt01.dts` / `tt01.config`)
組み込み (実績あり、または標準ドライバ): UART, 有線 LAN, USB, USB ストレージ, USB キーボード/マウス, simpledrm。
モジュール (initramfs の init が 1 つずつ名前を出して読み込む。2026-12-22 に全部読み込んだ状態で実機が動作):

| 対象 | ドライバ | 備考 |
|---|---|---|
| GPIO, LED | pl061, leds-gpio | gpio12 bit2 = 赤, bit3 = 青, 負論理 |
| ウォッチドッグ, 再起動 | sp805_wdt | PSCI が無いので `reboot` はこれに依存 |
| 温度 | hi3798cv200_thermal (自作) | OTP 補正なしで最大 ±15°C ずれる。80°C で CPU を遅くする |
| 赤外線 | ir-hix5hd2 | キーマップ無し |
| PCIe, Wi-Fi | pcie-histb, rtl8821ae (RTL8812AE) | 実機で `wlan0` が出て、2.4/5 GHz のWPA2 接続・DHCP・往復 64 MB の転送 (MD5 一致) に成功。2.4 GHz で下り約 19 / 上り約 38 Mbit/s。5 GHz は VHT (11ac) で接続すると、AP からの自分宛てデータが一切届かず切断される (他局宛ての VHT80 フレームは復号できる。IQ 較正・BB/RF/AGC 表・広告能力の変更では直らず、原因は未特定)。そのためドライバで VHT を無効にし、11n 40 MHz で使う。これで DHCP、70 秒超の維持、往復 64 MB (MD5 一致、下り約 3 秒、上り約 150 Mbit/s) を確認。チップの省電力 (LPS) は応答が平均 100〜170 ms 遅れるため、`fwlps=0` で無効にして読み込む (平均約 3 ms)。この構成の Image をコールドブートし、5 GHz の自動接続と往復 64 MB (下り約 128 / 上り約 155 Mbit/s) を再確認。リンクが L0s に入ると戻らず設定領域が 0xffffffff になるため、DTS で ASPM を無効化 (`aspm-no-l0s; aspm-no-l1;`) |
| Bluetooth | btusb + btrtl | 実機でファームウェアの読み込みまで成功 (hci0)。通信は未確認 |
| GPU | panfrost (Mali-T720) | 実機で描画に成功 (GLES 2.0)。500 MHz 固定 |
| USB 音声 | snd-usb-audio | |
| HDMI 音声 | snd-hi3798cv200-hdmi (自作) | 48 kHz・16 bit・2ch のみ。実機で `tone` が最後まで再生、CTS 実測 148352 (59.94 Hz の期待値)。音は未確認 (手元のディスプレイが音声非対応)。詳細は [hdmi.md](hdmi.md) |
| 内蔵 eMMC | dw_mmc-hi3798cv200 | **読み取り専用**。DTS の `read-only` で、内容を変えるコマンドを MMC コア (自作の変更) がすべて拒否する。50 MHz・8 bit SDR。実機で認識し、p1/p3/p11/boot0 がダンプと一致 (約 43 MB/s) |

未対応: SPDIF・アナログ音声, USB OTG のデバイス側,
ハードウェア乱数, 暗号エンジン, I2C, 汎用 SPI, 2 つ目の LAN (gmac0)。
SD と NAND は意図的に無効のまま。
eMMC の拒否は許可リスト方式で、`blockdev --setrw`・`force_ro`・`MMC_IOC_CMD` でも書けない。ただし `/dev/mem` でコントローラを直接操作する場合は防げない。
SPI flash は無い (Android の `mtd0` は eMMC p7 の block2mtd、SPI デバイスは 0 個、純正 DTB でもコントローラは `disabled`)。

## CPU0 を arm64 で起動する方法
- CPU1-3 は PERI_CTRL の AArch64 モード bit と RVBAR に従うが、CPU0 は bit を立ててもリセット後に必ず AArch32 で起動する。
- リセット先の 0xffff0000 は ROM ではなく、セキュア側からだけ読み書きできる SRAM。純正のスタブがここで Non-secure に落としてから
  0xf8000084 のアドレスへ飛ぶため、飛んだ先では RMR (AArch64 への切り替え要求) を使えなかった。
- 対策: ラッパー (`bootwrap.S`) が CPU0 をリセットしている間にスタブを 5 命令の `rmr_stub` に置き換える。
  CPU0 はセキュア状態のまま RMR に 3 を書いて WFI に入り、AArch64/EL3 で RVBAR から起動し直す。以降は CPU1-2 と同じ。
- SRAM の書き換えは電源断やリセットで消える (flash は書かない)。
- 2026-12-22 に実機で 6 回起動し、毎回 4 コア。うち 3 回は全コアの負荷テスト (md5 の一致) も合格。
- 同じ日の連続リセット中に Wi-Fi カードが PCIe から見えなくなった (`Device not found`)。3 コア版と純正 Android でも見えないので 4 コア化が原因ではない。
  基板に PERST# の GPIO が無く、電源の入れ直しで復帰した。その後 4 コアで `wlan0` が出て、5 GHz 接続で往復 64 MB (下り約 133 / 上り約 152 Mbit/s、全コア負荷中も下り約 146 Mbit/s、MD5 一致)、ping 90/90 (平均 4.2 ms) を確認。

## 現在地
段階8 まで完了 (arm64 の Debian 13 が 4 コアで動作、HDMI コンソール表示、Wi-Fi 通信)。GPU (段階9) も動作。DRM ドライバ (段階10) も解像度変更と EDID まで動作。次は GUI。
デバッグの障害: シリアルコンソール無し、ウォッチドッグリセットで RAM/レジスタが全消去されるためログを持ち越せない (LED マーカーのみ)。
