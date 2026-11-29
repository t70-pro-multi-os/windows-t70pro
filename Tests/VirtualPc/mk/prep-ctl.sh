#!/bin/bash
# Test only: the same stick with the LabConfig line removed from the launcher.
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
cd ~/t70q/kit-test
mkdir -p ctl && cd ctl
cp --sparse=always ../test-stick.img ctl-stick.img
mcopy -o -i ctl-stick.img@@1048576 ::/sources/boot.wim boot.wim
wimlib-imagex extract boot.wim 2 /T70/StartT70Setup.cmd --dest-dir=. --no-acls
grep -v "LabConfig" StartT70Setup.cmd > noLab.cmd
diff StartT70Setup.cmd noLab.cmd || true
wimlib-imagex update boot.wim 2 --command="add noLab.cmd /T70/StartT70Setup.cmd"
mcopy -o -i ctl-stick.img@@1048576 boot.wim ::/sources/boot.wim
rm -f target.img && truncate -s 64G target.img
cp /usr/share/AAVMF/AAVMF_VARS.fd vars.fd
VARS=$PWD/vars.fd MINUTES=25 EVERY=60 STICK_BOOT=1 python3 -I "$S/run-virt.py" ctl $PWD/ctl-stick.img $PWD/target.img
