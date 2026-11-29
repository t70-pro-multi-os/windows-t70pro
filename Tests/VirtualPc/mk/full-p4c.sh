#!/bin/bash
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
cd ~/t70q/kit-test/full2
L=$(sudo losetup -fP --show data.img); sudo udevadm settle; sleep 1
sudo ntfs-3g ${L}p1 /tmp/t70-data
sudo mv /tmp/t70-data/t70test/result /tmp/t70-data/t70test/result-${N}
sudo cp "$S/wintest/t70test/pick-disk.ps1" /tmp/t70-data/t70test/pick-disk.ps1
sed "s/$/\r/" "$S/wintest/t70test/run-test.cmd" | sudo tee /tmp/t70-data/t70test/run-test.cmd >/dev/null
if [ -n "${KIT:-}" ]; then sudo mv /tmp/t70-data/t70test/kit /tmp/t70-data/t70test/kit-before-$N && sudo cp -r "$S/$KIT" /tmp/t70-data/t70test/kit; fi
sudo umount /tmp/t70-data && sudo losetup -d "$L"
RUN=full2-p4-$N bash "$S/full-p4b.sh"
