cd /data/local/tmp
id; getenforce
insmod smpdump_tt01.ko
dmesg | grep "smpdump:" > /data/local/tmp/smpdump.txt
chmod 644 /data/local/tmp/smpdump.txt
echo "SMPDUMP lines: $(wc -l < /data/local/tmp/smpdump.txt)"
grep "SYM" /data/local/tmp/smpdump.txt
insmod kexec_tt01.ko do_jump=0
dmesg | grep kexec_tt01 | tail -3
rmmod kexec_tt01
echo DRYRUN_DONE
sync
nohup insmod kexec_tt01.ko do_jump=1 >/dev/null 2>&1 &
sleep 1
echo JUMP_LAUNCHED
