import argparse
import shutil
import subprocess
from pathlib import Path
import sys

WORK = Path(__file__).resolve().parent
FIRMWARE = Path("/usr/share/AAVMF")
parser=argparse.ArgumentParser()
parser.add_argument("mode",choices=("service","candidate","full","full-target","full-matched"))
args=parser.parse_args()
name=args.mode
var=WORK/f"{name}-vars.fd"
shutil.copyfile(FIRMWARE/"AAVMF_VARS.fd",var)
drives=[]
boot=WORK/{"service":"serviceboot.img","candidate":"candidate.img","full":"full.img","full-target":"full.img","full-matched":"full.img"}[name]
drives += ["-drive",f"if=none,format=raw,id=boot,file={boot},readonly=on"]
if name=="service":
    for disk in ("transfer","scratch"):
        drives += ["-drive",f"if=none,format=raw,id={disk},file={WORK}/{disk}.img",
                   "-device",f"nvme,drive={disk},serial=WOA{disk.upper()}"]
    drives += ["-device","nvme,drive=boot,serial=WOABOOT,bootindex=1"]
else:
    drives += ["-device","usb-storage,drive=boot,port=2,removable=on,bootindex=1"]
if name in ("full-target","full-matched"):
    disk=WORK/f"blank-{name}.img"
    with disk.open("xb") as stream:
        stream.truncate(64*1024**3)
    drives += ["-drive",f"if=none,format=raw,id=target,file={disk}",
               "-device","nvme,drive=target,serial=WOAVIRTUALTARGET"]
socket = f"/tmp/woa-{WORK.name.split('.')[-1]}-{name}.qmp"
command=["qemu-system-aarch64",
        "-M","virt,gic-version=3,acpi=on","-accel","tcg,thread=multi","-cpu","cortex-a76",
        "-m","4096","-smp","4","-nodefaults","-nic","none","-display","none","-rtc","base=localtime",
        "-device","ramfb","-device","qemu-xhci","-device","usb-kbd,port=1",
        "-drive",f"if=pflash,unit=0,format=raw,readonly=on,file={FIRMWARE}/AAVMF_CODE.no-secboot.fd",
        "-drive",f"if=pflash,unit=1,format=raw,file={var}",
        *drives,"-serial",f"file:{WORK}/{name}-serial.log","-qmp",f"unix:{socket},server=on,wait=off",
        "-no-reboot"]
print(f"WinPE {name} starting. Monitor {socket}",flush=True)
with (WORK/f"{name}-qemu.log").open("w") as log:
    output = subprocess.run(command,stdout=log,stderr=log)
sys.exit(output.returncode)

