#!/usr/bin/env python3
"""Package only the four tested T70 PRM/CONN drivers; no flash or driver I/O."""
from __future__ import annotations
import argparse, hashlib, json, re, runpy, shutil, struct, tempfile, zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PACKAGES = {
    'MtkSpm': ('0.1.2.6', 'HANA679A'),
    'MtkBattery': ('0.1.6.9', 'HANA67AE'),
    'MtkConn': ('0.1.16.7', 'HANA6796'),
    'MtkMdm': ('0.1.5.6', 'HANA67B8'),
}
CERT_MAP = {
    'T70ROOT.cer': 'T70Pro-Setup-Test-CA.cer',
    'T70TEST.cer': 'T70Pro-Setup-Test-Publisher.cer',
}

def sha(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()

def regular(path):
    if not path.is_file() or path.is_symlink():
        raise ValueError('expected a regular file: ' + str(path))
    return path

def stage_package(parser, src, dst, name, expected):
    inf = regular(src / (name + '.inf'))
    version, hardware = expected
    if parser['driver_version'](inf) != tuple(map(int, version.split('.'))):
        raise ValueError(f'{name}: not the verified candidate version')
    if parser['hardware_ids'](inf) != {'ACPI\\' + hardware}:
        raise ValueError(f'{name}: wrong ACPI hardware ID')
    fields = parser['inf_sections'](inf)
    sources = {line.partition('=')[0].strip().casefold()
               for line in fields.get('sourcedisksfiles', [])}
    if name.casefold()+'.sys' not in sources:
        raise ValueError(f'{name}: missing expected driver binary')
    names = {p.name.casefold(): p for p in src.iterdir()}
    want = sources | {name.casefold()+'.inf',name.casefold()+'.cat'}
    if set(names) != want:
        raise ValueError(f'{name}: signed directory does not match INF')
    dst.mkdir(parents=True)
    for k in want:
        shutil.copyfile(regular(names[k]),dst/names[k].name)

def installer_for_radio():
    base = regular(HERE/'WoaUpdate/Stage-Set.ps1').read_bytes()
    check = b"if (-not $infs.Count -or -not $names.ContainsKey('MtkUsb.inf'))"
    # Retain all original file/hash/catalog/certificate safety checks. Only
    # replace the full-kit USB membership guard for this explicit delta.
    needle = next(line for line in base.splitlines() if check in line)
    versions = '; '.join("'{}'='{}'".format(n+'.inf',v) for n,(v,_) in PACKAGES.items())
    body = [
        "    $expectedRadio = @{" + versions + "}",
        "    if ($infs.Count -ne $expectedRadio.Count) { throw 'Expected exactly four T70 radio/PMIC packages.' }",
        "    foreach ($radio in $infs) {",
        "        $infName = $radio.File.Name",
        "        if (!$expectedRadio.ContainsKey($infName)) { throw \"Unexpected package $infName\" }",
        "        $line = Select-String -LiteralPath $radio.File.FullName -Pattern '^\\s*DriverVer\\s*=\\s*[^,]+,\\s*([0-9.]+)\\s*$'",
        "        if (!$line -or $line.Matches[0].Groups[1].Value -ne $expectedRadio[$infName]) { throw \"Unexpected version $infName\" }",
        "    }",
    ]
    assert len(PACKAGES)==4 and base.count(needle)==1
    return base.replace(needle, '\r\n'.join(body).encode('ascii'))

def boot_partition_contract(boot):
    # A zero-padded Android build artifact is not an installable boot_b image.
    # Reuse the platform's independent AVB parser and payload hash verifier.
    platform = HERE.parents[1] / 'Platforms/Teclast/t70proPkg'
    verifier = runpy.run_path(str(platform / 'Tools/package-boot.py'))
    data = boot.read_bytes()
    meta = verifier['metadata'](data)
    verifier['verify_hash'](data, meta)
    kernel, ramdisk, _, header_size = struct.unpack_from('<4I', data, 8)
    version, signature_size = (struct.unpack_from('<I', data, offset)[0]
                               for offset in (40, 1580))
    used = (4096 + kernel + 4095) & ~4095
    if (data[:8] != b'ANDROID!' or version != 4 or header_size != 1584
            or not kernel or ramdisk or signature_size or used != meta['original_bytes']
            or any(data[4096 + kernel:used]) or meta['flags']):
        raise ValueError('expected an intact T70 Android v4 kernel-only boot_b image')
    return {'partition_bytes': len(data), 'android_payload_bytes': used,
            'avb_footer_verified': True}


def build(sign_dir, conn_dir, boot, expected_boot, output):
    # Refuse to pair an arbitrary boot image; caller uses the hash from the
    # new firmware's independently verified runtime/FV report.
    actual = sha(regular(boot))
    if actual != expected_boot:
        raise ValueError('paired EFI boot SHA-256 mismatch')
    boot_contract = boot_partition_contract(boot)
    parser = runpy.run_path(str(HERE/'make-kit.py'))
    features, installed = set(), {}
    _, _, ids = parser['paired_firmware'](boot, features=features, installed_hashes=installed)
    needed = {'HANA67AE','HANA679A','HANA6796','HANA67B8','HANA6795','HANA67B0'}
    if not needed <= set(ids) or not {'T70WCON','T70WLAN','T70BTIF','T70WRDY'} <= set(installed):
        raise ValueError('paired EFI is missing a required ACPI table or device')
    if output.exists():
        raise ValueError('output exists')
    output.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        root=Path(tmp)/'T70-Radio-PMIC-Update'
        (root/'Certs').mkdir(parents=True)
        for name,expected in PACKAGES.items():
            src=conn_dir if name=='MtkConn' else sign_dir/name
            stage_package(parser,src,root/'Drivers'/name,name,expected)
        for a,b in CERT_MAP.items():
            shutil.copyfile(regular(sign_dir/a),root/'Certs'/b)
        for name in ('Install.cmd','Remove-Old.ps1'):
            shutil.copyfile(regular(HERE/'WoaUpdate'/name),root/name)
        (root/'Remove.txt').write_bytes(b'# No automatic driver removal.\r\n')
        (root/'Stage-Set.ps1').write_bytes(installer_for_radio())
        members=[p for t in ('Drivers','Certs') for p in (root/t).rglob('*') if p.is_file()]
        members += [root/'Remove-Old.ps1',root/'Remove.txt']
        (root/'Files.sha256').write_bytes((''.join(
            f'{sha(p)}  {p.relative_to(root).as_posix()}\r\n' for p in sorted(members)
        )).encode('ascii'))
        pair={'expected_boot_sha256':actual,'acpi_tables':installed,
              'boot_partition':boot_contract,
              'required_existing_drivers':{'MtkBtif':'1.0.9.0','MtkWlan':'0.1.0.4'},
              'packages':{n:{'version':v,'hardware_id':h} for n,(v,h) in PACKAGES.items()},
              'contains_boot_image':False}
        (root/'firmware-driver-pair.json').write_text(json.dumps(pair,indent=2)+'\n')
        (root/'README.txt').write_text(
            "T70 Pro Windows ARM64 radio and PMIC delta\n"
            "Stage these four drivers on existing Windows by running Install.cmd as administrator.\n"
            "Only after staging and confirming Windows restarts on the existing firmware consider the separately supplied matched EFI boot image.\n"
            "This installer neither flashes a slot nor automatically reboots; it does not remove old drivers.\n"
            "Keep the existing boot image and SD partitions for rollback. Do not overwrite the Windows ESP.\n"
            "This candidate does not claim actual Wi-Fi, Bluetooth PAN, or LTE on physical hardware.\n")
        archive=Path(tmp)/'output.zip'
        with zipfile.ZipFile(archive,'w',compression=zipfile.ZIP_DEFLATED) as z:
            for f in sorted(root.rglob('*')):
                if f.is_file(): z.write(f,f.relative_to(root.parent))
        with zipfile.ZipFile(archive) as z:
            if z.testzip() is not None: raise ValueError('zip CRC failed')
        archive.rename(output)
    return dict(zip_sha256=sha(output), **pair)

def main():
    p=argparse.ArgumentParser(description=__doc__)
    for name in ('signed','conn','boot','out'): p.add_argument('--'+name,required=True,type=Path)
    p.add_argument('--boot-sha256',required=True)
    a=p.parse_args()
    print(json.dumps(build(a.signed,a.conn,a.boot,a.boot_sha256,a.out),indent=2))
if __name__=='__main__': main()
