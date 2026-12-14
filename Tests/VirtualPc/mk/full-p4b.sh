#!/bin/bash
# Test only: boot the installed Windows with the data disk and the blank stick.
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
cd ~/woaq/kit-test/full2
EXTRA="-drive if=none,format=raw,id=data,file=$PWD/data.img -device nvme,drive=data,serial=WOADATA -drive if=none,format=raw,id=blank,file=$PWD/blank-usb.img -device usb-storage,drive=blank,removable=on,serial=WOABLANK" \
VARS=$PWD/vars.fd MINUTES=180 EVERY=60 STICK_BOOT=0 python3 -I "$S/run-virt.py" ${RUN:-full2-p4} $PWD/test-stick.img $PWD/target.img
