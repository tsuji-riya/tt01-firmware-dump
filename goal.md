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
- 目標 (難度高): 映像デコード (vfmw/VDEC)。mainline に相当ドライバが無く公開ソースも無いため、
  当面はソフトウェアデコード。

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
8. [次] **GPU** — panfrost 用の Mali-T720 DT ノード (クロック, 電源/レギュレータ, リセット) を用意して Mesa で動作確認。
9. [次] **DRM ドライバ** — Hi3798CV200 VO/VDP + HDMI TX の mainline DRM/KMS ドライバを作る
   (純正は 4.9 カーネル組み込みでソース非公開。HiSTB SDK 等の参考資料と純正レジスタ設定の観察から)。
10. [次] **GUI** — aarch64 ディストリビューション + KDE Plasma (Wayland, panfrost + DRM)。
11. [最終] 自力起動 — 毎回の Android → le1x → kexec をやめる (u-boot/ブートチェーン変更。書き込み前に要再確認)。

## ドライバ対応状況 (arm64, linux-tt01 の `hi3798cv200-tt01.dts` / `tt01.config`)
組み込み (実績あり、または標準ドライバ): UART, 有線 LAN, USB, USB ストレージ, USB キーボード/マウス, simpledrm。
モジュール (initramfs の init が 1 つずつ名前を出して読み込む。2026-12-22 に全部読み込んだ状態で実機が動作):

| 対象 | ドライバ | 備考 |
|---|---|---|
| GPIO, LED | pl061, leds-gpio | gpio12 bit2 = 赤, bit3 = 青, 負論理 |
| ウォッチドッグ, 再起動 | sp805_wdt | PSCI が無いので `reboot` はこれに依存 |
| 温度 | hi3798cv200_thermal (自作) | OTP 補正なしで最大 ±15°C ずれる。保護用のトリップ点は無し |
| 赤外線 | ir-hix5hd2 | キーマップ無し |
| PCIe, Wi-Fi | pcie-histb, rtl8821ae (RTL8812AE) | 実機で `wlan0` が出て、2.4/5 GHz のWPA2 接続・DHCP・往復 64 MB の転送 (MD5 一致) に成功。2.4 GHz で下り約 19 / 上り約 38 Mbit/s。5 GHz は VHT (11ac) で接続すると、AP からの自分宛てデータが一切届かず切断される (他局宛ての VHT80 フレームは復号できる。IQ 較正・BB/RF/AGC 表・広告能力の変更では直らず、原因は未特定)。そのためドライバで VHT を無効にし、11n 40 MHz で使う。これで DHCP、70 秒超の維持、往復 64 MB (MD5 一致、下り約 3 秒、上り約 150 Mbit/s) を確認。チップの省電力 (LPS) は応答が平均 100〜170 ms 遅れるため、`fwlps=0` で無効にして読み込む (平均約 3 ms)。この構成の Image をコールドブートし、5 GHz の自動接続と往復 64 MB (下り約 128 / 上り約 155 Mbit/s) を再確認。リンクが L0s に入ると戻らず設定領域が 0xffffffff になるため、DTS で ASPM を無効化 (`aspm-no-l0s; aspm-no-l1;`) |
| Bluetooth | btusb + btrtl | 実機でファームウェアの読み込みまで成功 (hci0)。通信は未確認 |
| GPU | panfrost (Mali-T720) | 実機で Mali-T720 を認識 (renderD128)。描画は未確認。200 MHz 固定 |
| USB 音声 | snd-usb-audio | |
| HDMI 音声 | snd-hi3798cv200-hdmi (自作) | 48 kHz・16 bit・2ch のみ。実機で `tone` が最後まで再生、CTS 実測 148352 (59.94 Hz の期待値)。音は未確認 (手元のディスプレイが音声非対応)。詳細は [hdmi.md](hdmi.md) |
| 内蔵 eMMC | dw_mmc-hi3798cv200 | **読み取り専用**。DTS の `read-only` で、内容を変えるコマンドを MMC コア (自作の変更) がすべて拒否する。50 MHz・8 bit SDR。実機で認識し、p1/p3/p11/boot0 がダンプと一致 (約 43 MB/s) |

未対応: SPDIF・アナログ音声, CPU の周波数・電圧制御, USB OTG のデバイス側,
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
段階7 まで完了 (arm64 Linux が 4 コアで動作、HDMI コンソール表示、Wi-Fi 通信)。次は arm64 の rootfs 起動, GPU。
デバッグの障害: シリアルコンソール無し、ウォッチドッグリセットで RAM/レジスタが全消去されるためログを持ち越せない (LED マーカーのみ)。
