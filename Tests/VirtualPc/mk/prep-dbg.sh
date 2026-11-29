#!/bin/bash
# Test only: same stick, launcher traced and Setup not started; disks as snapshots.
set -euo pipefail
S=/mnt/mac/private/tmp/claude-501/-Users-you--tmp/b787dcb2-42ea-4d7b-93c1-f4cf5d10879c/scratchpad/mk
cd ~/t70q/kit-test && mkdir "$RUN" && cd "$RUN"
cp --sparse=always ../test-stick.img dbg-stick.img
mdel -i dbg-stick.img@@1048576 ::/autounattend.xml ::/T70-setup.log 2>/dev/null || true
mcopy -o -i dbg-stick.img@@1048576 ::/sources/boot.wim boot.wim
python3 -c "open('StartT70Setup.cmd','w',newline='').write(open('/home/builder/teclast-t70pro/Mu-Silicium/Windows/Setup/StartT70Setup.cmd').read().replace(chr(10),chr(13)+chr(10)))"
python3 - <<'PY'
s=open('StartT70Setup.cmd',newline='').read()
s=s.replace('@echo off','@echo on',1)
s=s.replace('start "" /wait "%installMedia%\\sources\\setup.exe" /noreboot','rem debug: Setup not started')
s=s.replace('pause\r\n','rem pause\r\n')
s=s.replace('wpeutil.exe reboot','rem wpeutil reboot')
s=s.replace('copy /y "%ESP%\\EFI\\Microsoft\\Boot\\BCD" "%T70%\\bcd-before"','rem debug: no snapshot, so the post-install steps run')
assert 'debug: no snapshot' in s and 'debug: Setup not started' in s
open('StartT70Setup.cmd','w',newline='').write(s)
open('dbg.cmd','w',newline='').write('@echo off\r\ncmd /c X:\\T70\\StartT70Setup.cmd > X:\\T70\\trace.txt 2>&1\r\nmountvol > X:\\T70\\mountvol.txt 2>&1\r\nfor %%D in (C D E F G H I J) do if exist %%D:\\sources\\setup.exe copy /y X:\\T70\\*.txt %%D:\\ \r\nfor %%D in (C D E F G H I J) do if exist %%D:\\sources\\setup.exe copy /y X:\\T70\\*.log %%D:\\ \r\nwpeutil.exe shutdown\r\n')
open('winpeshl.ini','w',newline='').write('[LaunchApps]\r\n%SYSTEMROOT%\\System32\\cmd.exe, /c %SYSTEMDRIVE%\\T70\\dbg.cmd\r\n')
PY
wimlib-imagex update boot.wim 2 <<CMDS
add StartT70Setup.cmd /T70/StartT70Setup.cmd
add dbg.cmd /T70/dbg.cmd
add winpeshl.ini /Windows/System32/winpeshl.ini
CMDS
mcopy -o -i dbg-stick.img@@1048576 boot.wim ::/sources/boot.wim
cp ~/t70q/virt/vars.fd vars.fd
SNAP_TARGET=1 VARS=$PWD/vars.fd MINUTES=8 EVERY=60 STICK_BOOT=1 python3 -I "$S/run-virt.py" "$RUN" $PWD/dbg-stick.img ~/t70q/kit-test/target.img || true
for f in trace.txt mountvol.txt StartT70Setup.log T70-dism.log; do mcopy -o -i dbg-stick.img@@1048576 ::/$f ./$f 2>/dev/null && echo "== $f" && iconv -f cp949 -t utf-8 $f | tr -d '\r'; done
