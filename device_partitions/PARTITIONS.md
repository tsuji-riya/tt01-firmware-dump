# TT01 / Hi3798CV200 block device map (dumped 2026-12-20)

eMMC `mmcblk0` total 30,777,344 sectors × 512 = 15,757,999,616 B (~14.67 GiB).
No standard GPT at LBA1 (HiSilicon proprietary partition table). Identities below are
inferred from on-disk magic bytes and embedded strings.

| dev | size | ext4? | identity (inferred) |
|-----|------|-------|---------------------|
| mmcblk0p1  | 1 MB    | no  | 1st-stage loader (ver 1.5.2, 2017/12/05) — fastboot/xloader |
| mmcblk0p2  | 1 MB    | no  | U-boot env / bootargs (bootdelay=0, baudrate=115200, ipaddr=192.168.1.10) |
| mmcblk0p3  | 32 MB   | no  | Android boot image (ANDROID!@0x2000, HiSilicon ADVCA signed) — boot or recovery |
| mmcblk0p4  | 2 MB    | no  | deviceinfo/factory (serial HMW830212b, model EC6118SV5) |
| mmcblk0p5  | 8 MB    | no  | baseparam (BASE_TABLE display/key params) |
| mmcblk0p6  | 8 MB    | no  | fastboot/loader stage (98cv200, 2017) |
| mmcblk0p7  | 6 MB    | no  | reserved (empty) |
| mmcblk0p8  | 8 MB    | no  | logo (LOGO_TABLE boot logo) |
| mmcblk0p9  | 8 MB    | no  | logobak (LOGO_TABLE) |
| mmcblk0p10 | 16 MB   | ext4| /iwedia (middleware data) |
| mmcblk0p11 | 32 MB   | no  | Android boot image (ANDROID!@0x2000, ADVCA signed) — boot or recovery |
| mmcblk0p12 | 32 MB   | no  | reserved/spare (empty) |
| mmcblk0p13 | 32 MB   | no  | ADVCA-signed image (recovery2 / backup kernel) |
| mmcblk0p14 | 8 MB    | no  | reserved (empty) |
| mmcblk0p15 | 4 MB    | no  | reserved (empty) |
| mmcblk0p16 | 1.5 GB  | ext4| /system |
| mmcblk0p17 | 32 MB   | ext4| securestore |
| mmcblk0p18 | 32 MB   | ext4| securestorebak |
| mmcblk0p19 | 512 MB  | ext4| /vendor |
| mmcblk0p20 | 32 MB   | ext4| /databackup |
| mmcblk0p21 | 256 MB  | ext4| /cache |
| mmcblk0p22 | 13 GB   | ext4| /data (userdata) — streamed separately, NOT in git |
| mmcblk0boot0 | 4 MB  | no  | eMMC boot HW partition 0 (bootrom first stage) |
| mmcblk0boot1 | 4 MB  | no  | eMMC boot HW partition 1 |
| mmcblk0rpmb  | 4 MB  | —   | RPMB (replay-protected) — not dumpable via block read (dd EACCES) |
| mtdblock0  | 6 MB    | no  | SPI NOR boot flash ("BOOTINF", 2014) — IDENTICAL to romblock0 |
| romblock0  | 6 MB    | no  | SPI NOR (read-only alias of mtdblock0) |

Notes:
- p3 and p11 are both Android boot images; one is `boot`, the other `recovery`
  (both carry a "recovery" string in the ramdisk; distinguish by unpacking each).
- ADVCA = HiSilicon Advanced Conditional Access signed-image wrapper (8 KB header
  before the ANDROID! payload at 0x2000).
- rpmb could not be imaged (RPMB is accessed via a special ioctl protocol, not plain dd).
