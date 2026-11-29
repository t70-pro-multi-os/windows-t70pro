#!/bin/bash
# Test only: copy the stick the Linux maker wrote, add the test answer file,
# make an empty 64 GB target disk, and start phase 1 (stick boot).
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
cd ~/t70q/kit-test
L=$(cat loopdev)
sudo losetup -d "$L" || true
cp --sparse=always stick.img test-stick.img
mcopy -i test-stick.img@@1048576 "$S/autounattend-test.xml" ::/autounattend.xml
mdir -i test-stick.img@@1048576 ::/ | head -20
rm -f target.img && truncate -s 64G target.img
rm -rf ~/t70q/virt && mkdir -p ~/t70q/virt
MINUTES=240 EVERY=60 STICK_BOOT=1 python3 -I "$S/run-virt.py" p1 ~/t70q/kit-test/test-stick.img ~/t70q/kit-test/target.img
