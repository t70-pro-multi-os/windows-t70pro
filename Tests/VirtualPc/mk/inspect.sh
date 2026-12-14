#!/bin/bash
# Test only: look at the installed target disk and the stick logs, read-only.
set -uo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
R=/home/builder/teclast-t70pro/Mu-Silicium/Windows/Setup
cd "${1:-$HOME/woaq/kit-test}"
echo "== stick logs"
mcopy -o -i test-stick.img@@1048576 ::/WOA-setup.log ./WOA-setup.log && tr -d '\r' < WOA-setup.log
mcopy -o -i test-stick.img@@1048576 ::/WOA-dism.log ./WOA-dism.log && grep -aE "Error|error|Installing|installed|Found .* driver|Operation completed|0x8" WOA-dism.log | tr -d '\r' | tail -25
L=$(sudo losetup -rfP --show target.img); sudo udevadm settle; sleep 1
trap 'sudo umount /tmp/woa-tgt 2>/dev/null; sudo losetup -d $L' EXIT
sudo sfdisk -l $L | tail -4
echo "== ESP BCD"
sudo cat ${L}p1 > /tmp/woa-esp.img
mcopy -o -i /tmp/woa-esp.img ::/EFI/Microsoft/Boot/BCD /tmp/woa-bcd
python3 -I - /tmp/woa-bcd "$R/reghive.py" <<'PY'
import sys,importlib.util
spec=importlib.util.spec_from_file_location('rh',sys.argv[2]);rh=importlib.util.module_from_spec(spec);spec.loader.exec_module(rh)
h=rh.Hive(open(sys.argv[1],'rb').read());g=rh.bcd_default(h)
v=h.value(f'Objects\\{g}\\Elements\\16000049','Element')
print('default',g,'testsigning',None if v is None else v['data'].hex())
d=h.value(f'Objects\\{g}\\Elements\\12000004','Element');print('description',d and d['data'].decode('utf-16-le'))
l=h.value(f'Objects\\{g}\\Elements\\12000005','Element');print('locale',l and l['data'].decode('utf-16-le'))
PY
echo "== Windows partition"
sudo mkdir -p /tmp/woa-tgt && sudo ntfs-3g -o ro ${L}p3 /tmp/woa-tgt
ls -d /tmp/woa-tgt/Windows/System32/DriverStore/FileRepository/mtk* 2>&1
sudo cp /tmp/woa-tgt/Windows/System32/config/SOFTWARE /tmp/woa-SOFTWARE
python3 -I - /tmp/woa-SOFTWARE "$R/reghive.py" <<'PY'
import sys,importlib.util
spec=importlib.util.spec_from_file_location('rh',sys.argv[2]);rh=importlib.util.module_from_spec(spec);spec.loader.exec_module(rh)
d=open(sys.argv[1],'rb').read()
try:
    h=rh.Hive(d)
except rh.HiveError as e:
    print('SOFTWARE hive:',e);sys.exit()
for st,t in (('ROOT','F85D666C8C3E5848A860AF34648AC52BCE7AAA08'),('TrustedPublisher','4168B31A6FD7A0DF1FC4F56E628C42E39BED1623')):
    v=h.value(f'Microsoft\\SystemCertificates\\{st}\\Certificates\\{t}','Blob');print(st,t[:8],'present' if v else 'MISSING',v and len(v['data']))
PY
grep -aiE "error|fail" /tmp/woa-tgt/Windows/Panther/setupact.log 2>/dev/null | tr -d '\r' | grep -viE "no error|error_success|0x0 " | tail -8
ls /tmp/woa-tgt/Windows/Panther/ 2>&1 | head
