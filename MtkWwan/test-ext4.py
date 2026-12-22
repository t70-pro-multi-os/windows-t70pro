#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check Ext4Read.c against images and journals written by e2fsprogs."""
import filecmp
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
PATH = os.environ.get("PATH", "") + ":/usr/sbin:/sbin:/opt/homebrew/opt/e2fsprogs/sbin"
MKE2FS, DEBUGFS, E2FSCK = (shutil.which(name, path=PATH) for name in ("mke2fs", "debugfs", "e2fsck"))
# The ext4 entry of Android's mke2fs.conf, then the upstream defaults.
FEATURES = {
    "android": "none,has_journal,extent,huge_file,dir_nlink,extra_isize,uninit_bg,sparse_super,large_file,"
               "filetype,dir_index,ext_attr",
    "upstream": "none,has_journal,extent,huge_file,dir_nlink,extra_isize,metadata_csum,64bit,flex_bg,"
                "sparse_super,large_file,filetype,dir_index,ext_attr,resize_inode",
}


def quiet(*command):
    return subprocess.run([str(arg) for arg in command], check=True, capture_output=True, text=True).stdout


def debug(image, *commands):
    script = image.with_suffix(".cmd")
    script.write_text("\n".join(commands) + "\n")
    return quiet(DEBUGFS, "-w", "-f", script, image)


def same(left, right):
    compared = filecmp.dircmp(left, right, ignore=[], hide=[])
    names = compared.left_only + compared.right_only + compared.funny_files
    match = all(filecmp.cmp(left / name, right / name, shallow=False) for name in compared.common_files)
    return not names and match and all(same(left / name, right / name) for name in compared.common_dirs)


def main():
    if not (MKE2FS and DEBUGFS and E2FSCK):
        print("Ext4ReadTest skipped: e2fsprogs is not installed")
        return
    compiler = os.environ.get("CC") or shutil.which("gcc") or shutil.which("clang")
    with tempfile.TemporaryDirectory(prefix="woa-ext4-") as directory:
        work = Path(directory)
        binary = work / "Ext4ReadTest"
        quiet(compiler, "-std=c11", "-D_DEFAULT_SOURCE", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
              "-fsanitize=address,undefined", "-fno-sanitize-recover=all", HERE / "Ext4Read.c",
              HERE / "Tests/Ext4ReadTest.c", "-o", binary)

        def copy(image, folder, expect=0):
            target = Path(tempfile.mkdtemp(dir=work))
            result = subprocess.run([binary, image, folder, target], capture_output=True, text=True)
            assert result.returncode == expect, (image.name, folder, result.returncode, result.stderr[-2000:])
            return target, [int(value) for value in result.stdout.split()]

        source = work / "source"
        md = source / "md"
        (md / "NVRAM/CALIBRAT/deep/er").mkdir(parents=True)
        (md / "empty").mkdir()
        (md / "none").write_bytes(b"")
        (md / "short").write_bytes(b"old contents".ljust(4096, b"."))
        (md / "NVRAM/long").write_bytes(bytes(range(256)) * 1300 + b"tail")
        with open(md / "NVRAM/holes", "wb") as sparse:
            sparse.write(b"begin")
            sparse.seek(200000)
            sparse.write(b"end")
        for index in range(700):
            (md / f"NVRAM/CALIBRAT/deep/er/a_rather_long_file_name_{index:04}").write_bytes(b"%d" % index * index)
        expected = work / "expected"
        shutil.copytree(source, expected)
        (md / "a:b").write_bytes(b"not a Windows name")
        checks = 0
        for name, features in FEATURES.items():
            for block in (1024, 4096):
                image = work / f"{name}-{block}.img"
                quiet(MKE2FS, "-q", "-t", "ext4", "-O", features, "-b", block, "-I", 256, "-d", source, image, "32M")
                target, (files, journal) = copy(image, "md")
                assert same(target, expected / "md") and files == 704 and not journal
                target, _ = copy(image, "-")
                shutil.rmtree(target / "lost+found")
                assert same(target, expected)
                copy(image, "protect", 6)

                # A crash with committed blocks in the journal: new contents, contents that
                # look like a journal block, a revoked block, and no commit record.
                short = int(debug(image, "blocks /md/short").split()[-4096 // block])
                plain, magic, lost, last = (work / part for part in ("plain", "magic", "lost", "last"))
                plain.write_bytes(b"replayed".ljust(block, b"!"))
                magic.write_bytes(bytes.fromhex("C03B3998") + b"escaped".ljust(block - 4, b"?"))
                lost.write_bytes(b"lost".ljust(block, b"#"))
                last.write_bytes(b"last".ljust(block, b"+"))
                last_block = short + 4096 // block - 1
                checksums = "-c" if name == "upstream" else ""
                debug(image, f"jo {checksums}", f"jw -b {short} {lost}", f"jw -b {short} {plain}",
                      f"jw -b {last_block} {last}", "jc")
                target, (_, journal) = copy(image, "md")
                contents = (target / "short").read_bytes()
                assert journal and contents.startswith(b"last" if block == 4096 else b"replayed")
                assert contents.endswith(b"++++")
                recovered = work / "recovered.img"
                shutil.copyfile(image, recovered)
                subprocess.run([E2FSCK, "-fy", "-E", "journal_only", recovered], capture_output=True)
                assert same(copy(recovered, "md")[0], target) and not copy(recovered, "md")[1][1]
                debug(recovered, f"jo {checksums}", f"jw -b {short} {magic}", f"jw -b {last_block} {plain}",
                      f"jw -r {last_block} /dev/null", f"jw -b {short} -c {lost}", "jc")
                target, (_, journal) = copy(recovered, "md")
                contents = (target / "short").read_bytes()
                if block == 4096:  # both names are the same, now revoked block
                    assert contents.startswith(b"last") and not journal
                else:
                    assert contents.startswith(magic.read_bytes()) and contents.endswith(b"++++") and journal == 1
                checks += 6

                broken = bytearray(image.read_bytes())
                broken[1024 + 56] ^= 1
                image.write_bytes(broken)
                copy(image, "md", 2)
        print(f"Modem NVRAM import from ext4: {checks} image and journal checks passed")


if __name__ == "__main__":
    main()
