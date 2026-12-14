#!/bin/bash
# Test only: NTFS data disk with the current kit and the load test, and a
# fresh qcow2 overlay on the installed target. Runs in the builder.
set -euo pipefail
M=/mnt/mac/Users/you/.tmp/teclast-t70pro
W=~/woaq/vmtest-20261126
cd $W
rm -f data.img
truncate -s 1G data.img
printf 'label: dos\n,,7\n' | sfdisk --quiet data.img
L=$(sudo losetup -fP --show data.img); sudo udevadm settle
sudo mkntfs -Q -L WOADATA ${L}p1 >/dev/null
sudo mkdir -p /tmp/woa-data && sudo ntfs-3g ${L}p1 /tmp/woa-data
sudo mkdir -p /tmp/woa-data/woatest
sudo cp -r $M/install-kit-20261126 /tmp/woa-data/woatest/kit
sudo cp $M/vmtest-20261126/woatest/woadevnode.exe $M/vmtest-20261126/woatest/infverif.exe $M/vmtest-20261126/woatest/devcon.exe /tmp/woa-data/woatest/
for f in run-test.cmd order.txt; do sed 's/$/\r/' $M/vmtest-20261126/woatest/$f | sudo tee /tmp/woa-data/woatest/$f >/dev/null; done
for s in ${SKIP:-}; do echo skip | sudo tee /tmp/woa-data/woatest/skip-$s >/dev/null; done
ls /tmp/woa-data/woatest
sudo umount /tmp/woa-data && sudo losetup -d "$L"
rm -f overlay.qcow2
qemu-img create -q -f qcow2 -b target.img -F raw overlay.qcow2
cp vars-after-p1.fd vars-p2.fd
