#!/bin/bash
# Test only. Phase 2: boot the installed disk (stick still plugged, not first
# in boot order), with a data disk holding the ISO and the kit, and a blank
# 16 GB USB disk for the Windows stick maker run at first logon.
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
ISO=/mnt/mac/Users/you/Downloads/Windows11_Client_arm64_ko-kr_26300_9457.iso
cd ~/t70q/kit-test/${DIR:-full}
if [ ! -f data.img ]; then
  truncate -s 12G data.img
  printf 'label: dos\n,,7\n' | sfdisk --quiet data.img
  L=$(sudo losetup -fP --show data.img)
  sudo mkntfs -Q -L T70DATA ${L}p1 >/dev/null
  sudo mkdir -p /tmp/t70-data && sudo ntfs-3g ${L}p1 /tmp/t70-data
  sudo mkdir -p /tmp/t70-data/t70test
  sudo cp -r "$S/${KIT:-kit4}" /tmp/t70-data/t70test/kit
  sudo cp "$S/wintest/t70test/run-test.cmd" "$S/wintest/t70test/pick-disk.ps1" /tmp/t70-data/t70test/
  sudo sed -i 's/$/\r/' /tmp/t70-data/t70test/run-test.cmd
  sudo cp "$ISO" /tmp/t70-data/t70test/
  ls -la /tmp/t70-data/t70test
  sudo umount /tmp/t70-data && sudo losetup -d "$L"
fi
truncate -s 16G blank-usb.img
EXTRA="-drive if=none,format=raw,id=data,file=$PWD/data.img -device nvme,drive=data,serial=T70DATA -drive if=none,format=raw,id=blank,file=$PWD/blank-usb.img -device usb-storage,drive=blank,removable=on" \
VARS=$PWD/vars.fd MINUTES=${MINUTES:-150} EVERY=60 STICK_BOOT=0 python3 -I "$S/run-virt.py" ${RUN:-full-p2} $PWD/test-stick.img $PWD/target.img
