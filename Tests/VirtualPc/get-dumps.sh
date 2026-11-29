#!/bin/bash
# Test only: copy crash dumps out of the installed overlay, read-only.
set -u
cd ~/t70q/vmtest-20261126
sudo modprobe nbd max_part=8
sudo qemu-nbd -r -c /dev/nbd0 -f qcow2 overlay.qcow2 || exit 1
sleep 2; sudo partprobe /dev/nbd0 2>/dev/null; sleep 1
sudo mkdir -p /tmp/t70-os
sudo ntfs-3g -o ro /dev/nbd0p3 /tmp/t70-os && {
  ls -la /tmp/t70-os/Windows/Minidump/ 2>&1
  ls -la /tmp/t70-os/Windows/MEMORY.DMP 2>&1
  mkdir -p dumps
  sudo cp /tmp/t70-os/Windows/Minidump/*.dmp dumps/ 2>/dev/null
  sudo chown -R builder dumps
  ls -la dumps
  sudo umount /tmp/t70-os
}
sudo qemu-nbd -d /dev/nbd0 >/dev/null
