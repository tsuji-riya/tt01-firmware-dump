# 映像デコーダ (VDH) — H.264

Hi3798CV200 の専用デコード回路。純正 Android の動作記録とデコード結果から仕様を割り出し、
mainline 用ドライバを書いた。

| 部分 | 場所 |
|---|---|
| カーネル (V4L2 stateless, スライス単位) | linux-tt01 `drivers/media/platform/hisilicon/hi3798cv200_vdh.c` |
| VA-API ドライバ (Firefox, ffmpeg, mpv 用) | [tools/tt01_vaapi.c](tools/tt01_vaapi.c) → `/usr/lib/aarch64-linux-gnu/dri/panfrost_drv_video.so` |

## ハードウェア
- レジスタ 0xf8c30000 (VDH +0, SCD +0xc000, SMMU +0xf000)、GIC SPI 95、CRG 0x78
  (bit0 clock, bit4 全体リセット, bit5 SCD リセット)。
- SMMU は Android のページテーブルを持ったまま残るため、毎回バイパス (+0xf000 bit0) にする。
- 完了は +0x1c の bit17。bit16:0 は復号した区間の数。
- 入力は emulation prevention byte (00 00 03 の 03) を除いた NAL。
- 出力はタイル形式の NV21 で、CPU が NV12 に直す (1080p で 1 枚約 3 ms)。タイルは 256x16 (色差 256x8)、
  64 バイト幅の 4 列。各列は 2 行おき 4 行ずつの組で、奇数番目のタイル行は偶数行と奇数行が入れ替わる。
- +0x0c の bit13 で NV12 を直接出せるが、色差の一部が重複して壊れるので使わない。

## 対応範囲
- H.264 Constrained Baseline / Main / High、8 bit 4:2:0、プログレッシブ、最大 1920x1088。
- 非対応: インターレース、10 bit、VP9、HEVC、4K。Firefox は自動でソフトウェア復号に戻る
  (インターレースと VP9 で確認。10 bit の H.264 は試験用の動画で再生が始まらず、原因は未調査)
  (ffmpeg コマンドはインターレースでエラーになる)。
- CMA 256 MB。1080p は 1 枚で約 7 MB 使い、参照枚数の多い 1080p を 2 本同時に流すと足りなくなって
  片方がエラーになることがある。
- `v4l2-compliance` は 49 項目中 48 合格。残る 1 件 (CREATE_BUFS のフラグ検査) は、CPU が速く読めるよう
  常にキャッシュ可能なメモリを使うため。

## 検証 (Debian 13, 2026-12-26)
- 5 本 (720p/1080p/480p、CABAC/CAVLC、B フレーム、重み付き予測、temporal direct、量子化行列、
  複数スライス) と、途中で解像度が変わる 1 本が ffmpeg のソフトウェア復号とビット単位で一致。
- 復号速度は 1080p で約 100 fps。
- Firefox 1080p30: ソフトウェア復号は CPU 90%、213 枚中 135 枚脱落 → ハードウェア復号は CPU 45%、211 枚中 2 枚脱落。
- Firefox でローカルの 1080p30 を 12 分連続再生: 毎秒 30 枚を維持し、メモリ・fd の増加と GPU エラーなし。
- MSE (YouTube と同じ方式) で 720p/1080p を 5 回切り替えても 564 枚中の脱落は 2 枚。
- YouTube の長時間再生は未確認。自動操作の Firefox では、ソフトウェア復号でも約 1 分で YouTube 側がエラーになる。
- 60 fps は次の節。

## 60 fps の再生 (2026-12-26)
**注意**: 全画面の結果は映像レイヤ対応の画面ドライバーでの値。その後に原因不明の黒画面が起き、実機は対応前のドライバーに戻してある (hdmi.md の「未解決」)。

復号は毎秒 60 枚で追いつく。落ちていたのは表示側で、出力は 1920x1080@144。

