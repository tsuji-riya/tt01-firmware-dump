#!/bin/sh
f="$1"; mkdir -p "files$(dirname "$f")"
adb -s 192.168.1.191:5555 pull -a "$f" "files$f" >/dev/null 2>>pull_err.log || echo "$f" >> failed.txt
