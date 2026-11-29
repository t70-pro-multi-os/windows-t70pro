#!/bin/bash
# Test only: stick image from the current kit by the Linux maker, plus the
# test answer file on a copy; blank target. Runs in the builder.
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
ISO=/mnt/mac/Users/you/Downloads/Windows11_Client_arm64_ko-kr_26300_9457.iso
KIT=/mnt/mac/Users/you/.tmp/teclast-t70pro/install-kit-20261126
cd /mnt/mac/Users/you/.tmp/teclast-t70pro/vmtest-20261126
rm -f stick.img test-stick.img target.img
truncate -s 16G stick.img
L=$(sudo losetup -fP --show stick.img)
trap 'sudo losetup -d "$L" 2>/dev/null || true' EXIT
sudo python3 -I "$KIT/make-usb.py" --iso "$ISO" --disk "$L" --yes 2>&1 | tr '\r' '\n' | grep -vE "iB of|scanned|^\s*$" > make-usb.log
sudo losetup -d "$L"; trap - EXIT
tail -3 make-usb.log
cp --sparse=always stick.img test-stick.img
mcopy -i test-stick.img@@1048576 "$S/autounattend-full.xml" ::/autounattend.xml
truncate -s 64G target.img
cp /usr/share/AAVMF/AAVMF_CODE.no-secboot.fd code.fd
cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
ls -ls
