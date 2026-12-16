from pathlib import Path
import hashlib
import os
import re
import secrets
import shutil
import struct
import subprocess
import sys

# Sign-only variant of usb-fix-20261124/prepare-service.py: same isolated
# WinPE service VM and test signing, without changing any boot.wim.
WORK = Path(__file__).resolve().parent
ROOT = WORK.parent
# Everything signing needs lives in inputs/ (restored 11-29 from the
# snapshot after the old work folders were cleaned up).
BASE = WORK / "inputs"
USB = Path("/mnt/mac/Volumes/WOAWINPE")
REPO = Path("/home/builder/teclast-t70pro/Mu-Silicium")
TOOLS = WORK / "inputs/pe-tools/root/usr"
WDK = WORK / "inputs/Tools"
PE_TOOLS = dict(os.environ, LD_LIBRARY_PATH=str(TOOLS / "lib/aarch64-linux-gnu"))
WIM = TOOLS / "bin/wimlib-imagex"
# One folder per driver package in share/: its .inf, its binaries (.sys, .dll)
# and any other files the INF copies.
NAMES = tuple(sorted(d.name for d in (WORK / "share").iterdir() if d.is_dir()))
BINARY = (".sys", ".dll")
MTP_INF = "mtkusbmtpfunction.inf"
MTP_EXE = "t70usbmtp.exe"
USB_HOST_PACKAGES = {"MtkUsb", "MtkUsbUrsHost"}
os.umask(0o077)

def run(*command, env=None):
    return subprocess.run(command, env=env, check=True, capture_output=True).stdout

def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()

def batch(path, text):
    path.write_bytes(text.strip().replace("\n", "\r\n").encode("ascii") + b"\r\n")

def partitioned_disk(path, size, partition_type):
    sectors = size // 512
    mbr = bytearray(512)
    mbr[440:444] = secrets.token_bytes(4)
    mbr[446:462] = struct.pack("<B3sB3sII", 0, b"\x20\x21\x00", partition_type,
                               b"\xfe\xff\xff", 2048, sectors)
    mbr[510:512] = b"\x55\xaa"
    with path.open("xb") as stream:
        stream.write(mbr)
        stream.truncate(size + 1048576)
    return sectors

def fat_disk(path, size, label):
    sectors = partitioned_disk(path, size, 0x0c)
    fat = str(path) + "@@1048576"
    run("mformat", "-i", fat, "-F", "-v", label, "-H", "2048", "-T", str(sectors), "::")
    return fat

def wim_update(path, index, command):
    run(WIM, "update", path, str(index), "--command="+command, env=PE_TOOLS)

def original_infs(index, stage):
    out = WORK / f"oem-{index}"
    out.mkdir()
    listing = run(WIM, "dir", WORK/"original.wim", str(index), "--path=/Windows/INF", env=PE_TOOLS)
    infs = sorted({m.group(0) for m in re.finditer(rb"(?i)\boem[0-9]+\.inf\b", listing)})
    old = []
    for item in infs:
        inf = item.decode("ascii")
        run(WIM,"extract",WORK/"original.wim",str(index),"/Windows/INF/"+inf,
            "--dest-dir="+str(out),"--no-acls",env=PE_TOOLS)
        data=(out/inf).read_bytes()
        text=data.decode("utf-16" if data[:2] in (b"\xff\xfe",b"\xfe\xff") else "utf-8-sig", errors="replace")
        if any(re.search(r"(?im)^\s*CatalogFile\s*=\s*"+name+r"\.cat\s*$",text) for name in NAMES):
            old.append(inf.lower())
    batch(stage/f"replace-{index}.txt","\n".join(old))
    print(f"Index {index} packages to replace: {', '.join(old) or 'none'}",flush=True)

def package_binaries(files):
    names = {f.casefold() for f in files}
    return [f for f in files if f.casefold().endswith(BINARY)
            or (MTP_INF in names and f.casefold() == MTP_EXE)]


