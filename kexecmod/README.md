# kexec_tt01: soft-kexec module

Built out of tree against the v4.9.44 vendor-matching tree (`/src` in the
`tt01build` container), with `payload/zImage` = new kernel zImage with the
TT01 DTB appended, and `payload/hi3798cv200-tt01.dtb`:

    rm -f kexecmod/blobs.o   # incbin payload is not a make dependency
    make ARCH=arm CROSS_COMPILE=arm-linux-gnueabihf- HOSTCFLAGS=-fcommon M=kexecmod modules

`run-on-device.sh` is run as root via `le1x __permissive sh` (once per boot):
it runs the read-only `smpdump` module, a dry run, then the jump.
The trampoline copies the zImage to `load_addr` (0x02000000) so the new
kernel's PHYS_OFFSET is 0 and it uses all RAM.
