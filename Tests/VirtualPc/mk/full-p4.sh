#!/bin/bash
# Test only: refresh the data disk (kit6, fixed disk picker), make the
# installed Windows run the test at its next logon (all-users Startup
# folder, since first-logon commands run only once), then boot it.
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
cd ~/woaq/kit-test/full2
L=$(sudo losetup -fP --show data.img); sudo udevadm settle; sleep 1
sudo mkdir -p /tmp/woa-data && sudo ntfs-3g ${L}p1 /tmp/woa-data
sudo mv /tmp/woa-data/woatest/kit /tmp/woa-data/woatest/kit5-old
sudo mv /tmp/woa-data/woatest/result /tmp/woa-data/woatest/result-1
sudo cp -r "$S/kit6" /tmp/woa-data/woatest/kit
sudo cp "$S/wintest/woatest/pick-disk.ps1" /tmp/woa-data/woatest/pick-disk.ps1
ls /tmp/woa-data/woatest
sudo umount /tmp/woa-data && sudo losetup -d "$L"
L=$(sudo losetup -fP --show target.img); sudo udevadm settle; sleep 1
sudo mkdir -p /tmp/woa-tgt && sudo ntfs-3g ${L}p3 /tmp/woa-tgt
SU="/tmp/woa-tgt/ProgramData/Microsoft/Windows/Start Menu/Programs/StartUp"
printf '@echo off\r\nfor %%%%d in (D E F G H I J K L M) do @if exist %%%%d:\\woatest\\run-test.cmd call %%%%d:\\woatest\\run-test.cmd %%%%d:\r\n' | sudo tee "$SU/woatest.cmd" >/dev/null
cat "$SU/woatest.cmd"
sudo umount /tmp/woa-tgt && sudo losetup -d "$L"
EXTRA="-drive if=none,format=raw,id=data,file=$PWD/data.img -device nvme,drive=data,serial=WOADATA -drive if=none,format=raw,id=blank,file=$PWD/blank-usb.img -device usb-storage,drive=blank,removable=on" \
VARS=$PWD/vars.fd MINUTES=180 EVERY=60 STICK_BOOT=0 python3 -I "$S/run-virt.py" full2-p4 $PWD/test-stick.img $PWD/target.img
