#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the tablet SD clock, pad and card-detect paths under ACPICA."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile


def compile_asl(source, output):
    subprocess.run(["iasl", "-p", str(output), str(source)], check=True,
                   capture_output=True, text=True)
    return output.with_suffix(".aml")


def fixture(path, fields):
    # ACPICA stores OperationRegion values in memory. W1S/W1C aliases are
    # traced as writes, and do not modify the backing status fields.
    src = ['DefinitionBlock ("", "SSDT", 2, "TECLST", "SDTEST", 1) {']
    for name in fields:
        src.append(f" External ({fields[name]}, FieldUnitObj)")
    src.append(" Method (STRG, 2, Serialized) { Switch (ToInteger (Arg0)) {")
    for index, name in enumerate(fields):
        src.append(f" Case ({index}) {{ Store (Arg1, {fields[name]}) }}")
    src.extend([" } }", "}"])
    asl = path / "SDT.asl"
    asl.write_text("\n".join(src) + "\n")
    return compile_asl(asl, path / "SDT")


def evaluate(dsdt, mock, fields, registers, *steps):
    inputs = [f"evaluate STRG {index} {registers[name]:#x}"
              for index, name in enumerate(fields)]
    result = subprocess.run(["acpiexec", "-vr", "-b", ";".join([*inputs, *steps]),
                             str(dsdt), str(mock)], capture_output=True, text=True, check=True)
    return result.stdout + result.stderr


good = {
    "SCMX": 0x13000077, "SCST": 0x84080000, "IAXI": 0,
    "MPC0": 0, "MPC1": 0, "MPWR": 0,
    "MSC0": 0, "MSC1": 0, "MSPW": 0,
    "GRAD": 1, "GREV": 1, "GPIN": 188, "GIRQ": 126,
    "SDD0": 0, "SDIN": 0x80, "SDM0": 0, "SDDR": 0x10400 & ~0x1F00,
    "SDM1": 0x12345678, "SDM2": 0x44411111, "PIES": 0x100007C,
    "PDRV": 0x436DB600, "PUPD": 0x18000001, "PRZV": 0x2A00003E, "PROV": 0x30000001,
}
# MAINPLL = 2184 MHz (PCW 0x150000, postdiv 1) -> MAINPLL/12 = 182 MHz (mux 2).
mainpll_2184 = {"MPC0": 0xFF800001, "MPC1": 0x00150000, "MPWR": 1}
# MSDCPLL = 400 MHz (VCO 1600 MHz, PCW 0x0F6276, postdiv 4) -> MSDCPLL/2 = 200 MHz (mux 4).
msdcpll_400 = {"MSC0": 1, "MSC1": 0x020F6276, "MSPW": 1}
# MSDCPLL = 384 MHz (VCO 1536 MHz, PCW 0x0EC4EC, postdiv 4) -> MSDCPLL/2 = 192 MHz (mux 4).
msdcpll_384 = {"MSC0": 1, "MSC1": 0x020EC4EC, "MSPW": 1}
top_set_main = (0x10000084, 0x200)
top_set_msdc = (0x10000084, 0x400)

bus_open = (0x1000108c, 0x10)
bus_stop = (0x10001088, 0x10)
src_open = (0x1000108c, 0x10000)
src_stop = (0x10001088, 0x10000)
top_select = (0x10000088, 0x700)
top_commit = (0x10000004, 0x20000000)
top_open = (0x10000088, 0x8000)
electrical = [
    (0x10005028, 0x1F00), (0x11EA0084, 0x7C),
    (0x11EA0038, 0x04924800), (0x11EA0034, 0x036DB600),
    (0x11EA00B8, 0x3E), (0x11EA00B4, 1), (0x11EA00E8, 1),
    (0x11EA00E4, 0x3E), (0x11EA00F8, 0x3E), (0x11EA00F4, 1),
]
pad_mux = [(0x1000538c, 0x90000000), (0x1000539c, 0x99999)]
# mtk-mmc.c msdc_init_hw for mt6789: SDC_RX_ENH_EN | PAD_DAT_RD_RXDLY_SEL, PAD_CMD_RD_RXDLY_SEL.
tune = [(0x11EF0000, 0xA000), (0x11EF0004, 0x800)]

