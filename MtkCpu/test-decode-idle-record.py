#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host test of decode-idle-record.py against pages written by the real C.

The page is produced by MtkIdleBootAdvance (firmware), SystDiagInit (HAL
extension) and the DeepIdleCore session calls (PEP), so the decoder is
checked against the layout the compilers produce, not a copy of it.
"""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
GENERATOR = r'''
#include <stdio.h>
#include <string.h>
#include "DeepIdleCore.h"
#include "MtkSystTimer/SystTimerCore.h"
static unsigned char Page[MTK_IDLE_PAGE_SIZE] __attribute__((aligned(4096)));
int main(int argc, char **argv) {
  volatile MTK_IDLE_SESSION *S = (volatile MTK_IDLE_SESSION *)(Page + MTK_IDLE_SESSION_OFFSET);
  SYST_DIAG *Diag = (SYST_DIAG *)(Page + MTK_IDLE_TIMER_OFFSET);
  FILE *F;
  memset(Page, 0xA5, sizeof(Page));
  MtkIdleBootAdvance(Page);            /* first boot: garbage, page cleared */
  MtkIdleBootAdvance(Page);            /* warm reset: page retained */
  SystDiagInit(Diag, SYST_KIND_MTK_SYST);
  Diag->RegisterStatus = 0; Diag->InitializeCount = 1; Diag->ArmCount = 40; Diag->AckCount = 39;
  Diag->BootSequence = 2;
  MtkIdleSessionStart(S, 2, 2, MTK_IDLE_GUARD_PREVIOUS, 13000000);
  S->Armed = 1;
  MtkIdleEnter(&S->Cpu[0], 0, 100); MtkIdleExit(&S->Cpu[0], 0, 1400, 0, 13);
  MtkIdleEnter(&S->Cpu[6], 1, 1000); MtkIdleExit(&S->Cpu[6], 1, 27000, 0, 18200);
  MtkIdleEnter(&S->Cpu[6], 1, 30000); MtkIdleExit(&S->Cpu[6], 1, 31000, 0, 18200);
  MtkIdleEnter(&S->Cpu[2], 2, 5000); MtkIdleExit(&S->Cpu[2], 2, 5100, (int32_t)0xC0000001, 27300);
  MtkIdleEnter(&S->Cpu[3], 2, 5000); MtkIdleExit(&S->Cpu[3], 2, 5100, (int32_t)0xC0000022, 27300);
  MtkIdleEnter(&S->Cpu[7], 2, 90000);  /* never came back */
  F = fopen(argv[1], "wb");
  if (F == NULL || argc != 2 || fwrite(Page, 1, sizeof(Page), F) != sizeof(Page)) return 1;
  return fclose(F);
}
'''


def reg_export(values):
    """The format `reg export` writes: UTF-16 with BOM, hex lines wrapped with \\."""
    lines = ["Windows Registry Editor Version 5.00", "",
             r"[HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Services\MtkCpu\Parameters]"]
    for name, value in values.items():
        if isinstance(value, int):
            lines.append('"%s"=dword:%08x' % (name, value))
            continue
        line = '"%s"=hex:' % name
        parts = ["%02x" % b for b in value]
        out = []
        for i, part in enumerate(parts):
            piece = part + ("," if i + 1 < len(parts) else "")
            if len(line) + len(piece) > 78:
                out.append(line + "\\")
                line = "  "
            line += piece
        out.append(line)
        lines.extend(out)
    return ("\r\n".join(lines) + "\r\n\r\n").encode("utf-16")


def check(condition, message):
    if not condition:
        raise SystemExit("decode-idle-record test failed: " + message)


def main():
    checks = 0
    with tempfile.TemporaryDirectory(prefix="idle-record-") as temp:
        temp = Path(temp)
        (temp / "gen.c").write_text(GENERATOR)
        exe = temp / "gen"
        subprocess.run(["gcc", "-std=c11", "-O1", "-Wall", "-Wextra", "-Werror", "-DMTK_IDLE_HOST_TEST=1",
                        "-DSYST_HOST_TEST=1", "-I" + str(HERE), "-I" + str(ROOT / "Windows"), "-I" + str(ROOT / "Silicon/MediaTek/MediaTekPkg/Include"),
                        str(temp / "gen.c"), str(HERE / "DeepIdleCore.c"), str(ROOT / "Windows/MtkSystTimer/SystTimerCore.c"),
                        "-o", str(exe)], check=True)
        page_path = temp / "page.bin"
        subprocess.run([str(exe), str(page_path)], check=True)
        page = page_path.read_bytes()
        decoder = [sys.executable, str(HERE / "decode-idle-record.py")]

        raw = json.loads(subprocess.check_output(decoder + [str(page_path), "--json"], text=True))["page"]
        boot, timer, session = raw["boot"], raw["timer"], raw["session"]
        check(boot == {"valid": True, "sequence": 2, "previous_sequence": 1, "retained": 1}, str(boot)); checks += 1
        check(timer["kind"] == "mediatek-syst" and timer["register_status"] == "0x00000000" and
              timer["arm_count"] == 40 and timer["boot_sequence"] == 2, str(timer)); checks += 1
        check(session["sequence"] == 2 and session["level_name"] == "clusteroff" and session["armed"] == 1 and
              session["flags"] == ["previous"] and session["counter_hz"] == 13000000, str(session)); checks += 1
        cpus = session["cpus"]
        check(cpus[0]["states"]["wfi"]["resumed"] == 1 and cpus[0]["states"]["wfi"]["ticks"] == 1300, "wfi"); checks += 1
        off = cpus[6]["states"]["cpuoff"]
        check(off["entries"] == 2 and off["resumed"] == 2 and off["short"] == 1 and off["ticks"] == 27000 and
              off["residency_ms"] == 2.077, str(off)); checks += 1
        check(cpus[2]["states"]["clusteroff"]["returned"] == 1 and cpus[3]["states"]["clusteroff"]["failed"] == 1,
              "returned/failed"); checks += 1
        check(session["inside_at_end"] == [{"cpu": 7, "state": "clusteroff", "enter_counter": 90000}],
              str(session["inside_at_end"])); checks += 1

        guard = {"DeepIdlePolicy": 3, "DeepIdleCap": 3, "DeepIdleConfirmed": 1, "DeepIdleRunning": 2,
                 "DeepIdleStrikes": 0, "DeepIdleFallbacks": 0, "DeepIdleLastFailure": 0, "DeepIdleBoots": 5}
        values = dict(guard, DeepIdleBootFlags=0x10, DeepIdleBootLevel=2, DeepIdleRecordStatus=0xC0000225,
                      DeepIdleSession=page, DeepIdlePrevious=page)
        (temp / "idle.reg").write_bytes(reg_export(values))
        exported = json.loads(subprocess.check_output(decoder + [str(temp / "idle.reg"), "--json"], text=True))
        check(exported["guard"] == guard, str(exported["guard"])); checks += 1
        check(exported["DeepIdleBootFlags"] == ["previous"] and exported["DeepIdleBootLevel"] == 2 and
              exported["DeepIdleRecordStatus"] == "0xC0000225", str(exported)); checks += 1
        check(exported["DeepIdleSession"] == raw and exported["DeepIdlePrevious"] == raw, "reg page"); checks += 1
        text = subprocess.check_output(decoder + [str(temp / "idle.reg")], text=True)
        check("stopped inside: cpu7 clusteroff" in text and "cpu6: cpuoff 2 (resumed 2, returned 0, failed 0, short 1) 2.1 ms" in text, text); checks += 1

        # A page that never held a session (no PEP in that boot) and a torn one.
        blank = bytearray(page)
        blank[0x200:0x208] = bytes(8)
        (temp / "blank.bin").write_bytes(bytes(blank))
        check(json.loads(subprocess.check_output(decoder + [str(temp / "blank.bin"), "--json"], text=True))
              ["page"]["session"] is None, "blank session"); checks += 1
        torn = bytearray(page)
        torn[0x110:0x118] = bytes(8)   # Inverse cleared: firmware stopped mid-update
        (temp / "torn.bin").write_bytes(bytes(torn))
        check(not json.loads(subprocess.check_output(decoder + [str(temp / "torn.bin"), "--json"], text=True))
              ["page"]["boot"]["valid"], "torn header"); checks += 1
    print("decode-idle-record tests passed: %d checks" % checks)


if __name__ == "__main__":
    main()
