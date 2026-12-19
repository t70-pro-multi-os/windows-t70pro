#!/usr/bin/env python3
"""Build the ARM64 UFX client with a real FunctionCore source directory."""
import argparse
import importlib.util
import json
import os
import re
import shutil
import sys
import tempfile
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "MtkCamera"))
import wdk  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend-dir", type=Path, default=HERE.parent / "MtkUsb")
    parser.add_argument("--output-dir", required=True, type=Path)
    parser.add_argument("--test", action="store_true", help="exercise compiled transfer callbacks under ARM64 emulation")
    parser.add_argument("--urs-parent-hid", help="render INF for the board's URS function child")
    args = parser.parse_args()
    if args.output_dir.exists():
        parser.error("--output-dir must be new")
    if args.urs_parent_hid and not re.fullmatch("[A-Z]{3,4}[0-9A-F]{4}", args.urs_parent_hid):
        parser.error("--urs-parent-hid must be an uppercase ACPI hardware ID")
    test_python = Path(sys.executable)
    if args.test and importlib.util.find_spec("unicorn") is None:
        test_python = HERE.parents[2] / ".venv/bin/python"
        if not os.access(test_python, os.X_OK):
            parser.error("--test requires Python with Unicorn installed")

    backend = args.backend_dir.resolve()
    sources = [HERE / "Driver.c", HERE / "Transfer.c", HERE / "Interrupt.c", backend / "FunctionCore.c"]
    inputs = [*sources, HERE / "UsbFunction.h", HERE / "Peer.h", backend / "FunctionCore.h",
              Path(__file__).resolve(), HERE / "MtkUsbFunction.inf.in"]
    if args.test:
        inputs.extend([HERE / "TransferTest.c", HERE / "InterruptTest.c"])
    if any(not p.is_file() for p in inputs):
        parser.error("--backend-dir must contain FunctionCore.c and FunctionCore.h")
    ufx_headers = wdk.WDK / f"Include/{wdk.VERSION}/km/ufx/1.1"
    ufx_stub = wdk.KM / "ufx/1.1/ufxstub.lib"
    source_hashes = {str(p): wdk.sha256(p) for p in inputs}

    with tempfile.TemporaryDirectory(prefix="mtk-usb-function-") as tmp:
        work = Path(tmp)
        objects = wdk.compile_kernel(work, sources, extra=["/I" + str(backend), "/imsvc" + str(ufx_headers)])
        image = work / "MtkUsbFunction.sys"
        link_map = wdk.link_driver(work, objects, image, kmdf=True, libraries=[ufx_stub])
        report = wdk.verify_image(image, link_map, kmdf=True,
                                  required_imports=("WdfVersionBindClass", "WdfVersionUnbindClass"))
        if not re.search(r"\b_UFX_BIND_INFO\b", link_map.read_text(errors="replace")):
            raise SystemExit("UFX 1.1 class binding missing from the ARM64 image")
        report["ufx_class_binding"] = "_UFX_BIND_INFO"
        if args.test:
            test = HERE / "TransferTest.c"
            test_objects = wdk.compile_kernel(work, [test],
                extra=["/I" + str(backend), "/imsvc" + str(ufx_headers), "/GS-", "/D_NTOSKRNL_"])
            exe = work / "MtkUsbFunctionTransferTests.exe"
            wdk.run("lld-link", "/nologo", "/machine:arm64", "/subsystem:native", "/entry:TestMain",
                    "/nodefaultlib", "/opt:ref", "/out:" + str(exe), *test_objects,
                    wdk.KM / "ntoskrnl.lib", wdk.KM / "libcntpr.lib")
            test_report = work / "transfer-tests.json"
            wdk.run(test_python, HERE.parent / "test-request.py", exe,
                    "--test-name", "MtkUsbFunction", "--report", test_report,
                    "--production-source", HERE / "Transfer.c", "--test-source", test)
            evidence = json.loads(test_report.read_text())
            evidence["scope"] = "ARM64 transfer work, HostConnect, and cancellation with a synthetic MUSB backend."
            evidence["coverage"] = [
                "Each lease prerequisite is necessary before service.",
                "Bus reset retires an old transfer; stale EP0 IN token cannot advance a current request.",
                "EP0 multipacket IN, real data ZLP, delayed status OUT receipt and SET_ADDRESS status IN receipt.",
                "A new SETUP delivered with the previous status receipt preserves the address and completion.",
                "Bulk IN append-ZLP and short bulk OUT, with halt pausing a pending OUT.",
                "EP2 descriptor, packet and interval bounds, one-packet IN, ZLP, halt and receipt.",
                "EP2 reconfiguration disables first, deconfiguration retires first, and reset and cancel retire pending work.",
                "Live bulk OUT, armed bulk IN and EP2 cancellations retire their FIFO while preserving EP0 and the link.",
                "Unmark/cancel ownership, pending bus reset, failed endpoint I/O, data-line revocation, and pull-up teardown.",
                "Deferred HostConnect confirms the token without the transfer lock before setting pull-up.",
                "Confirmation error, revocation, token change, D0 closure and teardown prevent pull-up.",
                "Duplicate kicks and a shutdown racing confirmation complete a HostConnect event exactly once.",
            ]
            test_report.write_text(json.dumps(evidence, indent=2) + "\n")
            report["transfer_tests"] = test_report.name

            irq_test = HERE / "InterruptTest.c"
            irq_objects = wdk.compile_kernel(work, [irq_test],
                extra=["/I" + str(backend), "/imsvc" + str(ufx_headers), "/GS-", "/D_NTOSKRNL_"])
            irq_exe = work / "MtkUsbFunctionInterruptTests.exe"
            wdk.run("lld-link", "/nologo", "/machine:arm64", "/subsystem:native", "/entry:TestMain",
                    "/nodefaultlib", "/opt:ref", "/out:" + str(irq_exe), *irq_objects,
                    wdk.KM / "ntoskrnl.lib", wdk.KM / "libcntpr.lib")
            irq_report = work / "interrupt-tests.json"
            wdk.run(test_python, HERE.parent / "test-request.py", irq_exe,
                    "--test-name", "MtkUsbFunctionInterrupt", "--report", irq_report,
                    "--production-source", HERE / "Interrupt.c", "--test-source", irq_test)
            evidence = json.loads(irq_report.read_text())
            evidence["scope"] = ("ARM64 GSIV160 ISR, enable, disable and mask synchronization with the "
                                 "role provider's L1 accessors modeled.")
            evidence["coverage"] = [
                "An enabled group asserting before EvtInterruptEnable is masked and claimed without a DPC.",
                "Enable and every later mask write drop level-1 groups the child does not own.",
                "A live owned event masks every group, bumps the epoch and queues one DPC; a stale rearm is refused.",
                "A foreign group asserting while live is masked and claimed; the rearm leaves the PIO groups only.",
                "Nothing enabled pending is unclaimed and writes nothing.",
                "A mask that does not take faults the child once and later interrupts retry it, claimed.",
                "Unreadable or all-ones L1 registers are unclaimed with a blind mask and one fault DPC.",
                "The D0 exit close and EvtInterruptDisable mask whether or not the child is live.",
                "After the lease is released the ISR and disable leave the controller untouched.",
            ]
            irq_report.write_text(json.dumps(evidence, indent=2) + "\n")
            report["interrupt_tests"] = irq_report.name
        if any(wdk.sha256(p) != source_hashes[str(p)] for p in inputs):
            raise SystemExit("UFX wrapper or backend changed during build")
        report["scope"] = "Unsigned ARM64 UFX 1.1 client with the real MUSB function core."
        report["source_sha256"] = source_hashes
        report["driver_sha256"] = wdk.sha256(image)
        report["driver_bytes"] = image.stat().st_size
        report["urs_parent_hid"] = args.urs_parent_hid
        args.output_dir.mkdir(parents=True)
        shutil.copyfile(image, args.output_dir / image.name)
        shutil.copyfile(link_map, args.output_dir / link_map.name)
        if args.test:
            for artifact in (test_report, exe, irq_report, irq_exe):
                shutil.copyfile(artifact, args.output_dir / artifact.name)
        if args.urs_parent_hid:
            inf = (HERE / "MtkUsbFunction.inf.in").read_text()
            (args.output_dir / "MtkUsbFunction.inf").write_text(inf.replace("@URS_PARENT_HID@", args.urs_parent_hid))
        (args.output_dir / "verification.json").write_text(json.dumps(report, indent=2) + "\n")
        print(f"{image.name}: {report['driver_bytes']} bytes; sha256 {report['driver_sha256']}")


if __name__ == "__main__":
    main()
