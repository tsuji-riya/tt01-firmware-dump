# TT01 (HUAWEI MediaQ M380-60 / Hi3798CV200) firmware dump & root research

ドコモ TT01 / HUAWEI MediaQ M380-60、HiSilicon Hi3798CV200 "bigfish"、Android 8.0.0、
kernel 4.9.44_hi3798cv2x、armv7l、ビルド 1.1.93.107 の調査アーカイブ（私的研究、private）。

## 内容
- `files/` … 端末の /system・/vendor をファイル単位でダンプしたもの（約3,000ファイル、shell 権限で読めたもの）。
  bit-exact ではなく、boot/recovery/modem/userdata は含まない。
- `failed.txt` … shell 権限で読めず取得できなかった35ファイルの一覧。
- `binder_offset.py` … CVE-2019-2215 向け binder_thread オフセット計算（android-4.9-o ソース＋端末の config から、自己検証付き）。
- `tools/` … 調査に使った static ARM バイナリ（bb_leak 等）と leak 出力。
- `findings.md` … 調査の全記録（到達点・確定事項・root の壁・残ルート）。詳細はこれを参照。

## 要約
- 達成: ファイル単位ダンプ、exploit チェーンの offset 解析（wait=0x50 / task=0x130）と read-only 実証（reclaim 100%）。
- 未達: root（phase2 がカーネル内部レイアウト依存で決定的にフリーズ。kallsyms/vmlinux/ソースが無く解決不可）。
  root が前提の生パーティションダンプ・Linux 化も未達。
