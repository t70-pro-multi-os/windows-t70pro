#!/bin/bash
# Test only: keep booting the installed overlay (Windows restarts end QEMU
# because of -no-reboot) until the load test wrote result/load.log "done".
set -uo pipefail
cd ~/woaq/vmtest-20261126
for n in 2 3 4 5 6 7; do
  EXTRA="-drive if=none,format=raw,id=data,file=$PWD/data.img -device nvme,drive=data,serial=WOADATA" \
  TARGET_FMT=qcow2 BASE=. VARS=$PWD/vars-p2.fd MINUTES=90 EVERY=60 STICK_BOOT=0 \
    python3 -I run-virt-tcg.py p$n $PWD/test-stick.img $PWD/overlay.qcow2 > p$n.log 2>&1
  tail -1 p$n.log
  L=$(sudo losetup -rfP --show data.img); sudo udevadm settle
  sudo ntfs-3g -o ro ${L}p1 /tmp/woa-data
  if grep -q "^done" /tmp/woa-data/woatest/result/load.log 2>/dev/null; then
    rm -rf result-p2; cp -r /tmp/woa-data/woatest/result result-p2
    sudo umount /tmp/woa-data; sudo losetup -d $L; echo "result after p$n"; exit 0
  fi
  ls /tmp/woa-data/woatest/result 2>/dev/null | tr '\n' ' '
  sudo umount /tmp/woa-data; sudo losetup -d $L
done
echo "no result"
