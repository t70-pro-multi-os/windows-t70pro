#!/bin/bash
# Test only: NTFS data disk with the current kit and the load test, and a
# fresh qcow2 overlay on the installed target. Runs in the builder.
set -euo pipefail
M=/mnt/mac/Users/you/.tmp/teclast-t70pro
W=~/t70q/vmtest-20261126
cd $W
rm -f data.img
truncate -s 1G data.img
printf 'label: dos\n,,7\n' | sfdisk --quiet data.img
L=$(sudo losetup -fP --show data.img); sudo udevadm settle
sudo mkntfs -Q -L T70DATA ${L}p1 >/dev/null
sudo mkdir -p /tmp/t70-data && sudo ntfs-3g ${L}p1 /tmp/t70-data
sudo mkdir -p /tmp/t70-data/t70test
sudo cp -r $M/install-kit-20261126 /tmp/t70-data/t70test/kit
sudo cp $M/vmtest-20261126/t70test/t70devnode.exe $M/vmtest-20261126/t70test/infverif.exe $M/vmtest-20261126/t70test/devcon.exe /tmp/t70-data/t70test/
for f in run-test.cmd order.txt; do sed 's/$/\r/' $M/vmtest-20261126/t70test/$f | sudo tee /tmp/t70-data/t70test/$f >/dev/null; done
for s in ${SKIP:-}; do echo skip | sudo tee /tmp/t70-data/t70test/skip-$s >/dev/null; done
ls /tmp/t70-data/t70test
sudo umount /tmp/t70-data && sudo losetup -d "$L"
rm -f overlay.qcow2
qemu-img create -q -f qcow2 -b target.img -F raw overlay.qcow2
cp vars-after-p1.fd vars-p2.fd