| 再生 | 変更前の脱落 | 変更後の脱落 |
|---|---|---|
| ローカル 1080p60、ウィンドウ | 89-111 / 422 | 3-13 / 422 |
| ローカル 1080p60、全画面 | 226 / 422 | 7-14 / 422。5 分連続では 18,000 枚中 36 枚 (GPU 使用なし) |
| YouTube 1080p60、開いて約 70 秒 | 487 / 501 | 127 / 651 |
| YouTube 720p60、開いて約 70 秒 | - | 52 / 481 |

脱落は Firefox の集計。YouTube の値は 1 回ずつの測定で、画面に出た枚数は確認していない。

- Firefox は映像を別の面として KWin に渡す (`gfx.webrender.compositor.force-enabled` と
  `gfx.webrender.layer-compositor`)。ページへの描き込みが無くなり GPU 負荷が約半分になる。
  代わりに普通のページのスクロールは毎秒 68 回から 55 回に下がった。
- 全画面では KWin が NV12 をそのまま DRM に渡し、VDP の映像レイヤが表示する (hdmi.md)。
  条件は、マウスポインタが隠れていることと、映像の上に何も無いこと。KWin 6.3 は 1 面しか直接表示できない。
  **YouTube の全画面は、操作ボタン用の透明な面が残るため条件を満たさず、GPU で合成される。**
- Firefox は CPU が混むと「ハードウェア復号が遅い」と判断してソフトウェア復号に切り替え、さらに遅くなる。
  `media.ffmpeg.disable-software-fallback` で止めた。
- `vm.watermark_boost_factor = 0` (`/etc/sysctl.d/90-tt01.conf`)。既定値では kswapd が CPU の 20-40% を使っていた。
- この方式の Firefox は、シークや画質切り替えで古くなった映像の `wl_buffer` をタブを閉じるまで破棄しない。
  1 回に約 35 MB ずつ CMA (256 MB) を失い、4 回ほどでハードウェア復号が止まった。
  `tt01_vaapi.c` は閉じたデコーダーを 4 個まで保管し、同じ解像度の次のデコーダーで使い回す (同じ動画の繰り返しで 34 MB、720p と 1080p の交互で 50 MB のまま一定)。
  ライブラリが途中で外れないよう `-Wl,-z,nodelete` を付けてビルドする。
- YouTube に残る制約は CPU。1.6 GHz の 4 コアが 85-90% で、ページの JavaScript が 1 コアの約 85%、KWin が約 60%
  (その約 18% はソフトウェア描画のマウスポインタ)。開いた直後の 1 分は半分以上落ちる。
- KWin に CAP_SYS_NICE やリアルタイム優先度を与えてはいけない。RLIMIT_RTTIME (200 ms) を超えて強制終了される。

## Firefox
- サンドボックスは `/dev/video*` を許すが `/dev/media*` を許さないため、VA-API ドライバは
  media request を使わない。サンドボックスは既定のままでよい。
- `__EGL_VENDOR_LIBRARY_FILENAMES` で /opt を指すと復号プロセスが読めず、ソフトウェア復号に戻る。
  `/opt/mesa-es3/bin/run` からこの変数を外した (LD_LIBRARY_PATH だけで改造版 Mesa が使われる)。
- YouTube は既定で VP9/AV1 を送るので、`/etc/firefox-esr/tt01-video.js` で H.264 を優先させる
  (上限は 1080p。戻すにはこのファイルを消す):

  ```js
  pref("media.mediasource.vp9.enabled", false);
  pref("media.av1.enabled", false);
  pref("gfx.webrender.compositor.force-enabled", true);
  pref("gfx.webrender.layer-compositor", true);
  pref("media.ffmpeg.disable-software-fallback", true);
  ```

## 起動セット
`boot/kexec64_tt01.ko` + `boot/Image-arm64` + `boot/hi3798cv200-tt01-arm64.dtb`。
