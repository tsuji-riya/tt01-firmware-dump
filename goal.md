# Goal — HUAWEI MediaQ M380-60 / NTT Docomo TT01 (HiSilicon Hi3798CV200 "bigfish")

対象: 自己所有の Android TV box。arm32 (armv7l), Android 8.0.0 (API26), kernel 4.9.44_hi3798cv2x,
SELinux Enforcing, security patch 2019-02-05。adb 経由 (`adb -s 192.168.1.191:5555`, shell=uid2000)。

## 最終目的
Android を Linux に置換する(Linux-under-Android ではない。ハードウェア接続=UART/eMMC 直結は不可)。

## 段階
1. [done] ファームのファイルシステム dump (dump/files, filelist.txt)。
2. [done] **ROOT 取得** — CVE-2019-2215 Bad Binder を arm32 移植 (le1-root ベース, le1_mq.c)。
   cred 改竄で uid=0 + 全 capability + カーネル任意 R/W。詳細は findings.md。
   - 制約: cred 改竄はプロセス単位。addr_limit によるカーネル R/W は execve でリセット
     (uid=0 は exec 後も維持)。
3. [次段] **SELinux permissive 化 + 使える root** — Enforcing のままだと uid=0 でも MAC が
   ファイル/デバイス操作を拒否。カーネル R/W で `selinux_enforcing=0` を書く(シンボル無しのため
   アドレス特定が課題: カーネルイメージをメモリから dump→オフライン解析で特定、が有力)。
   exec 前にプロセス内で無効化 → その後 root+permissive で任意コマンドを exec。
4. [依頼] **端末内部の解析用ダンプ** — root でハードウェア/ブロックデバイスを read し、
   本体 eMMC/NAND・全ブロックデバイス(SPI flash 含む)をホストへバックアップ。
   まず列挙とサイズ確認→スコープ合意→ストリーミング dump (dd → stdout → adb → host)。
5. [最終] 取得情報を基に Linux 置換(パーティション書き込み)。

## 現在地
段階2まで完了。段階4(内部ダンプ)に着手中。段階3(SELinux)は必要に応じて。
