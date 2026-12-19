#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test only the portable audio config code; no firmware build or hardware I/O.
The stock aw882xx_acf.bin fixture is optional: without it the suites that
decode the real ACF are skipped and every other suite still runs."""
import argparse
import hashlib
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('stock_acf', type=Path, nargs='?',
                    help='optional hash-checked stock aw882xx_acf.bin for the ACF decoder suites')
parser.add_argument('--linux-system-sanitizers', action='store_true',
                    help='link existing system libasan/libubsan with Clang instrumentation')
parser.add_argument('--linux-system-thread-sanitizer', action='store_true',
                    help='build every suite with ThreadSanitizer instead of AddressSanitizer '
                         'and link existing system libtsan/libubsan')
args = parser.parse_args()
if args.linux_system_sanitizers and sys.platform != 'linux':
    parser.error('--linux-system-sanitizers requires Linux')
if args.linux_system_thread_sanitizer and sys.platform != 'linux':
    parser.error('--linux-system-thread-sanitizer requires Linux')
if args.linux_system_sanitizers and args.linux_system_thread_sanitizer:
    parser.error('choose one of --linux-system-sanitizers and --linux-system-thread-sanitizer')


def compile_test(command, **kwargs):
    if args.linux_system_thread_sanitizer:
        command = ['-fsanitize=thread,undefined' if c == '-fsanitize=address,undefined' else c
                   for c in command]
    if (args.linux_system_sanitizers or args.linux_system_thread_sanitizer) and '-c' not in command:
        # Keep the sanitizer runtimes first in ELF DT_NEEDED.
        runtime = '-ltsan' if args.linux_system_thread_sanitizer else '-lasan'
        command = command[:1] + ['-fno-sanitize-link-runtime', runtime, '-lubsan'] + command[1:]
    return subprocess.run(command, **kwargs)



fixture = args.stock_acf.resolve() if args.stock_acf else None
expected = '4bb530416e53d20bdb4e42fd63a77e04c7d1aa26ced0c24404752bf967385bd5'
if fixture and hashlib.sha256(fixture.read_bytes()).hexdigest() != expected:
    parser.error('fixture is not the independently identified MT6789 stock ACF')
skipped = []


def run_fixture(exe, name):
    # Suites that decode the real stock ACF need the external fixture.
    if fixture is None:
        skipped.append(name)
    else:
        subprocess.run([str(exe), str(fixture)], check=True)


root = Path(__file__).resolve().parent
# Static reference-name check, not Microsoft's INFVerif or installation.
inf = (root/'MtkAudio.inf').read_text(encoding='utf-8')
assert inf.count('AddInterface=') == 12
# The INF declares exactly the KMDF that build.py compiles and links.
assert inf.count('KmdfLibraryVersion=') == 1 and 'KmdfLibraryVersion=1.33' in inf
builder = (root/'build.py').read_text()
assert "KMDF_MINOR = 33" in builder
assert "f'/DKMDF_VERSION_MINOR={KMDF_MINOR}'" in builder
assert "f'/DKMDF_MINIMUM_VERSION_REQUIRED={KMDF_MINOR}'" in builder
assert "'/W4', '/WX'" in builder
# Attempt markers name the driver build: the INF DriverVer, one byte per field.
assert "'/DMTK_AUDIO_DRIVER_BUILD=' + inf_driver_build(inf_path.read_text(" in builder
# aw882xx_acf.bin is optional: never an active SourceDisksFiles/CopyFiles entry
# in the source INF, only the two lines stage-audio-package.py --stock-acf enables.
active = [line.split(';', 1)[0].strip().lower() for line in inf.splitlines()]
assert not any('aw882xx_acf.bin' in line for line in active)
assert [line.strip() for line in inf.splitlines() if line.startswith(';optional-acf ')] == [
    ';optional-acf aw882xx_acf.bin=1', ';optional-acf aw882xx_acf.bin']
driver_ver = [line.split('=', 1)[1].strip() for line in inf.splitlines() if line.startswith('DriverVer=')]
assert driver_ver == ['12/20/2026,0.3.3.11']
assert [line for line in active if 'acpi\\' in line] == [r'%description%=install,acpi\hana67ad']
# Core PortCls/KS registration belongs to the model's actual DDInstall.
install = inf.split('[Install.NT]', 1)[1].split('[', 1)[0]
entries = dict(line.lower().replace(' ', '').split('=', 1) for line in install.splitlines()
               if '=' in line and not line.lstrip().startswith(';'))
assert set(entries['include'].split(',')) == {'ks.inf', 'wdmaudio.inf'}
assert set(entries['needs'].split(',')) == {'ks.registration', 'wdmaudio.registration'}
for name, source in (('MtkWave', 'WaveCyclicPortOwner.cpp'), ('MtkTopology', 'AudioEndpoint.cpp'),
                     ('MtkWaveIn', 'AudioCapture.cpp'), ('MtkTopologyMic', 'AudioCapture.cpp'),
                     ('MtkWaveFm', 'FmCapture.cpp'), ('MtkTopologyFm', 'FmCapture.cpp')):
    assert ','.join(repr(c) for c in name) in (root/source).read_text()
    assert inf.count(','+name+',') == 2
# The FM endpoint: KSNODETYPE_FM_RX association, and its name under the bridge
# pin's name GUID in the driver's software key (FmTopology.cpp declares both).
fm_topology = (root/'FmTopology.cpp').read_text()
assert 'FmRx={0x834a733c,0xf485,0x41c0,' in fm_topology and 'FmName={0x046238f9,0x955c,0x4fec,' in fm_topology
assert 'HKR,EP\\0,%EndpointAssociation%,,%FmRxCategory%' in inf
assert 'FmRxCategory="{834A733C-F485-41C0-A62B-513025014E40}"' in inf
assert 'FmNameGuid="{046238F9-955C-4FEC-AAD6-4E6475A49BA7}"' in inf
assert 'HKR,%MediaCategories%\\%FmNameGuid%,Name,,%FmName%' in inf and 'AddReg=FmName.Reg' in install
assert 'MediaCategories="MediaCategories"' in inf and 'FmName="FM \uB77C\uB514\uC624"' in inf
assert 'HKLM' not in inf
# Only that name is outside ASCII; the staged INF is UTF-16 (stage-audio-package.py).
assert [line for line in inf.splitlines() if not line.isascii()] == ['FmName="FM \uB77C\uB514\uC624"']
# Each filter has two interface classes. The duplex harness enforces the
# actual PortCls limit received at AddDevice, including both render filters.
filters = {line.split(',')[1] for line in active if line.startswith('addinterface=')}
assert len(filters) == 6
assert sum((root/source).read_text().count('PcRegisterSubdevice(') for source in
           ('AudioEndpoint.cpp', 'WaveCyclicPortOwner.cpp', 'AudioCapture.cpp', 'FmCapture.cpp')) == len(filters)
with tempfile.TemporaryDirectory(prefix='woa-audio-config-') as tmp:
    for name, sources in (
        ('MtkTopologyMiniportTest', ('AnalogJack', 'MtkTopologyMiniport', 'MtkTopologyMiniportTest')),
        ('AudioServiceSinkOwnerTest', ('AudioServiceSinkOwner', 'AudioServiceSinkOwnerTest')),
        ('AudioEndpointTest', ('AnalogJack', 'MtkTopologyMiniport', 'AudioEndpoint', 'AudioEndpointTest'))):
        exe = Path(tmp)/name
        compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I'+str(root/'Tests/include'),
                        *[str(root/(x+'.cpp')) for x in sources], '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)
    # Actual topology property dispatch -> KS adapter; only SPB resources and
    # profile fixtures are mocked. C ABI is compiled separately from C++.
    topology_objects = []
    for name in ('AwKsVolume', 'AwVolume'):
        obj = Path(tmp)/(name+'-topology.o')
        compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I'+str(root/'Tests/spb-resources'), '-I'+str(root/'Tests/include'),
                        '-c', str(root/(name+'.c')), '-o', str(obj)], check=True)
        topology_objects.append(str(obj))
    exe = Path(tmp)/'MtkTopologyVolumeTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/spb-resources'), '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('AnalogJack', 'MtkTopologyMiniport',
                      'MtkTopologyVolume','AudioEndpointVolume','MtkTopologyVolumeTest')],
                    *topology_objects, '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'WaveCyclicBufferTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'WaveCyclicBuffer.cpp'),
                    str(root/'WaveCyclicBufferTest.cpp'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'WaveCyclicMiniportTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'WaveCyclicMiniport.cpp'),
                    str(root/'WaveCyclicMiniportTest.cpp'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'WaveCyclicPortOwnerTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveCyclicMiniport',
                      'WaveCyclicPortOwner','WaveCyclicPortOwnerTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'WaveCyclicServiceTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'WaveCyclicService.cpp'),
                    str(root/'WaveCyclicServiceTest.cpp'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'AfeDl1InterruptTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveCyclicService',
                      'AfeDl1Interrupt','AfeDl1InterruptTest')], '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'AfeInterruptOwnerTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveCyclicService',
                      'AfeDl1Interrupt','AfeInterruptOwner','AfeIrqSource','AfeInterruptOwnerTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'AfeIrqSourceTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'AfeIrqSource.cpp'),
                    str(root/'AfeIrqSourceTest.cpp'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'AfeIrqRecoveryTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveCyclicService',
                      'AfeDl1Interrupt','AfeInterruptOwner','AfeIrqSource',
                      'AfeIrqRecovery','AfeIrqRecoveryTest')], '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    board_objects = []
    for name in ('AfeMapping','AfeMappedIo'):
        obj = Path(tmp)/('board-'+name+'.o')
        compile_test(['clang','-std=c11','-Wall','-Wextra','-Werror',
                        '-fsanitize=address,undefined','-fno-sanitize-recover=all',
                        '-I'+str(root/'Tests/include'),'-c',str(root/(name+'.c')),
                        '-o',str(obj)],check=True)
        board_objects.append(str(obj))
    exe = Path(tmp)/'WaveCyclicBoardTest'
    compile_test(['clang++','-std=c++17','-Wall','-Wextra','-Werror','-pthread',
                    '-fsanitize=address,undefined','-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveCyclicService',
                      'AfeDl1Interrupt','AfeInterruptOwner','AfeIrqSource',
                      'AfeIrqRecovery','WaveCyclicBoard','WaveCyclicBoardTest')],
                    *board_objects,'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
    config_objects = []
    for name in ('WaveRtFormat', 'WavePrepare', 'AfePrepare', 'AfeFormat', 'AfeGeometry',
                 'ConfigureMapped', 'AfeMapping', 'AfeConfigure', 'AfeAddress', 'AfeFormatUpdate'):
        obj = Path(tmp)/('config-'+name+'.o')
        compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I'+str(root/'Tests/include'), '-c', str(root/(name+'.c')),
                        '-o', str(obj)], check=True)
        config_objects.append(str(obj))
    start_objects=[]
    for name in ('AfeStartRequest','AfeIrqCount','AfeCur32','AfePosition','AfeStopRequest','AfeDisableRequest','AfePrefetch'):
        obj=Path(tmp)/(name+'.o')
        compile_test(['clang','-std=c11','-Wall','-Wextra','-Werror',
                        '-fsanitize=address,undefined','-fno-sanitize-recover=all',
                        '-I'+str(root/'Tests/include'),'-c',str(root/(name+'.c')),
                        '-o',str(obj)],check=True)
        start_objects.append(str(obj))
    exe = Path(tmp)/'WaveCyclicStreamTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveCyclicBuffer',
                      'WaveCyclicStream','WaveCyclicFactory','WaveCyclicService','WaveCyclicMiniport','AudioServiceSinkOwner','AudioExportOwner','WaveCyclicStreamTest')], *config_objects[:5], *config_objects[7:], *start_objects,
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'WaveRtStreamConfigureTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveRtStreamBase',
                      'WaveRtStreamConfigure', 'WaveRtDmaOwner', 'WaveRtMdlOwner',
                      'WaveRtStreamConfigureTest')], *config_objects, '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'WaveRtStreamTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveRtStream','WaveRtComStreamBase',
                      'WaveRtBufferedStreamBase','WaveRtStreamBase','WaveRtStreamConfigure',
                      'WaveRtDmaOwner','WaveRtMdlOwner','WaveRtMiniportBoundary','WaveRtStreamTest')],
                    *config_objects, '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'WaveRtComStreamBaseTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveRtComStreamBase',
                      'WaveRtBufferedStreamBase','WaveRtStreamBase','WaveRtStreamConfigure',
                      'WaveRtDmaOwner','WaveRtMdlOwner','WaveRtComStreamBaseTest')],
                    *config_objects, '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'WaveRtBufferedStreamBaseTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveRtBufferedStreamBase',
                      'WaveRtStreamBase', 'WaveRtStreamConfigure', 'WaveRtDmaOwner',
                      'WaveRtMdlOwner', 'WaveRtBufferedStreamBaseTest')],
                    *config_objects, '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'WaveRtDmaOwnerTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'WaveRtDmaOwner.cpp'),
                    str(root/'WaveRtMdlOwner.cpp'), str(root/'WaveRtDmaOwnerTest.cpp'),
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp)/'WaveRtMdlOwnerTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'WaveRtMdlOwner.cpp'),
                    str(root/'WaveRtMdlOwnerTest.cpp'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    objects = []
    for name in ('WaveRtFormat', 'WavePrepare', 'AfePrepare', 'AfeFormat', 'AfeGeometry'):
        obj = Path(tmp)/(name+'.o')
        compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I'+str(root/'Tests/include'), '-c', str(root/(name+'.c')),
                        '-o', str(obj)], check=True)
        objects.append(str(obj))
    exe = Path(tmp)/'WaveRtStreamBaseTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'WaveRtStreamBase.cpp'),
                    str(root/'WaveRtStreamBaseTest.cpp'), *objects, '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp) / 'WaveRtFormatTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('WaveRtFormat', 'WavePrepare',
                      'AfePrepare', 'AfeFormat', 'AfeGeometry', 'WaveRtFormatTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp) / 'AudioResourceOwnerTest'
    compile_test(['clang++', '-std=c++17', '-pthread', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('AudioResourceOwner',
                      'AfeResourceMapping','WaveRtMiniport','WaveRtIntersection',
                      'WaveRtMiniportBoundary','WaveRtMdlOwner','WaveRtDmaOwner','AudioResourceOwnerTest')],
                    str(Path(tmp)/'config-AfeMapping.o'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'AudioExportOwnerTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    str(root/'AudioServiceSinkOwner.cpp'),str(root/'AudioExportOwner.cpp'),str(root/'AudioExportOwnerTest.cpp'),
                    '-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)

    exe = Path(tmp) / 'AudioDomainOwnerTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    str(root/'AudioDomainOwner.cpp'),str(root/'AudioDomainOwnerTest.cpp'),
                    '-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)

    render_diag = Path(tmp)/'AudioRenderDiag.o'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-c', str(root/'AudioRenderDiag.c'), '-o', str(render_diag)], check=True)
    exe = Path(tmp) / 'RenderDiagTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AudioRenderDiag.c'), str(root/'RenderDiagTest.c'),
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    # The decoder reads the same layout the C structure writes.
    sample = subprocess.run([str(exe), '--sample'], check=True, capture_output=True, text=True).stdout
    decoder = root.parent.parent/'Platforms/Teclast/t70proPkg/Tools/decode-audio-diag.py'
    subprocess.run([sys.executable, str(root/'RenderDiagDecodeTest.py'), str(decoder)],
                   input=sample, check=True, text=True)

    exe = Path(tmp) / 'AudioDriverTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('AudioDomainOwner',
                      'AudioServiceSinkOwner','AudioExportOwner','AnalogJack','AudioCyclicStart','AudioDriverTest')],
                    str(render_diag), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'AudioDeviceStartTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('AudioDeviceStart',
                      'AudioResourceOwner','AfeResourceMapping','DmaAdapterOwner',
                      'WaveRtPortBind','WaveRtMiniport','WaveRtIntersection',
                      'WaveRtMiniportBoundary','WaveRtMdlOwner','WaveRtDmaOwner','AudioDeviceStartTest')],
                    str(Path(tmp)/'config-AfeMapping.o'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'DmaAdapterOwnerTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('DmaAdapterOwner',
                      'WaveRtMiniport','WaveRtIntersection','WaveRtMiniportBoundary','WaveRtMdlOwner','WaveRtDmaOwner','DmaAdapterOwnerTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'AfeResourceMappingTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'AfeResourceMapping.cpp'),
                    str(root/'WaveRtMiniportBoundary.cpp'), str(root/'AfeResourceMappingTest.cpp'),
                    str(Path(tmp)/'config-AfeMapping.o'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'WaveRtMiniportTest'
    compile_test(['clang++', '-std=c++17', '-pthread', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'WaveRtMiniport.cpp'), str(root/'WaveRtIntersection.cpp'),
                    str(root/'WaveRtMiniportBoundary.cpp'), str(root/'WaveRtMiniportTest.cpp'),
                    *objects, '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'WaveRtMiniportBoundaryTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'WaveRtMiniportBoundary.cpp'),
                    str(root/'WaveRtMiniportBoundaryTest.cpp'), str(root/'WaveRtPortBind.cpp'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'WaveRtPortBindTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'WaveRtPortBind.cpp'),
                    str(root/'WaveRtPortBindTest.cpp'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'PortClsOwnerTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'PortClsOwner.c'),
                    str(root/'PortClsOwnerTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    exe = Path(tmp) / 'RouteObserveTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AfeRouteObserve.c'), str(root/'RouteObserveTest.c'),
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
    for test in ('AcfTest', 'RegisterTest', 'BoardTest', 'PreflightTest', 'ProfileTest', 'PairProfileTest'):
        exe = Path(tmp) / test
        compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        str(root/'AwAcf.c'), str(root/'AwRegisters.c'), str(root/'AwBoard.c'), str(root/'AwPreflight.c'), str(root/'AwProfile.c'), str(root/'AwPairProfile.c'),
                        str(root/(test+'.c')), '-o', str(exe)], check=True)
        run_fixture(exe, test)

    exe = Path(tmp) / 'SpbTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'), str(root/'AwSpb.c'), str(root/'AwMask.c'), str(root/'AwIdentity.c'),
                    str(root/'AwVolume.c'), str(root/'AwVolumeUpdate.c'),
                    str(root/'AwTxField.c'), str(root/'AwTxUpdate.c'), str(root/'AwStatus.c'), str(root/'AwProbe.c'),
                    str(root/'SpbTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'MaskTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AwMask.c'), str(root/'MaskTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'IdentityTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AwIdentity.c'), str(root/'IdentityTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'VolumeTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AwVolume.c'), str(root/'VolumeTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'TxFieldTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AwTxField.c'), str(root/'TxFieldTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'VolumeUpdateTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AwVolume.c'), str(root/'AwVolumeUpdate.c'),
                    str(root/'VolumeUpdateTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'TxUpdateTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AwTxField.c'), str(root/'AwTxUpdate.c'),
                    str(root/'TxUpdateTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'StatusTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AwStatus.c'), str(root/'StatusTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'ProbeTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AwIdentity.c'), str(root/'AwStatus.c'), str(root/'AwProbe.c'),
                    str(root/'ProbeTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'PairProbeTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AwIdentity.c'), str(root/'AwStatus.c'), str(root/'AwProbe.c'),
                    str(root/'AwPairProbe.c'), str(root/'PairProbeTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'GeometryTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AfeGeometry.c'), str(root/'GeometryTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'FormatTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AfeFormat.c'), str(root/'FormatTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'PrepareTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AfeFormat.c'), str(root/'AfeGeometry.c'),
                    str(root/'AfePrepare.c'), str(root/'PrepareTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'PositionTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AfeFormat.c'), str(root/'AfeGeometry.c'), str(root/'AfePrepare.c'),
                    str(root/'AfePosition.c'), str(root/'PositionTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'IrqCountTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AfeFormat.c'), str(root/'AfeGeometry.c'), str(root/'AfePrepare.c'),
                    str(root/'AfeIrqCount.c'), str(root/'IrqCountTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'AddressTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AfeFormat.c'), str(root/'AfeGeometry.c'), str(root/'AfePrepare.c'),
                    str(root/'AfeAddress.c'), str(root/'AddressTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'FormatUpdateTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AfeFormat.c'), str(root/'AfeFormatUpdate.c'),
                    str(root/'FormatUpdateTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'ConfigureTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    str(root/'AfeFormat.c'), str(root/'AfeGeometry.c'), str(root/'AfePrepare.c'),
                    str(root/'AfeAddress.c'), str(root/'AfeFormatUpdate.c'),
                    str(root/'AfeConfigure.c'), str(root/'ConfigureTest.c'), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'PairInspectTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in ('AwAcf','AwRegisters','AwBoard',
                      'AwPreflight','AwProfile','AwPairProfile','AwIdentity','AwStatus',
                      'AwProbe','AwPairProbe','AwPairInspect','PairInspectTest')],
                    '-o', str(exe)], check=True)
    run_fixture(exe, 'PairInspectTest')

    exe = Path(tmp) / 'IrqFieldsTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in ('AfeFormat','AfeGeometry',
                      'AfePrepare','AfeIrqCount','AfeIrqFields','IrqFieldsTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'AudioInspectTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in ('AfeFormat','AfeGeometry','AfePrepare',
                      'AwAcf','AwRegisters','AwBoard','AwPreflight','AwProfile','AwPairProfile',
                      'AwIdentity','AwStatus','AwProbe','AwPairProbe','AwPairInspect',
                      'AudioInspect','AudioInspectTest')], '-o', str(exe)], check=True)
    run_fixture(exe, 'AudioInspectTest')

    exe = Path(tmp) / 'AudioRouteInspectTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in ('AfeFormat','AfeGeometry','AfePrepare',
                      'AwAcf','AwRegisters','AwBoard','AwPreflight','AwProfile','AwPairProfile',
                      'AwIdentity','AwStatus','AwProbe','AwPairProbe','AwPairInspect',
                      'AudioInspect','AfeRouteObserve','AudioRouteInspect',
                      'AudioRouteInspectTest')], '-o', str(exe)], check=True)
    run_fixture(exe, 'AudioRouteInspectTest')

    exe = Path(tmp) / 'PcmRingCopyTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in ('AfeFormat','AfeGeometry',
                      'AfePrepare','PcmRingCopy','PcmRingCopyTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'MappedIoTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AfeMappedIo','AfeFormat',
                      'AfeGeometry','AfePrepare','AfeAddress','AfeFormatUpdate',
                      'AfeConfigure','MappedIoTest')], '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'MappingTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AfeMapping','AfeMappedIo','AfeFormat','AfeGeometry',
                      'AfePrepare','AfeAddress','AfeFormatUpdate','AfeConfigure',
                      'ConfigureMapped','AfeRouteObserve','RouteMapped','MappingTest')], '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'ConfigureMappedTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AfeMapping','AfeFormat',
                      'AfeGeometry','AfePrepare','AfeAddress','AfeFormatUpdate',
                      'AfeConfigure','ConfigureMapped','ConfigureMappedTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'RouteMappedTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AfeMapping','AfeRouteObserve',
                      'RouteMapped','RouteMappedTest')], '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'WavePrepareTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in ('AfeFormat','AfeGeometry',
                      'AfePrepare','WavePrepare','WavePrepareTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'Wave24ConvertTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in
                      ('Wave24Convert','Wave24ConvertTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'Wave24RingTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in ('AfeFormat','AfeGeometry',
                      'AfePrepare','WavePrepare','Wave24Convert','PcmRingCopy',
                      'Wave24Ring','Wave24RingTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'WaveRingTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in ('AfeFormat','AfeGeometry',
                      'AfePrepare','WavePrepare','Wave24Convert','PcmRingCopy',
                      'Wave24Ring','WaveRing','WaveRingTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'FormatMappedObserveTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AfeMapping','AfeFormat',
                      'AfeGeometry','AfePrepare','FormatMappedObserve',
                      'FormatMappedObserveTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'AddressMappedObserveTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AfeMapping','AfeFormat',
                      'AfeGeometry','AfePrepare','AddressMappedObserve',
                      'AddressMappedObserveTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'SerialDecodeTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in
                      ('AwAcf','AwRegisters','AwSerialDecode','SerialDecodeTest')],
                    '-o', str(exe)], check=True)
    run_fixture(exe, 'SerialDecodeTest')

    exe = Path(tmp) / 'PairSerialTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in ('AwAcf','AwRegisters',
                      'AwBoard','AwPreflight','AwProfile','AwPairProfile',
                      'AwSerialDecode','AwPairSerial','PairSerialTest')],
                    '-o', str(exe)], check=True)
    run_fixture(exe, 'PairSerialTest')

    exe = Path(tmp) / 'SpbProfileVolumeTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AwAcf','AwRegisters',
                      'AwBoard','AwPreflight','AwProfile','AwSpb','AwMask','AwIdentity',
                      'AwVolume','AwVolumeUpdate','AwTxField','AwTxUpdate','AwStatus',
                      'AwSpbProfileVolume','AwPairProfile','AwSerialDecode','AwPairSerial',
                      'AwSpbProfileSerial','SpbProfileVolumeTest')], '-o', str(exe)], check=True)
    run_fixture(exe, 'SpbProfileVolumeTest')

    exe = Path(tmp) / 'SpbPairTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AwAcf','AwRegisters',
                      'AwBoard','AwIdentity','AwStatus','AwProbe','AwPairProbe',
                      'AwSpbPair','SpbPairTest')], '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'SpbTargetTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AwAcf','AwRegisters',
                      'AwBoard','AwSpbTarget','SpbTargetTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'SpbResourcesTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/spb-resources'),
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AwAcf','AwRegisters',
                      'AwBoard','AwSpbTarget','AwSpbResources','SpbResourcesTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'AwKsVolumeTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/spb-resources'),
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AwAcf','AwRegisters',
                      'AwBoard','AwVolume','AwVolumeUpdate','AwSpbProfileVolume',
                      'AwSpbTarget','AwSpbResources','AwKsVolume','AwKsVolumeTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'CommonBufferTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AfeFormat','AfeGeometry',
                      'AfePrepare','AfeCommonBuffer','CommonBufferTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'CommonBufferConfigureTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AfeCommonBuffer',
                      'AfeFormat','AfeGeometry','AfePrepare','AfeMapping',
                      'AfeAddress','AfeFormatUpdate','AfeConfigure','ConfigureMapped',
                      'CommonBufferConfigure','CommonBufferConfigureTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'DisableRequestTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    *[str(root/(name+'.c')) for name in
                      ('AfeDisableRequest','DisableRequestTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    # DL1 start next to running capture memifs, the VUL12 capture DMA, and
    # the FM path (CONNSYS I2S, ASRC, interconnect, VUL2 and IRQ14).
    for name, sources in (
        ('StartRequestTest', ('AfeStartRequest', 'AfeIrqCount', 'AfePrepare', 'AfeFormat',
                              'AfeGeometry', 'StartRequestTest')),
        ('AfeCaptureTest', ('AfeCapture', 'AfeGeometry', 'AfeCaptureTest')),
        ('FmPathTest', ('FmPath', 'AfeGeometry', 'FmPathTest'))):
        exe = Path(tmp) / name
        compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        *[str(root/(x+'.c')) for x in sources], '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)

    # Microphone uplink: the stock codec/AFE sequences, the VUL12 memif and
    # IRQ13 trigger, the MTKAIF pin check, its records and attempt marker,
    # and the PMIC client and codec handle driving the firmware broker core
    # over a WACS model.
    silicon = root.parents[1]/'Silicon/MediaTek/MediaTekPkg'
    for name, sources, extra in (
        ('CaptureUplinkTest', ('CaptureUplink', 'CaptureUplinkTest'), []),
        ('CaptureMemifTest', ('CaptureMemif', 'CaptureMemifTest'), []),
        ('CapturePinsTest', ('CapturePins', 'CapturePinsTest'), []),
        ('CaptureRecordTest', ('CapturePins', 'CaptureRecord', 'CaptureRecordTest'),
         ['-fshort-wchar', '-I'+str(root/'Tests/audio-hardware'), '-I'+str(root/'Tests/include')]),
        ('FmRecordTest', ('FmRecord', 'FmRecordTest'),
         ['-fshort-wchar', '-I'+str(root/'Tests/audio-hardware'), '-I'+str(root/'Tests/include')]),
        ('CapturePmicTest', ('CaptureUplink', 'CapturePmicTest'),
         ['-I'+str(root/'Tests/capture-pmic'), '-I'+str(silicon/'Include'),
          str(silicon/'Drivers/MtkUfsPrm/MtkPmicBroker.c')])):
        exe = Path(tmp) / name
        compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', *extra,
                        *[str(root/(x+'.c')) for x in sources], '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)

    # Microphone endpoint: capture/topology miniports and the stream owner with
    # the real uplink, VUL12, memif, service, buffer and ISR code on PortCls,
    # AFE, interrupt-lock and PMIC codec models (open/run/stop/close cycles,
    # close during RUN, concurrent opens, D3, failures, removal).
    capture_objects = []
    for name in ('CaptureUplink', 'CaptureMemif', 'AfeCapture', 'AfeGeometry'):
        obj = Path(tmp)/('capture-'+name+'.o')
        compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I'+str(root/'Tests/include'), '-c', str(root/(name+'.c')),
                        '-o', str(obj)], check=True)
        capture_objects.append(str(obj))
    exe = Path(tmp) / 'AudioCaptureTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveCyclicService', 'WaveCyclicBuffer',
                      'AfeDl1Interrupt', 'CaptureMiniport', 'AnalogJack', 'MicTopology', 'AudioCapture',
                      'AudioCaptureTest')],
                    *capture_objects, '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    # FM endpoint: the same capture miniport with the FM topology and owner,
    # the real FM path, service, buffer and ISR code (IRQ14, unrouted IRQ14,
    # refused notification, start failure per stage, D3, removal), and its
    # diagnostic description at every step.
    fm_objects = []
    for name in ('FmPath',):
        obj = Path(tmp)/('fm-'+name+'.o')
        compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I'+str(root/'Tests/include'), '-c', str(root/(name+'.c')),
                        '-o', str(obj)], check=True)
        fm_objects.append(str(obj))
    exe = Path(tmp) / 'FmCaptureTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('WaveCyclicService', 'WaveCyclicBuffer',
                      'AfeDl1Interrupt', 'CaptureMiniport', 'FmTopology', 'FmCapture',
                      'FmCaptureTest')],
                    *fm_objects, *capture_objects, str(render_diag), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    # Speaker, microphone and FM on one adapter: the real runtime (StreamLock,
    # reclaim worker, render diagnostics, adapter power) with the real
    # microphone and FM owners and the real AFE ISR; all three pins opened,
    # run and closed from separate threads in every order and concurrently,
    # under an IRQ13/IRQ14 storm, across D3/D0, spurious, refused and faulted
    # IRQ14, a stalled PMIC lease, a parked render reclaim and device release;
    # lock graph checked.
    exe = Path(tmp) / 'AudioDuplexTest'
    compile_test(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-pthread',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.cpp')) for name in ('AudioDomainOwner',
                      'AudioServiceSinkOwner', 'AudioExportOwner', 'AudioCyclicStart',
                      'WaveCyclicService', 'WaveCyclicBuffer', 'CaptureMiniport', 'AnalogJack', 'MicTopology',
                      'AudioCapture', 'FmTopology', 'FmCapture', 'AfeDl1Interrupt', 'AudioDuplexTest')],
                    str(render_diag), *fm_objects, *capture_objects, '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    exe = Path(tmp) / 'CommonBufferFillTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I'+str(root/'Tests/include'),
                    *[str(root/(name+'.c')) for name in ('AfeCommonBuffer',
                      'AfeFormat','AfeGeometry','AfePrepare','WavePrepare',
                      'Wave24Convert','PcmRingCopy','Wave24Ring','WaveRing',
                      'CommonBufferFill','CommonBufferFillTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)

    # Hardware bring-up: read-only platform prerequisites, AFE sequences,
    # AW88261 profile/power, and the C kernel services on fake OS edges.
    for name, sources, extra in (
        ('AudioPlatformTest', ('AudioPlatform', 'AudioPlatformTest'), []),
        ('AfeBringupTest', ('AfeBringup', 'AfeBringupTest'), []),
        ('AwStartTest', ('AwStart', 'AwRegisters', 'AwAcf', 'AwStartTest'), []),
        ('AudioHardwareTest', ('AudioAmplifiers', 'AudioPlatformMap', 'AudioDiagnostic', 'AudioRenderDiag',
                               'AudioPlatform', 'AwStart', 'AwRegisters', 'AwAcf',
                               'AudioHardwareTest'),
         ['-fshort-wchar', '-I'+str(root/'Tests/audio-hardware'),
          '-I'+str(root/'Tests/spb-resources'), '-I'+str(root/'Tests/include')])):
        exe = Path(tmp) / name
        compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', *extra,
                        *[str(root/(x+'.c')) for x in sources], '-o', str(exe)], check=True)
        subprocess.run([str(exe)], check=True)

    # Attempt markers of the speaker and the microphone: the bounded retry
    # policy on a model of the Device Parameters key, compiled for the build
    # value build.py derives from the INF.
    spec = importlib.util.spec_from_file_location('mtkaudio_build', root/'build.py')
    build_module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(build_module)
    driver_build = build_module.inf_driver_build(inf)
    fields = [int(x) for x in driver_ver[0].split(',')[1].split('.')]
    assert driver_build == f'{int.from_bytes(bytes(fields), "big"):#010x}u'
    exe = Path(tmp) / 'AudioAttemptTest'
    compile_test(['clang', '-std=c11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-fshort-wchar',
                    '-I'+str(root/'Tests/audio-hardware'), '-I'+str(root/'Tests/include'),
                    '-DMTK_AUDIO_DRIVER_BUILD='+driver_build,
                    *[str(root/(x+'.c')) for x in ('AudioAttempt', 'AudioAttemptTest')],
                    '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
print('Audio host suites passed' + ('; skipped without the stock ACF fixture: ' + ', '.join(skipped) if skipped else ''))
