#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the ARM64 UMDF2 GNSS driver and its emulated tests; never sign, install or open a device.

The engine host (MnlHost.h) comes from engine/ through its build_engine.py
(compile_engine and LIBRARIES) when that directory is present; otherwise
the DLL links EngineAbsent.c and reports the missing engine at run time.
The emulated tests always use MockEngine.c.
"""
import argparse
from pathlib import Path
import contextlib,hashlib,importlib.util,json,os,shutil,subprocess,sys,tempfile,time
R=Path(__file__).resolve().parents[2];W=R/'Windows';T=W/'Toolchain';P=Path(__file__).resolve().parent
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--locked',action='store_true',help=argparse.SUPPRESS)
parser.add_argument('--compile-only',action='store_true')
parser.add_argument('--output-dir',type=Path,
                    help='select a new artifact directory instead of Windows/Build')
args=parser.parse_args()
if args.output_dir and args.output_dir.exists():
 parser.error('output directory must not already exist')
if not args.locked:
 os.execv(R/'Resources/Scripts/with-build-lock',[str(R/'Resources/Scripts/with-build-lock'),'MT6789','Build and verify Windows ARM64 UMDF2 GNSS driver','--',sys.executable,__file__,'--locked',*sys.argv[1:]])
os.chdir(R)
B=((args.output_dir if args.output_dir.is_absolute() else R/args.output_dir)
   if args.output_dir else W/'Build')
B.mkdir(parents=True,exist_ok=args.output_dir is None)
Darwin=sys.platform=='darwin'
Python=Path(sys.executable) if Darwin else R.parent/'.venv/bin/python'
Zig=os.environ.get('MTK_WINDOWS_ZIG')
Linker=[Zig,'lld-link'] if Zig else ['lld-link']
wdk=T/'microsoft.windows.wdk.arm64/c';sdk=T/'microsoft.windows.sdk.cpp/c';sdk_lib=T/'microsoft.windows.sdk.cpp.arm64/c/um/arm64'
crt=next((T/'msvc-crt-headers').rglob('excpt.h')).parent
includes=[sdk/'Include/10.0.26100.0/shared',sdk/'Include/10.0.26100.0/um',sdk/'Include/10.0.26100.0/ucrt',crt,wdk/'Include/wdf/umdf/2.33']
engine_dir=P/'engine'
engine=None
if (engine_dir/'build_engine.py').is_file():
 spec=importlib.util.spec_from_file_location('build_engine',engine_dir/'build_engine.py')
 engine=importlib.util.module_from_spec(spec);spec.loader.exec_module(engine)
engine_sources=sorted(p for p in engine_dir.glob('*') if p.suffix in ('.c','.h','.py')) if engine else []
# DLLs the driver may import: its own (WDF registry flush in advapi32) and the engine's.
allowed_dlls={'kernel32.dll','advapi32.dll','ntdll.dll',*(engine.ALLOWED_DLLS if engine else ())}
allowed_prefixes=tuple(engine.ALLOWED_DLL_PREFIXES) if engine else ()
production=[P/n for n in ('Driver.c','Lower.c','Nmea.c','Runtime.c')]
headers=[P/n for n in ('Nmea.h','Lower.h','Diag.h','MnlHost.h')]
# Order matters: a failing check reports line + 100000 * index.
test_sources=[P/n for n in ('DriverTest.c','MockConn.c','MockEngine.c','NmeaTest.c')]
decoder=R/'Platforms/Teclast/t70proPkg/Tools/decode-gnss-diag.py'
commands=[]
def run(args):
 args=[str(x) for x in args];commands.append(args)
 p=subprocess.run(args,text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
 if p.returncode:print(p.stdout);raise SystemExit(p.returncode)
 if p.stdout:print(p.stdout[-2500:],flush=True)
 return p.stdout
@contextlib.contextmanager
def workdir():
 folder=Path(tempfile.mkdtemp(prefix='gnss-umdf-',dir=B))
 try:yield folder
 finally:
  for attempt in range(8):
   try:shutil.rmtree(folder);break
   except FileNotFoundError:break
   except OSError as e:
    if e.errno not in (39,66) or attempt==7:raise
    time.sleep(.5)
def sha(p):return hashlib.sha256(p.read_bytes()).hexdigest()
NATIVE_BRIDGE='''#include <stdint.h>
#include <stdio.h>
static unsigned Failure,Checks;
#define CHECK(X) do { Checks++; if (!(X) && !Failure) { Failure=__LINE__; fprintf(stderr,"NmeaTest.c:%d: %s\\n",__LINE__,#X); } } while (0)
#include "Nmea.c"
#include "NmeaTest.c"
int main(void) { NmeaTests(); printf("NMEA fixtures: %u checks\\n",Checks); return Failure?1:0; }
'''
with workdir() as d:
 # The NMEA assembler is portable C: run its fixtures natively under the
 # address and undefined-behaviour sanitizers, with the mutation sweep.
 if not args.compile_only:
  bridge=d/'NmeaNative.c';bridge.write_text(NATIVE_BRIDGE);native=d/'nmea-native'
  run(['clang' if Darwin else 'gcc','-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-DGN_NMEA_MUTATE','-fno-omit-frame-pointer',
       '-fsanitize=address,undefined','-fno-sanitize-recover=all','-I'+str(P),bridge,'-o',native])
  run([native])
 overlay=d/'includes.json';overlay.write_text(json.dumps({'version':0,'case-sensitive':False,'roots':[
  {'type':'directory','name':str(folder),'contents':[{'type':'file','name':str(p.relative_to(folder)),'external-contents':str(p)} for p in folder.rglob('*') if p.is_file()]} for folder in includes]}))
 flags=['clang','--driver-mode=cl','--target=arm64-pc-windows-msvc','/nologo','/c','/O2','/GS','/Zl','/W3','/Gy',
  '/D_ARM64_','/DWIN64','/DWINVER=0x0A00','/D_WIN32_WINNT=0x0A00','/DNTDDI_VERSION=0x0A00000C',
  '/DUMDF_USING_NTSTATUS','/DUMDF_VERSION_MAJOR=2','/DUMDF_VERSION_MINOR=33','/DWDF_MAJOR_VERSION=2','/DWDF_MINOR_VERSION=33',
  '/clang:-Wno-invalid-token-paste','/clang:-Wno-nonportable-include-path','/clang:-Wno-ignored-attributes',
  '/clang:-Werror=incompatible-pointer-types','/clang:-Werror=implicit-function-declaration','/clang:-Werror=int-conversion',
  '/clang:-ivfsoverlay','/clang:'+str(overlay),
  '/I'+str(R/'Silicon/MediaTek/MediaTekPkg/Include'),'/I'+str(P),*['/imsvc'+str(p) for p in includes]]
 objects=[]
 for source in production:
  obj=d/(source.stem+'.obj')
  absent=['/DGN_ENGINE_ABSENT=1'] if source.name=='Driver.c' and not engine else []
  run([*flags,*absent,'/Tc'+str(source),'/Fo'+str(obj)])
  objects.append(obj)
 if engine:
  (d/'engine').mkdir()
  objects+=engine.compile_engine(run,flags,d/'engine')
 else:
  obj=d/'EngineAbsent.obj';run([*flags,'/Tc'+str(P/'EngineAbsent.c'),'/Fo'+str(obj)]);objects.append(obj)
 if args.compile_only:
  print('GNSS UMDF2 production sources compiled with the actual ARM64 WDK headers'+
        ('; engine host from engine/' if engine else '; engine host absent (EngineAbsent.c)'))
  raise SystemExit(0)
 dll=B/'MtkGnss.dll'
 run([*Linker,'/nologo','/threads:6','/dll','/machine:arm64','/subsystem:windows,10.00','/entry:GnDllMain','/nodefaultlib','/opt:ref','/Brepro','/dynamicbase','/nxcompat','/noimplib','/out:'+str(dll),*objects,
  wdk/'Lib/wdf/umdf/ARM64/2.33/WdfDriverStubUm.lib',sdk_lib/'kernel32.Lib',sdk_lib/'AdvAPI32.Lib',sdk_lib/'ntdll.lib',sdk_lib/'BufferOverflowU.lib',
  *[sdk_lib/name for name in (engine.LIBRARIES if engine else ())],T/'microsoft.windows.sdk.cpp.arm64/c/ucrt/arm64/ucrt.lib'])
 info=run(['xcrun','llvm-objdump','--file-headers','--private-headers',dll] if Darwin else ['llvm-readobj','--file-headers','--coff-imports','--coff-exports',dll])
 assert ('file format coff-arm64' in info if Darwin else 'IMAGE_FILE_MACHINE_ARM64' in info) and 'DLL' in info and 'FxDriverEntryUm' in info
 assert 'ntoskrnl' not in info.lower() and 'wdfldr.sys' not in info.lower()
 dlls=sorted({l.split(':',1)[1].strip().lower() for l in info.splitlines()
              if l.strip().startswith(('Name:','DLL Name:')) and l.strip().lower().endswith('.dll')})
 unexpected=[n for n in dlls if n not in allowed_dlls and not n.startswith(allowed_prefixes)]
 assert dlls and not unexpected,('unexpected DLL imports',unexpected)
 print('MtkGnss.dll imports from '+', '.join(dlls))
 # One translation unit: the production Nmea.c, Lower.c and Driver.c with the
 # WDF, CONN supplier and engine mocks; no imports.
 test=B/'MtkGnssDriverTests.exe';testobj=d/'DriverTest.obj'
 run([*flags,'/GS-','/Tc'+str(P/'DriverTest.c'),'/Fo'+str(testobj)])
 run([*Linker,'/nologo','/threads:6','/machine:arm64','/subsystem:native','/entry:TestMain','/nodefaultlib','/opt:ref',
  '/export:MtkGnssAssertionCount,DATA','/export:MtkGnssDiagCapture,DATA','/noimplib','/out:'+str(test),testobj])
 report_path=B/'MtkGnss-driver-tests.json'
 run([Python,W/'test-request.py',test,'--test-name','MtkGnss','--report',report_path,
  *[a for s in production[:3] for a in ('--production-source',s)],*[a for s in test_sources for a in ('--test-source',s)]])
 capture=json.loads(report_path.read_text())['diag_capture_hex']
 run([sys.executable,P/'DiagDecodeTest.py',decoder,capture])
 run([sys.executable,P/'stage-gnss-package-test.py'])
 (B/'MtkGnss.inf').write_bytes((P/'MtkGnss.inf').read_bytes())
 sources=production+headers+test_sources+[P/n for n in ('EngineAbsent.c','MtkGnss.inf','build.py','DiagDecodeTest.py','stage-gnss-package.py','stage-gnss-package-test.py')]+engine_sources+[W/'test-request.py',decoder]
 sources=list(dict.fromkeys(sources))
 report={'status':'passed','state':'ARM64 UMDF2 DLL built; emulated provider, decoder and staging tests passed; unsigned and not installed',
  'engine_host':'engine/ sources' if engine else 'absent (EngineAbsent.c)','imports':dlls,
  'umdf':'2.33','source_sha256':{str(p.relative_to(R)):sha(p) for p in sources},
  'artifacts':{p.name:{'path':str(p),'bytes':p.stat().st_size,'sha256':sha(p)} for p in (dll,test,B/'MtkGnss.inf')},
  'commands':commands,'production_PE_headers_and_imports':info,
  'native_sanitized':'NmeaTest.c with Nmea.c under '+('clang' if Darwin else 'gcc')+' ASan and UBSan, mutation sweep',
  'scope':'NMEA assembly, CONN radio client and GNSS DDI provider under WDF, supplier and engine mocks; no Windows load, engine image, hardware or RF',
  'OS_runtime_executed':False,'device_access':False}
 (B/'mtkgnss-verification.json').write_text(json.dumps(report,indent=2)+'\n')
 print('GNSS UMDF2 DLL built; ARM64 provider, decoder and staging tests passed; nothing installed or opened')
