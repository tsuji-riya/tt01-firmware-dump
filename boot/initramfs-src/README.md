# TT01 initramfs (embedded in the soft-kexec zImage)

`init` + `bin/udhcpc.script` here, plus a static armhf busybox (with applet
symlinks) as `bin/busybox`, make up the initramfs. `initramfs.list` adds
`/dev/console`. The built archive is `../initramfs.cpio.gz`.

Build (in the `tt01build` container, sources copied to `/initramfs`):

    scripts/config --set-str INITRAMFS_SOURCE '/initramfs /initramfs.list' \
        -d INITRAMFS_COMPRESSION_GZIP -e INITRAMFS_COMPRESSION_XZ
    make olddefconfig && make zImage

`init` mounts the first ext4 USB disk with /sbin/init and switch_roots into
it. Before that it adds a no-password debug telnetd line to the rootfs
inittab and turns on rc_logger: remove both once the rootfs boots reliably.