cases = [
    ("card present", "SDCD", {}, 1, []),
    ("card absent", "SDCD", {"SDIN": 0x1200}, 0, []),
    ("detect not available", "SDCD", {"SDIN": 0xFFFFFFFF}, 2, []),
    ("detect pin is output", "SDCD", {"SDD0": 0x80}, 2, []),
    ("detect pin mux", "SDCD", {"SDM0": 0x10000000}, 2, []),
    ("GPIO not initialized", "SDCD", {"GRAD": 0}, 2, []),
    ("AXI invalid selector", "SCOP 0", {"IAXI": 7}, 0, []),
    ("AXI PLL not ready", "SCOP 0", {"IAXI": 1}, 0, []),
    ("inaccessible status", "SCOP 0", {"SCST": 0xFFFFFFFF}, 0, []),
    ("invalid operation", "SCOP 4", {}, 0, []),
    ("HCLK on", "SCOP 0", {}, 1, []),
    ("HCLK enable did not latch", "SCOP 0", {"SCST": 0x84080010}, 0, [bus_open]),
    ("source clock did not stop", "SCOP 1", {}, 0, [src_stop]),
    ("retained 26 MHz and pads", "SCOP 1", {"SCST": 0x84090000}, 1, []),
    ("switch source from PLL", "SCOP 1", {"SCST": 0x84090000, "SCMX": 0x13000377},
     0, [top_select, top_commit]),
    ("switch source with TOP gated", "SCOP 1", {"SCST": 0x84090000, "SCMX": 0x13008377},
     0, [top_select, top_commit, top_open]),
    ("program pads", "SCOP 1", {"SCST": 0x84090000, "SDM1": 0, "SDM2": 0},
     0, electrical + pad_mux),
    ("pad failure blocks mux", "SCOP 1", {"SCST": 0x84090000, "PIES": 0},
     0, electrical),
    ("bad IOCFG blocks pad writes", "SCOP 1", {"SCST": 0x84090000, "PDRV": 0xFFFFFFFF}, 0, []),
    ("source ready", "SCOP 2", {}, 1, []),
    ("source enable did not latch", "SCOP 2", {"SCST": 0x84090000}, 0, [src_open, src_stop]),
    ("no HCLK", "SCOP 2", {"SCST": 0x84090010}, 0, []),
    ("wrong TOP mux", "SCOP 2", {"SCMX": 0x13000177}, 0, []),
    ("wrong pad drive", "SCOP 2", {"PDRV": 0x436D9600}, 0, []),
    ("stop HCLK with source isolated", "SCOP 3", {"SCST": 0x84090000}, 0, [bus_stop]),
    ("already stopped", "SCOP 3", {"SCST": 0x84090010}, 1, []),
    ("configure sampling", "SDTC", {}, 1, tune),
    ("sampling with clock stopped", "SDTC", {"SCST": 0x84090000}, 0, []),
    ("SCFR 26 MHz fallback", "SCFR", {}, 26000000, []),
    ("SCFR gated", "SCFR", {"SCMX": 0x13008077}, 0, []),
    ("SCFR unsupported mux 1", "SCFR", {"SCMX": 0x13000177}, 0, []),
    ("SCFR MAINPLL/12 without PLL", "SCFR", {"SCMX": 0x13000277}, 0, []),
    ("SCFR MAINPLL/12 182 MHz", "SCFR", {"SCMX": 0x13000277} | mainpll_2184, 182000000, []),
    ("SCFR MSDCPLL/2 200 MHz", "SCFR", {"SCMX": 0x13000477} | msdcpll_400, 200000000, []),
    ("SCFR MSDCPLL/2 192 MHz", "SCFR", {"SCMX": 0x13000477} | msdcpll_384, 192000000, []),
    ("SCOP 1 selects MAINPLL/12", "SCOP 1", {"SCST": 0x84090000} | mainpll_2184,
     0, [top_select, top_set_main, top_commit]),
    ("SCOP 1 retained MAINPLL/12", "SCOP 1", {"SCST": 0x84090000, "SCMX": 0x13000277} | mainpll_2184,
     1, []),
    ("SCOP 1 prefers MSDCPLL/2", "SCOP 1", {"SCST": 0x84090000} | mainpll_2184 | msdcpll_400,
     0, [top_select, top_set_msdc, top_commit]),
    ("SCOP 1 retained MSDCPLL/2", "SCOP 1", {"SCST": 0x84090000, "SCMX": 0x13000477} | msdcpll_400,
     1, []),
    ("SCOP 2 open MAINPLL/12", "SCOP 2", {"SCMX": 0x13000277} | mainpll_2184, 1, []),
    ("SCOP 2 open MSDCPLL/2", "SCOP 2", {"SCMX": 0x13000477} | msdcpll_400, 1, []),
    ("SCOP 2 rejects MAINPLL mux if PLL off", "SCOP 2", {"SCMX": 0x13000277}, 0, []),
    ("SDTC with MAINPLL/12", "SDTC", {"SCMX": 0x13000277} | mainpll_2184, 1, tune),
    ("SDTC with MSDCPLL/2", "SDTC", {"SCMX": 0x13000477} | msdcpll_400, 1, tune),
    # sdport.sys accepts paging and hibernation only on a slot whose card
    # child (_ADR 8) is not removable.
    ("card child address", "SDMM._ADR", {}, 8, []),
    ("card child not removable", "SDMM._RMV", {}, 0, []),
]

