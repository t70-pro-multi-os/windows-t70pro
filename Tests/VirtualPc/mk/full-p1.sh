#!/bin/bash
# Test only. Fresh stick from kit3 by the Linux maker, the full test answer
# file on a copy, a blank target, then phase 1 (stick boot).
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
ISO=/mnt/mac/Users/you/Downloads/Windows11_Client_arm64_ko-kr_26300_9457.iso
W=~/woaq/kit-test/${DIR:-full}
mkdir "$W" && cd "$W"
truncate -s 16G stick.img
L=$(sudo losetup -fP --show stick.img)
sudo python3 -I "$S/${KIT:-kit3}/make-usb.py" --iso "$ISO" --disk "$L" --yes 2>&1 | tr '\r' '\n' | grep -vE "iB of|scanned|^\s*$" > make-usb.log
sudo losetup -d "$L"
tail -3 make-usb.log
cp --sparse=always stick.img test-stick.img
mcopy -i test-stick.img@@1048576 "$S/autounattend-full.xml" ::/autounattend.xml
truncate -s 64G target.img
cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
VARS=$PWD/vars.fd MINUTES=60 EVERY=60 STICK_BOOT=1 python3 -I "$S/run-virt.py" ${RUN:-full-p1} $PWD/test-stick.img $PWD/target.img
