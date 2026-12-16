# Collect the signed driver packages and the test certificates from the
# sign-only service run (prepare-sign.py, run-winpe.py service).
from pathlib import Path
import runpy, struct

WORK = Path(__file__).resolve().parent
PREP = runpy.run_path(str(WORK/"prepare-sign.py"))
FAT = str(WORK/"transfer.img")+"@@1048576"
run = PREP["run"]

def data(path):
    return run("mtype","-i",FAT,"::/"+path)

def main():
    assert data("Result/completion.txt").strip()==b"COMPLETE"
    status=data("Result/packages.txt").decode()
    out=WORK/"signed-drivers"
    out.mkdir()
    for name in PREP["NAMES"]:
        assert f"{name} SIGNED" in status, name
        pkg=out/name; pkg.mkdir()
        files=PREP["package_files"](name)
        binaries=PREP["package_binaries"](files)
        inf,=[f for f in files if f.lower().endswith(".inf")]
        cat=PREP["catalog_name"](WORK/"share"/name/inf)
        for f in files+[cat]:
            value=data(f"Drivers/{name}/{f}")
            if f in binaries:
                pe,=struct.unpack_from("<I",value,0x3c)
                assert value[pe:pe+6]==b"PE\0\0\x64\xAA", f
                cert,size=struct.unpack_from("<II",value,pe+24+112+4*8)
                assert cert>0 and size>0 and cert+size<=len(value), f
            elif f!=cat:
                assert value==(WORK/"share"/name/f).read_bytes(), f
            (pkg/f).write_bytes(value)
    (out/"T70Pro-Setup-Test-CA.cer").write_bytes(data("WOAROOT.cer"))
    (out/"T70Pro-Setup-Test-Publisher.cer").write_bytes(data("WOATEST.cer"))
    print("signed:", ", ".join(PREP["NAMES"]))

main()