# GPIO7: edge, active both, exclusive, PullDefault and zero debounce.
sd_irq = bytes.fromhex("8c2000010001000500000000000017000019002300000007005c5f53422e47504f3000")
end_tag = b"\x79\x00"
gpio_events = [
    ("card inserted", 7, {}, True, 0x81, 1),
    ("card removed", 7, {"SDIN": 0x1200}, True, 0x80, 1),
    ("input unavailable", 7, {"SDIN": 0xFFFFFFFF}, True, None, 1),
    ("pin is output", 7, {"SDD0": 0x80}, True, None, 0),
    ("unrelated GPIO", 6, {}, True, None, 0),
    ("GPIO not ready", 7, {"GRAD": 0}, False, None, 0),
]

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--dsdt", type=Path, default=Path(__file__).resolve().parents[2] /
                    "Silicium-ACPI/Platforms/Teclast/t70pro/DSDT.asl")
args = parser.parse_args()
parent_fields = {"IAXI", "MPC0", "MPC1", "MPWR", "GRAD", "GREV", "GPIN", "GIRQ"}
fields = {name: ("\\_SB." if name in parent_fields else "\\_SB.SDC1.") + name for name in good}
with tempfile.TemporaryDirectory(prefix="woa-sd-acpi-") as temp:
    path = Path(temp)
    dsdt = compile_asl(args.dsdt, path / "DSDT")
    mock = fixture(path, fields)
    for case, method, updates, value, writes in cases:
        output = evaluate(dsdt, mock, fields, good | updates, rf"evaluate \_SB.SDC1.{method}")
        trace = output.split(r"Evaluating \_SB.SDC1.", 1)[1]
        readback = [int(v, 16) for v in re.findall(r"\[Integer\] = ([0-9A-F]+)", trace)]
        actual_writes = [(int(address, 16), int(v, 16)) for v, address in re.findall(
            r"SystemMemory Write:\s+Val ([0-9A-F]+) Addr ([0-9A-F]+) BitWidth 20", trace)]
        assert readback == [value] and actual_writes == writes, (case, readback, actual_writes, trace)
        assert not re.search(r"\bAE_[A-Z_]+\b", trace), (case, trace)

    for case, pin, updates, gpio_ready, code, samples in gpio_events:
        output = evaluate(dsdt, mock, fields, good | updates,
                          r"evaluate \_SB.GPO0._AEI", rf"evaluate \_SB.GPO0._EVT {pin}")
        trace = output.split(r"Evaluating \_SB.GPO0._AEI", 1)[1]
        resource_trace, event_trace = trace.split(r"Evaluating \_SB.GPO0._EVT", 1)
        rows = re.findall(r"^\s*[0-9A-F]{4}: ((?:[0-9A-F]{2} )+)", resource_trace, re.M)
        inline = re.findall(r"\[Buffer\] Length [0-9A-F]+ =\s*(?:0000:\s*)?((?:[0-9A-F]{2} ?)+)",
                            resource_trace)
        resource = bytes.fromhex("".join(rows or inline))
        assert resource == (sd_irq if gpio_ready else b"") + end_tag, (case, resource.hex(), trace)
        observed = [(name, int(value, 16)) for name, value in re.findall(
            r"Received a Device Notify on \[([^]]+)\].*Value (0x[0-9A-Fa-f]+)", event_trace)]
        expected = [("SDC1", code)] if code is not None else []
        assert observed == expected, (case, observed, trace)
        reads = re.findall(r"SystemMemory\s+Read\s*:\s+Val [0-9A-F]+ Addr 0*10005200 BitWidth 20",
                           event_trace)
        assert len(reads) == samples, (case, reads, trace)
        assert not re.search(r"\bAE_[A-Z_]+\b", trace), (case, trace)

    sd_input = list(fields).index("SDIN")
    output = evaluate(dsdt, mock, fields, good | {"SDIN": 0},
                      r"evaluate \_SB.GPO0._EVT 7", f"evaluate STRG {sd_input} 0x80",
                      r"evaluate \_SB.GPO0._EVT 7")
    codes = re.findall(r"Received a Device Notify on \[SDC1\].*Value (0x[0-9A-Fa-f]+)", output)
    assert codes == ["0x80", "0x81"], output
    assert not re.search(r"\bAE_[A-Z_]+\b", output), output

print(f"SD ACPI checks passed: {len(cases)} methods and {len(gpio_events) + 1} GPIO event cases")
