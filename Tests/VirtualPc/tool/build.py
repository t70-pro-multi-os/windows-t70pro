# Test only: build woadevnode.exe (ARM64 console, no CRT) in the builder.
import json, subprocess
from pathlib import Path
here = Path(__file__).resolve().parent
t = Path.home() / 'teclast-t70pro/Mu-Silicium/Windows/Toolchain'
sdk = t / 'microsoft.windows.sdk.cpp/c/Include/10.0.26100.0'
crt = next((t / 'msvc-crt-headers').rglob('excpt.h')).parent
includes = [sdk / 'um', sdk / 'shared', sdk / 'ucrt', crt]
roots = [{'type': 'directory', 'name': str(f), 'contents': [
    {'type': 'file', 'name': str(p.relative_to(f)), 'external-contents': str(p)}
    for p in f.rglob('*') if p.is_file()]} for f in includes]
ov = Path('/tmp/woadevnode-overlay.json')
ov.write_text(json.dumps({'version': 0, 'case-sensitive': False, 'roots': roots}))
subprocess.run(['clang-cl', '--target=arm64-pc-windows-msvc', '/nologo', '/c', '/O1', '/GS-', '/Zl', '/W3',
                '/DUNICODE', '/D_UNICODE', '/D_ARM64_', '/DWIN64', '/DWINVER=0x0A00', '/D_WIN32_WINNT=0x0A00',
                '/clang:-Wno-nonportable-include-path', '/clang:-Wno-ignored-attributes', '/clang:-Wno-ignored-pragma-intrinsic',
                '/clang:-ivfsoverlay', '/clang:' + str(ov), *['/imsvc' + str(p) for p in includes],
                str(here / 'woadevnode.c'), '/Fo' + str(here / 'woadevnode.obj')], check=True)
lib = t / 'microsoft.windows.sdk.cpp.arm64/c/um/arm64'
subprocess.run(['lld-link', '/nologo', '/machine:arm64', '/subsystem:console', '/entry:entry', '/nodefaultlib',
                '/out:' + str(here / 'woadevnode.exe'), str(here / 'woadevnode.obj'),
                *[str(lib / n) for n in ('kernel32.Lib', 'SetupAPI.Lib', 'newdev.lib', 'cfgmgr32.lib', 'shell32.lib', 'User32.Lib')]], check=True)
print('built', here / 'woadevnode.exe')
