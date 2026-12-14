#!/bin/bash
# Test only: check a stick image written by any of the makers against the ISO.
#   check-stick.sh STICK.img
set -uo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
R=/home/builder/teclast-t70pro/Mu-Silicium/Windows/Setup
ISO=/mnt/mac/Users/you/Downloads/Windows11_Client_arm64_ko-kr_26300_9457.iso
IMG=$1
sudo sfdisk -d "$IMG"
L=$(sudo losetup -rfP --show "$IMG"); sudo udevadm settle; sleep 1
trap 'sudo umount /tmp/cs-usb /tmp/cs-iso 2>/dev/null; sudo losetup -d $L' EXIT
sudo mkdir -p /tmp/cs-usb /tmp/cs-iso
sudo blkid ${L}p1
sudo mount -o ro ${L}p1 /tmp/cs-usb && sudo mount -o loop,ro "$ISO" /tmp/cs-iso
sudo python3 -I - /tmp/cs-iso /tmp/cs-usb "$R/reghive.py" <<'PY'
import sys, os, hashlib, importlib.util, subprocess
iso, usb, rh = sys.argv[1:4]
spec = importlib.util.spec_from_file_location('rh', rh); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
def lower_map(root):
    out = {}
    for d, _, fs in os.walk(root):
        for f in fs:
            p = os.path.join(d, f); out[os.path.relpath(p, root).lower()] = p
    return out
a, b = lower_map(iso), lower_map(usb)
changed = {'sources/boot.wim', 'efi/microsoft/boot/bcd', 'sources/install.wim'}
h = lambda p: hashlib.sha256(open(p, 'rb').read()).hexdigest()
missing = [k for k in a if k not in changed and k not in b]
diff = [k for k in a if k not in changed and k in b and os.path.getsize(a[k]) == os.path.getsize(b[k]) and h(a[k]) != h(b[k])]
size = [k for k in a if k not in changed and k in b and os.path.getsize(a[k]) != os.path.getsize(b[k])]
extra = sorted(set(b) - set(a) - {'sources/install.swm', 'sources/install2.swm'})
print('ISO files', len(a), 'missing', missing[:5], 'size differs', size[:5], 'content differs', diff[:5], 'extra', extra[:8])
bcd = open(b['efi/microsoft/boot/bcd'], 'rb').read(); hv = m.Hive(bcd); g = m.bcd_default(hv)
v = hv.value(f'Objects\\{g}\\Elements\\16000049', 'Element')
print('BCD default', g, 'testsigning', v and v['data'].hex())
print(subprocess.run(['wimlib-imagex', 'dir', b['sources/boot.wim'], '2', '--path=/WOA'], capture_output=True, text=True).stdout.count('\n'), 'entries under \\WOA in boot.wim image 2')
print(subprocess.run(['wimlib-imagex', 'dir', b['sources/boot.wim'], '2', '--path=/Windows/System32/winpeshl.ini'], capture_output=True, text=True).stdout.strip())
print([ (k, os.path.getsize(p)) for k, p in b.items() if k.startswith('sources/install')])
PY
FIRST=$(ls /tmp/cs-usb/sources/ | grep -i '^install.swm$')
wimlib-imagex info "/tmp/cs-usb/sources/$FIRST" | grep -E "^(Index|Name|Default Language)" | head -6
wimlib-imagex verify "/tmp/cs-usb/sources/$FIRST" --ref="/tmp/cs-usb/sources/install*.swm" 2>&1 | tr '\r' '\n' | grep -vE "iB of|^\s*$|WARNING" | tail -2
