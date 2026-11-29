#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the installable Mali GPU driver packages (unsigned) into OUTPUT:

  MtkMali/       MtkMali.inf + MtkMaliMiniport.sys   render-only WDDM miniport, ACPI\\HANA678E
  MtkMaliBoard/  MtkMaliBoard.inf + MtkMaliBoard.sys extension INF, GPU0 lower filter
  MtkMaliSoc/    MtkMaliSoc.inf + MtkMaliBoard.sys   MFG/PMIC owner, ACPI\\HANA678F

Catalogs come later from Sign-TestDrivers.ps1. --test also runs the native
ASan/UBSan cores and every ARM64 PE unit test (Unicorn) of the kernel code.
Windows/MtkMali/build.py remains the full verification run; it additionally
needs analysis/ stock and shader evidence that this packaging step does not.
Usage: package.py OUTPUT [--test]   (normally via Windows/build.py --mali)
"""
from pathlib import Path
import configparser,json,os,shutil,subprocess,sys,tempfile
P=Path(__file__).resolve().parent;R=P.parents[1]
args=[a for a in sys.argv[1:] if not a.startswith('--')]
if len(args)!=1:raise SystemExit(__doc__)
B=Path(args[0]).resolve();B.mkdir(parents=True,exist_ok=True)
Darwin=sys.platform=='darwin'
Zig=os.environ.get('T70_MALI_ZIG')
LD=[Zig,'lld-link'] if Zig else ['lld-link'];LIB=[Zig,'lib'] if Zig else ['llvm-lib']
T=R/'Windows/Toolchain';WDK=T/'microsoft.windows.wdk.arm64/c';SDK=T/'microsoft.windows.sdk.cpp/c'
V=Path(sys.executable)
includes=[WDK/'Include/10.0.26100.0/km',WDK/'Include/10.0.26100.0/shared',
 WDK/'Include/10.0.26100.0/um',SDK/'Include/10.0.26100.0/shared',SDK/'Include/10.0.26100.0/ucrt',SDK/'Include/10.0.26100.0/um',
 next((T/'msvc-crt-headers').rglob('excpt.h')).parent,R/'Silicon/MediaTek/MediaTekPkg/Include']
def run(argv):
 r=subprocess.run([str(x) for x in argv],text=True,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
 if r.returncode:print(r.stdout);raise SystemExit('failed: '+' '.join(str(x) for x in argv[:2])+' ... '+str(argv[-1]))
 return r.stdout.strip()
KERNEL=('MaliJm','Wddm','Memory','Execution','Ddi','Worker','Commands','Prepare','Allocation','Vm','Residency',
 'Runtime','Mfg','Miniport','Board','Soc','Host','Interfaces','PmicPrm')
with tempfile.TemporaryDirectory(prefix='mali-package-') as tmp:
 tmp=Path(tmp)
 overlay=tmp/'wdk-overlay.json'
 roots=[{'type':'directory','name':str(d),'contents':[{'type':'file','name':str(f.relative_to(d)),'external-contents':str(f)}
  for f in d.rglob('*') if f.is_file()]} for d in includes]
 overlay.write_text(json.dumps({'version':0,'case-sensitive':False,'roots':roots}))
 flags=['clang','--target=aarch64-pc-windows-msvc','-c','-Xclang','-fms-kernel','-fms-extensions',
  '-fms-compatibility','-O2','-fstack-usage','-fstack-protector-strong','-mno-red-zone',
  '-D_ARM64_','-DWIN64','-DWINVER=0x0A00','-D_WIN32_WINNT=0x0A00',
  '-Wno-invalid-token-paste','-Wno-nonportable-include-path','-Wno-ignored-attributes',
  '-Werror=incompatible-pointer-types','-ivfsoverlay',str(overlay)]
 for d in includes:flags+=['-isystem',str(d)]
 objects=[]
 for name in KERNEL:
  obj=tmp/(name+'.obj');out=run([*flags,P/(name+'.c'),'-o',obj])
  if out:print(out)
  objects.append(obj)
 gauge=tmp/'MtkGaugeCore.obj';run([*flags,R/'Silicon/MediaTek/MediaTekPkg/Library/StockPowerCoreLib/MtkGaugeCore.c','-o',gauge])
 objects.append(gauge)
 frames={}
 for obj in objects:
  su=obj.with_suffix('.su')
  if su.exists():
   for line in su.read_text().splitlines():
    f,s,k=line.rsplit('\t',2);frames[obj.stem+':'+f.rsplit(':',1)[-1]]=(int(s),k)
 bad={k:v for k,v in frames.items() if v[0]>2048 or v[1]!='static'}
 if bad:raise SystemExit('kernel frame above the fixed 2 KiB limit: '+str(bad))
 lib=tmp/'MtkMaliCore.lib';run([*LIB,'/nologo','/machine:arm64','/out:'+str(lib),*objects])
 km=WDK/'Lib/10.0.26100.0/km/ARM64'
 entry=tmp/'HostEntry.obj';run([*flags,P/'HostEntry.c','-o',entry])
 common=['/nologo','/driver:wdm','/release','/machine:arm64','/subsystem:native,10.00','/entry:GsDriverEntry',
  '/nodefaultlib','/dynamicbase','/nxcompat','/tsaware:no','/osversion:10.0','/Brepro']
 board=tmp/'MtkMaliBoard.sys';miniport=tmp/'MtkMaliMiniport.sys'
 run([*LD,*common,'/out:'+str(board),entry,lib,km/'ntoskrnl.lib',km/'hal.lib',km/'libcntpr.lib',km/'bufferoverflowfastfailk.lib'])
 run([*LD,*common,'/out:'+str(miniport),lib,km/'displib.lib',km/'ntoskrnl.lib',km/'hal.lib',km/'libcntpr.lib',km/'bufferoverflowfastfailk.lib'])
 for image in (board,miniport):
  data=image.read_bytes();pe=int.from_bytes(data[0x3c:0x40],'little')
  assert data[:2]==b'MZ' and data[pe:pe+4]==b'PE\0\0' and int.from_bytes(data[pe+4:pe+6],'little')==0xaa64
  characteristics=int.from_bytes(data[pe+24+70:pe+24+72],'little')
  assert characteristics&0x2000,'WDM driver flag missing: '+image.name
 packages={'MtkMali':('MtkMali.inf',[miniport],r'ACPI\HANA678E'),
           'MtkMaliBoard':('MtkMaliBoard.inf',[board],r'ACPI\HANA678E'),
           'MtkMaliSoc':('MtkMaliSoc.inf',[board],r'ACPI\HANA678F')}
 for folder,(inf,images,hwid) in packages.items():
  text=(P/inf).read_text()
  ini=configparser.ConfigParser(interpolation=None,allow_no_value=True,delimiters=('=',),strict=False);ini.optionxform=str
  ini.read_string(text)
  assert ini['Version']['DriverVer'].startswith('11/26/2026,') and hwid in text,inf
  for image in images:assert image.name in ini['SourceDisksFiles'],inf+' does not list '+image.name
  target=B/folder
  if target.exists():shutil.rmtree(target)
  target.mkdir()
  shutil.copyfile(P/inf,target/inf)
  for image in images:shutil.copyfile(image,target/image.name)
  print(f'{folder}: {inf} + '+', '.join(f'{i.name} ({(target/i.name).stat().st_size} bytes)' for i in images))
 if '--test' in sys.argv:
  cc='clang' if Darwin else 'gcc'
  for name,srcs,defs in (('MaliJmTests',['MaliJm.c','CoreTests.c'],[]),('MaliExecutionTests',['MaliJm.c','Execution.c','ExecutionTests.c'],[]),
    ('MaliCommandsTests',['Commands.c','CommandsTests.c'],['-DMALI_COMMAND_TEST_NATIVE']),('MaliMfgTests',['Mfg.c','MfgTests.c'],['-DMALI_MFG_TEST_NATIVE'])):
   exe=tmp/name
   run([cc,'-std=c11','-O1','-g','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-fno-sanitize-recover=all',*defs,*[P/s for s in srcs],'-o',exe])
   print(run([exe]))
  test_flags=[*flags,'-fno-stack-protector','-mstack-probe-size=65536','-D_NTOSKRNL_','-DNTKERNELAPI=']
  shared=[]
  for name in ('MaliJm','Wddm','Execution','Commands','Mfg','Interfaces','TestRuntime'):
   obj=tmp/(name+'-test.obj');run([*test_flags,P/(name+'.c'),'-o',obj]);shared.append(obj)
  cases=[(n,[]) for n in ('Wddm','Memory','Execution','Ddi','Commands','Prepare','Allocation','Vm','Residency','Adapter',
   'Runtime','Mfg','Miniport','Board','Host','Soc','PmicPrm')]
  cases+=[(n,['-DNT_PROCESSOR_GROUPS=1']) for n in ('Ddi','Board','Host','Soc')]
  for name,defs in cases:
   tag=name+('Groups' if defs else '')
   obj=tmp/(tag+'Tests.obj');run([*test_flags,*defs,P/(name+'Tests.c'),'-o',obj])
   exe=tmp/('Mali'+tag+'Tests.exe');counter='MtkMali'+name+'AssertionCount'
   run([*LD,'/nologo','/noimplib','/machine:arm64','/subsystem:native','/entry:TestMain','/nodefaultlib',
    '/opt:ref','/export:'+counter+',DATA','/out:'+str(exe),*shared,obj])
   print(run([V,P/'test-wdk.py',exe,counter]))
print('Mali packages written to '+str(B)+' (unsigned; catalogs come from the signing step)')