def package_files(name):
    folder = WORK / "share" / name
    files = sorted(f.name for f in folder.iterdir() if f.is_file())
    infs = [f for f in files if f.casefold().endswith(".inf")]
    if len(infs) != 1 or not package_binaries(files):
        raise SystemExit(f"{name}: expected one .inf and its driver binaries")
    if infs[0].casefold() == MTP_INF:
        if MTP_EXE not in {f.casefold() for f in files}:
            raise SystemExit(f"{name}: missing the MTP responder")
        raw = (folder / infs[0]).read_bytes()
        text = raw.decode("utf-16" if raw.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig")
        if not re.search(r"(?im)^\s*%[^%\n]+%\s*=\s*Install\s*,\s*USBFN\\MTKUSBMTP\s*$", text):
            raise SystemExit(f"{name}: expected the USBFN MTP binding")
    return files


def paired_usb_host():
    if not USB_HOST_PACKAGES <= set(NAMES):
        return False
    images = [WORK / "share" / name / "MtkUsb.sys" for name in sorted(USB_HOST_PACKAGES)]
    if not all(image.is_file() for image in images) or digest(images[0]) != digest(images[1]):
        raise SystemExit("Setup and URS host packages require the same unsigned MtkUsb.sys")
    return True


def package_sign_commands(name, inf, cat, binaries, paired_usb):
    tool = r'"%stage%\Tools\signtool.exe"'
    sign = tool + r' sign /fd SHA256 /f "%disk%\WOATEST.pfx" /p "!pass!"'
    required_log = ' >> "%log%" 2>&1 || exit /b 1'
    lines = []
    for binary in binaries:
        sign_binary = f'{sign} "{binary}"' + required_log
        if paired_usb and name in USB_HOST_PACKAGES and binary.casefold() == "mtkusb.sys":
            # WinPE signs serially. Reuse the first signed image before
            # generating either package's catalog for the shared payload.
            shared = r'"%stage%\SharedMtkUsb.sys"'
            lines += [f'if exist {shared} (',
                      f'    copy /y {shared} "{binary}"' + required_log,
                      ') else (', '    ' + sign_binary,
                      f'    copy /y "{binary}" {shared}' + required_log, ')']
        else:
            lines.append(sign_binary)
    lines += [r'"%stage%\Tools\Inf2Cat.exe" /driver:"%CD%" /os:10_GE_ARM64 /uselocaltime'
              f' > "%out%\\{name}-inf2cat.log" 2>&1',
              f'if not exist "{cat}" "%stage%\\Tools\\makecat.exe" package.cdf > "%out%\\{name}-makecat.log" 2>&1',
              f'if not exist "{cat}" exit /b 1',
              f'{sign} "{cat}"' + required_log]
    for filename in [inf, *binaries]:
        lines.append(f'{tool} verify /pa /c "{cat}" "{filename}"' + required_log)
    for binary in binaries:
        lines.append(f'{tool} verify /pa "{binary}"' + required_log)
    return "\n".join(lines) + "\nexit /b 0"

def catalog_name(inf):
    data=inf.read_bytes()
    text=data.decode("utf-16" if data[:2] in (b"\xff\xfe",b"\xfe\xff") else "latin-1")
    m=re.search(r"(?im)^\s*CatalogFile(?:\.NT[A-Za-z0-9]*)?\s*=\s*([^\s;]+)",text)
    if not m:
        raise SystemExit(f"{inf.name}: no CatalogFile")
    return m.group(1)

def make_signing(stage, private):
    password=private/"WOATEST.pass"
    password.write_text(secrets.token_hex(24)+"\n")
    ca_key=private/"root.key"
    ca=private/"root.pem"
    leaf_key=private/"signer.key"
    leaf=private/"signer.pem"
    csr=private/"signer.csr"
    ext=private/"signer.ext"
    ext.write_text("basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature\n"
                   "extendedKeyUsage=codeSigning\nsubjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid,issuer\n")
    run("openssl","req","-new","-newkey","rsa:3072","-nodes","-x509","-sha256","-days","30",
        "-subj","/CN=WOA WinPE Trial Test CA","-addext","basicConstraints=critical,CA:TRUE,pathlen:0",
        "-addext","keyUsage=critical,keyCertSign,cRLSign","-keyout",ca_key,"-out",ca)
    run("openssl","req","-new","-newkey","rsa:3072","-nodes","-sha256",
        "-subj","/CN=WOA WinPE Trial Publisher","-keyout",leaf_key,"-out",csr)
    run("openssl","x509","-req","-in",csr,"-CA",ca,"-CAkey",ca_key,"-CAcreateserial",
        "-days","30","-sha256","-extfile",ext,"-out",leaf)
    run("openssl","verify","-CAfile",ca,leaf)
    pfx=private/"WOATEST.pfx"
    run("openssl","pkcs12","-export","-inkey",leaf_key,"-in",leaf,"-certfile",ca,"-out",pfx,
        "-passout","file:"+str(password),"-keysig","-CSP","Microsoft Enhanced RSA and AES Cryptographic Provider")
    for source,name in ((ca,"WOAROOT"),(leaf,"WOATEST")):
        der=stage/(name+".cer")
        run("openssl","x509","-in",source,"-outform","DER","-out",der)
        batch(stage/(name+".sha1"),hashlib.sha1(der.read_bytes()).hexdigest().upper())
    return password, pfx

def make_control_disk(path, wim, bcd, disk_label):
    root=BASE/"boot-tree"
    if not (root/"boot/boot.sdi").is_file():
        root.mkdir(exist_ok=True)
        shutil.copytree(USB/"EFI",root/"EFI",ignore=shutil.ignore_patterns(".*"),
                        dirs_exist_ok=True,copy_function=shutil.copyfile)
        (root/"boot").mkdir(exist_ok=True)
        shutil.copyfile(USB/"boot/boot.sdi",root/"boot/boot.sdi")
        shutil.copyfile(USB/"bootmgr.efi",root/"bootmgr.efi")
    fat=fat_disk(path,1024**3,disk_label)
    run("mcopy","-i",fat,"-s",root/"EFI",root/"boot",root/"bootmgr.efi","::/")
    run("mmd","-i",fat,"::/sources")
    run("mcopy","-i",fat,wim,"::/sources/boot.wim")
    run("mcopy","-o","-i",fat,bcd,"::/EFI/Microsoft/Boot/BCD")
    return fat

def prepare():
    stage=WORK/"stage"
    stage.mkdir()
    private=WORK/"private-signing"
    private.mkdir()
    shutil.copytree(WDK,stage/"Tools")
    batch(stage/"WOASERV.TAG","isolated WinPE service")
    paired_usb = paired_usb_host()
    for name in NAMES:
        package=stage/"Drivers"/name
        package.mkdir(parents=True)
        files=package_files(name)
        for f in files:
            shutil.copyfile(WORK/"share"/name/f,package/f)
        inf,=[f for f in files if f.lower().endswith(".inf")]
        cat=catalog_name(WORK/"share"/name/inf)
        binaries=package_binaries(files)
        batch(package/"package.cdf",
              "[CatalogHeader]\n"
              f"Name={cat}\n"
              "PublicVersion=0x0000001\nEncodingType=0x00010001\nCatalogVersion=2\n"
              "HashAlgorithms=SHA256\nCATATTR1=0x10010001:OSAttr:2:10.0\n"
              "[CatalogFiles]\n"+"".join(f"<hash>File{i}={f}\n" for i,f in enumerate(files,1)))
        batch(package/"sign.cmd", package_sign_commands(name, inf, cat, binaries, paired_usb))
    password,pfx=make_signing(stage,private)

    batch(stage/"service.cmd",SERVICE)
    transfer=fat_disk(WORK/"transfer.img",2*1024**3,"WOASERV")
    run("mcopy","-i",transfer,"-s",*sorted(stage.iterdir()),"::/")

    scratch=WORK/"scratch.img"
    size=8*1024**3
    partitioned_disk(scratch,size,0x07)
    partition=WORK/"scratch.partition"
    with partition.open("xb") as stream:
        stream.truncate(size)
    batch(WORK/"WOAWORK.TAG","isolated NTFS scratch")
    run(TOOLS/"sbin/mkntfs","-q","-F","-L","WOAWORK","-p","2048",partition,env=PE_TOOLS)
    for source in (WORK/"WOAWORK.TAG",password,pfx):
        run(TOOLS/"sbin/ntfscp","-q","-f",partition,source,"/"+source.name,env=PE_TOOLS)
    run("dd","if="+str(partition),"of="+str(scratch),"bs=1M","seek=1","conv=sparse,notrunc","status=none")
    partition.unlink()

    service_boot=WORK/"serviceboot.wim"
    shutil.copyfile(BASE/"original.wim",service_boot)
    batch(WORK/"winpeshl.ini","[LaunchApps]\nX:\\Windows\\System32\\cmd.exe, /c X:\\Windows\\System32\\WoaServiceStart.cmd")
    batch(WORK/"WoaServiceStart.cmd",START)
    for filename in ("winpeshl.ini","WoaServiceStart.cmd"):
        wim_update(service_boot,2,'add "'+str(WORK/filename)+'" "/Windows/System32/'+filename+'"')
    make_control_disk(WORK/"serviceboot.img",service_boot,BASE/"original.bcd","WOABOOT")
    print("Prepared isolated WinPE servicing images.",flush=True)

START=r"""
@echo off
wpeinit
for /l %%R in (1,1,30) do (
    for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if exist "%%D:\WOASERV.TAG" (
        call "%%D:\service.cmd"
        if errorlevel 1 exit /b 1
        wpeutil shutdown
        exit /b 0
    )
    ping -n 2 127.0.0.1 > nul
)
echo No MT6789 servicing media found.
"""

SERVICE=r"""
@echo off
setlocal EnableExtensions EnableDelayedExpansion
cd /d "%~dp0"
if not exist WOASERV.TAG exit /b 1
set "stage=%~d0"
set "disk="
for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do if exist "%%D:\WOAWORK.TAG" set "disk=%%D:"
if not defined disk (
    echo SCRATCH_MISSING > "%stage%\completion.txt"
    exit /b 2
)
set "ntfs=%disk%\WOA"
set "out=%stage%\Result"
mkdir "%out%" 2>nul
mkdir "%ntfs%" 2>nul
mkdir "%ntfs%\mount" 2>nul
mkdir "%ntfs%\scratch" 2>nul
set "log=%out%\service.log"
set "status=%out%\packages.txt"
set /p "rootthumb="<WOAROOT.sha1
set /p "thumb="<WOATEST.sha1
set /p "pass="<"%disk%\WOATEST.pass"
echo Begin MT6789 WinPE servicing > "%log%"
"%stage%\Tools\import-test-cert.exe" >> "%log%" 2>&1 || goto fail
for /d %%P in ("%stage%\Drivers\*") do (
    call :Sign "%%~fP"
    if errorlevel 1 goto fail
)
echo COMPLETE > "%out%\completion.txt"
exit /b 0

:Sign
pushd "%~1"
call sign.cmd || goto signfail
echo %~nx1 SIGNED >> "%status%"
popd
exit /b 0

:signfail
echo %~nx1 SIGN_FAILED >> "%status%"
popd
exit /b 1

:fail
echo FAILED > "%out%\completion.txt"
exit /b 1
"""

if __name__ == "__main__":
    try:
        prepare()
    except subprocess.CalledProcessError as error:
        print(f"{Path(error.cmd[0]).name}: exit {error.returncode}",file=sys.stderr)
        if Path(error.cmd[0]).name != "openssl":
            print(error.stderr.decode(errors="replace")[-2000:],file=sys.stderr)
        raise SystemExit(error.returncode)

