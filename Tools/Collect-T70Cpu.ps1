# SPDX-License-Identifier: BSD-2-Clause-Patent
# Read-only T70 CPU sample. Windows PowerShell 5.1, native ARM64.
[CmdletBinding()]
param([ValidateRange(0,2147483647)][int]$ProcessId=0, [ValidateRange(2,60)][int]$Seconds=12, [switch]$Relaunched)
$ErrorActionPreference='Stop'
if (-not ('T70CpuView' -as [type])) {
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Runtime.InteropServices;

public static class T70CpuView {
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetSystemCpuSetInformation([Out] byte[] data, uint length, out uint needed, IntPtr process, uint flags);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool GetProcessDefaultCpuSets(IntPtr process, [Out] uint[] sets, uint count, out uint needed);
    [DllImport("kernel32.dll")]
    static extern bool GetProcessAffinityMask(IntPtr process, out UIntPtr processMask, out UIntPtr systemMask);
    [DllImport("kernel32.dll")]
    static extern bool GetProcessInformation(IntPtr process, int type, [In,Out] uint[] data, uint size);
    [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(uint access, bool inherit, uint id);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll")] static extern bool GetSystemPowerStatus([Out] byte[] status);
    [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
    [DllImport("powrprof.dll")] static extern uint PowerGetActiveScheme(IntPtr root, out IntPtr scheme);
    [DllImport("powrprof.dll")] static extern uint PowerReadACValueIndex(IntPtr root, ref Guid scheme, ref Guid group, ref Guid id, out uint value);
    [DllImport("powrprof.dll")] static extern uint PowerReadDCValueIndex(IntPtr root, ref Guid scheme, ref Guid group, ref Guid id, out uint value);
    [DllImport("kernel32.dll")] static extern IntPtr LocalFree(IntPtr memory);

    // Read-only CPFM and NTC0 samples, without retaining a device across D0 changes.
    [DllImport("cfgmgr32.dll", CharSet=CharSet.Unicode, ExactSpelling=true)]
    static extern uint CM_Get_Device_Interface_List_SizeW(out uint size, ref Guid cls, string instance, uint flags);
    [DllImport("cfgmgr32.dll", CharSet=CharSet.Unicode, ExactSpelling=true)]
    static extern uint CM_Get_Device_Interface_ListW(ref Guid cls, string instance, [Out] char[] paths, uint size, uint flags);
    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, ExactSpelling=true, SetLastError=true)]
    static extern Microsoft.Win32.SafeHandles.SafeFileHandle CreateFileW(string path, uint access, uint share, IntPtr sec, uint create, uint attrs, IntPtr template);
    [DllImport("kernel32.dll", SetLastError=true)]
    static extern bool DeviceIoControl(Microsoft.Win32.SafeHandles.SafeFileHandle device, uint code, [In] byte[] input, uint inputSize, [Out] byte[] output, uint bytes, out uint used, IntPtr overlapped);
    static Microsoft.Win32.SafeHandles.SafeFileHandle OpenSampleDevice(Guid cls) {
        uint size;
        if (CM_Get_Device_Interface_List_SizeW(out size, ref cls, null, 0)!=0 || size<2 || size>32768) return null;
        char[] paths=new char[size];
        if (CM_Get_Device_Interface_ListW(ref cls, null, paths, size, 0)!=0) return null;
        string[] ids=new string(paths).Split(new char[]{'\0'}, StringSplitOptions.RemoveEmptyEntries);
        if (ids.Length!=1) return null;
        return CreateFileW(ids[0],0x80000000,3,IntPtr.Zero,3,0,IntPtr.Zero);
    }
    public static byte[] Controller() {
        using (var handle=OpenSampleDevice(new Guid("da65500a-83a6-40ef-8d97-857214637099"))) {
            if (handle==null || handle.IsInvalid) return null;
            uint used;
            byte[] data=new byte[168];
            if (!DeviceIoControl(handle,0x226280,null,0,data,(uint)data.Length,out used,IntPtr.Zero) || used!=data.Length) return null;
            return data;
        }
    }

    // MtkThermal/ThermalIo.h: channel zero means ap_ntc for READ_NTC and
    // the hottest LVTS site for READ_SOC_TEMP. Each can fail independently.
    public static string FormatTemperature(byte[] data, bool soc) {
        if (data==null || data.Length!=12) return "?";
        uint raw=BitConverter.ToUInt32(data,0);
        int milli=BitConverter.ToInt32(data,4);
        if ((soc ? raw==0 || raw>0xffff : raw>0xfff) || milli < -40000 || milli > 125000 ||
            BitConverter.ToUInt32(data,8)!=(uint)((milli+273150+50)/100)) return "?";
        return (milli/1000.0).ToString("F3",System.Globalization.CultureInfo.InvariantCulture);
    }
    static string ReadTemperature(Microsoft.Win32.SafeHandles.SafeFileHandle handle, bool soc) {
        if (handle==null || handle.IsInvalid) return "?";
        byte[] channel=new byte[4], data=new byte[12];
        uint used;
        if (!DeviceIoControl(handle,soc ? 0x226004u : 0x226000u,channel,4,data,12,out used,IntPtr.Zero) ||
            used!=data.Length) return "?";
        return FormatTemperature(data,soc);
    }
    public static readonly Guid ThermalInterface = new Guid("c5e8b4ee-ea13-456d-b2d7-7e314f0b3e56");
    public static string Temperatures() {
        using (var handle=OpenSampleDevice(ThermalInterface)) {
            return "THERMAL SKN0_C="+ReadTemperature(handle,false)+" SOC0_C="+ReadTemperature(handle,true);
        }
    }
    public static string[] FormatController(byte[] data) {
        if (data==null || data.Length!=168 || BitConverter.ToUInt32(data,0)!=2 || BitConverter.ToUInt32(data,4)>3)
            return new string[] { "CPFM live sample unavailable" };
        string[] text=new string[4];
        uint[] min=new uint[8], wanted=new uint[8], cap=new uint[8];
        for (int uid=0;uid<8;uid++) {
            min[uid]=BitConverter.ToUInt32(data,72+12*uid);
            wanted[uid]=BitConverter.ToUInt32(data,76+12*uid);
            cap[uid]=BitConverter.ToUInt32(data,80+12*uid);
        }
        for (int i=0;i<2;i++) {
            int p=8+i*32, first=i==0?0:6, last=i==0?6:8;
            uint[] values=new uint[8];
            Buffer.BlockCopy(data,p,values,0,32);
            bool live=(BitConverter.ToUInt32(data,4)&(1U<<i))!=0;
            string target=(live && values[4]!=0) ? values[4].ToString() : "?";
            string actual=(live && values[5]!=0) ? values[5].ToString() : "?";
            text[i]=String.Format("CPFM domain={0} LP={1} requests={2} min={3} desired={4} max={5} targetKHz={6} selectedKHz={7} highest={8} lowest={9}",
                                 i,i==0 ? "0-5" : "6-7",values[0],values[1],values[2],values[3],target,actual,values[6],values[7]);
            string windows="CPFM windows domain="+i;
            for (int uid=first;uid<last;uid++)
                windows+=String.Format(" cpu{0}={1}/{2}/{3}",uid,min[uid],wanted[uid],cap[uid]);
            text[i+2]=windows;
        }
        return text;
    }

    public static uint ForegroundId() {
        uint id;
        return GetWindowThreadProcessId(GetForegroundWindow(),out id)==0 ? 0 : id;
    }
    public static string Power() {
        byte[] status = new byte[12];
        return GetSystemPowerStatus(status) ? "AC="+status[0]+" saver="+status[3] : "power unavailable";
    }
    public static string Setting(string id) {
        IntPtr p;
        if (PowerGetActiveScheme(IntPtr.Zero,out p)!=0) return "unavailable";
        try {
            Guid scheme = (Guid)Marshal.PtrToStructure(p,typeof(Guid));
            Guid group = new Guid("54533251-82be-4824-96c1-47b60b740d00");
            Guid setting = new Guid(id);
            uint ac,dc;
            uint a = PowerReadACValueIndex(IntPtr.Zero,ref scheme,ref group,ref setting,out ac);
            uint d = PowerReadDCValueIndex(IntPtr.Zero,ref scheme,ref group,ref setting,out dc);
            return "AC="+(a==0 ? ac.ToString() : "?")+" DC="+(d==0 ? dc.ToString() : "?");
        } finally { LocalFree(p); }
    }
    // Keep slow or absent Windows performance providers off the CPFM/NTC
    // sampling path. A single PDH query covers all processor instances.
    public sealed class Perf : IDisposable {
        [StructLayout(LayoutKind.Explicit, Size=16)]
        struct Formatted {
            [FieldOffset(0)] public uint Status;
            [FieldOffset(8)] public double Value;
        }
        [DllImport("pdh.dll", CharSet=CharSet.Unicode, ExactSpelling=true)]
        static extern uint PdhOpenQueryW(string source, UIntPtr context, out IntPtr query);
        [DllImport("pdh.dll", CharSet=CharSet.Unicode, ExactSpelling=true)]
        static extern uint PdhAddEnglishCounterW(IntPtr query, string path, UIntPtr context, out IntPtr counter);
        [DllImport("pdh.dll")] static extern uint PdhCollectQueryData(IntPtr query);
        [DllImport("pdh.dll")] static extern uint PdhCloseQuery(IntPtr query);
        [DllImport("pdh.dll")] static extern uint PdhGetFormattedCounterValue(IntPtr counter, uint format, IntPtr type, out Formatted data);

        public sealed class Frame {
            public DateTime Utc;
            public Dictionary<string,double?[]> Samples=new Dictionary<string,double?[]>();
        }
        static readonly string[] Names = {"% Processor Time", "% Processor Utility",
            "Processor Frequency", "% Performance Limit", "Interrupts/sec", "% Interrupt Time", "% DPC Time"};
        readonly object sync=new object();
        readonly System.Threading.Thread worker;
        Frame pending;
        volatile bool stop;
        public Perf() {
            worker=new System.Threading.Thread(Collect);
            worker.IsBackground=true;
            worker.Start();
        }
        public static double? Value(uint status, uint dataStatus, double n) {
            // PDH_CSTATUS_VALID_DATA or PDH_CSTATUS_NEW_DATA
            if (status!=0 || dataStatus>1 || Double.IsNaN(n) || Double.IsInfinity(n) || n<0) return null;
            return Math.Round(n,2);
        }
        static double? Read(IntPtr handle) {
            if (handle==IntPtr.Zero) return null;
            Formatted value;
            uint rc=PdhGetFormattedCounterValue(handle,0x8200,IntPtr.Zero,out value); // DOUBLE | NOCAP100
            return Value(rc,value.Status,value.Value);
        }
        void Collect() {
            IntPtr query=IntPtr.Zero;
            try {
                if (PdhOpenQueryW(null,UIntPtr.Zero,out query)!=0) return;
                var counters=new Dictionary<string,IntPtr[]>();
                foreach (var cpu in Snapshot()) {
                    string id=cpu.Group+","+cpu.Index;
                    var row=new IntPtr[Names.Length];
                    for(int i=0;i<row.Length && !stop;i++) {
                        string path=@"\Processor Information("+id+@")\"+Names[i];
                        if (PdhAddEnglishCounterW(query,path,UIntPtr.Zero,out row[i])!=0) row[i]=IntPtr.Zero;
                    }
                    counters[id]=row;
                }
                // Rate counters need a baseline before they have a value.
                if (stop || PdhCollectQueryData(query)!=0) return;
                while (!stop) {
                    lock(sync) {
                        if (stop) break;
                        System.Threading.Monitor.Wait(sync,950);
                    }
                    if (stop || PdhCollectQueryData(query)!=0) break;
                    var frame=new Frame { Utc=DateTime.UtcNow };
                    foreach (var pair in counters)
                        frame.Samples[pair.Key]=Array.ConvertAll<IntPtr,double?>(pair.Value,Read);
                    lock(sync) pending=frame;
                }
            } catch (Exception) {
                // The driver samples remain available when PDH is unavailable.
            } finally {
                if (query!=IntPtr.Zero) PdhCloseQuery(query);
            }
        }
        public Frame Take() {
            lock(sync) {
                var frame=pending;
                pending=null;
                return frame;
            }
        }
        public void Dispose() {
            lock(sync) {
                stop=true;
                System.Threading.Monitor.Pulse(sync);
            }
            worker.Join(250);
        }
    }

    public class Cpu {
        public uint Id;
        public int Group, Index, Core, Efficiency, Parked, Allocated;
    }
    // winnt.h SYSTEM_CPU_SET_INFORMATION. Size includes future extensions.
    public static Cpu[] Decode(byte[] data, int used) {
        if (used<0 || used>data.Length) throw new ArgumentException("Invalid CPU set length");
        var list = new List<Cpu>();
        for (int pos=0; pos<used;) {
            if (used-pos<8) throw new ArgumentException("Truncated CPU set header");
            int n = BitConverter.ToInt32(data,pos);
            if (n<8 || n>used-pos) throw new ArgumentException("Invalid CPU set size");
            if (BitConverter.ToInt32(data,pos+4)==0) {
                if (n<32) throw new ArgumentException("Truncated CPU set");
                list.Add(new Cpu {Id=BitConverter.ToUInt32(data,pos+8),
                    Group=BitConverter.ToUInt16(data,pos+12),Index=data[pos+14],Core=data[pos+15],
                    Efficiency=data[pos+18],Parked=data[pos+19]&1,Allocated=(data[pos+19]>>1)&1});
            }
            pos+=n;
        }
        return list.ToArray();
    }
    public static Cpu[] Snapshot() {
        uint size;
        GetSystemCpuSetInformation(null,0,out size,IntPtr.Zero,0);
        if (size==0 || size>1048576) throw new Win32Exception(Marshal.GetLastWin32Error());
        byte[] data = new byte[size];
        if (!GetSystemCpuSetInformation(data,size,out size,IntPtr.Zero,0)) throw new Win32Exception(Marshal.GetLastWin32Error());
        return Decode(data,(int)size);
    }
    public static string TaskInfo(uint id) {
        IntPtr p = OpenProcess(0x1000,false,id); // PROCESS_QUERY_LIMITED_INFORMATION
        if (p==IntPtr.Zero) return "target unavailable";
        try {
            UIntPtr mask,all;
            string text = GetProcessAffinityMask(p,out mask,out all)
                ? String.Format("affinity=0x{0:X} system=0x{1:X}",mask.ToUInt64(),all.ToUInt64()) : "affinity=?";
            uint[] ids = new uint[64];
            uint used;
            if (GetProcessDefaultCpuSets(p,ids,(uint)ids.Length,out used) && used<=ids.Length) {
                Array.Resize(ref ids,(int)used);
                text+=" defaultCpuSets="+(used==0 ? "unrestricted" : String.Join(",",ids));
            } else text+=" defaultCpuSets=?";
            uint[] qos = {1,0,0}; // PROCESS_POWER_THROTTLING_STATE
            if (GetProcessInformation(p,4,qos,12))
                text+=" executionSpeed="+((qos[1]&1)==0 ? "managed" : (qos[2]&1)!=0 ? "EcoQoS" : "high");
            return text;
        } finally { CloseHandle(p); }
    }
}
'@
}
function Format-T70Dvfs([byte[]]$Bytes) {
    if (!$Bytes -or $Bytes.Length -ne 40) { return 'DvfsRecord unavailable' }
    foreach ($cluster in 0,1) {
        $i=8+$cluster*16
        'D0 domain={0} status=0x{1:X8} state=0x{2:X} opps={3} tableMaxMHz={4}' -f $cluster,
            [BitConverter]::ToUInt32($Bytes,$i),[BitConverter]::ToUInt32($Bytes,$i+4),
            [BitConverter]::ToUInt32($Bytes,$i+8),[BitConverter]::ToUInt32($Bytes,$i+12)
    }
}
function Get-T70CpuSample {
    param($Frame=$null, $Processors=[T70CpuView]::Snapshot())
    foreach ($cpu in $Processors) {
        $key='{0},{1}' -f $cpu.Group,$cpu.Index
        $v=[object[]]::new(7)
        if ($null -ne $Frame -and $Frame.Samples.ContainsKey($key)) {
            $v=$Frame.Samples[$key]
        }
        [pscustomobject]@{Processor=$key; SetId=$cpu.Id; Core=$cpu.Core; Class=$cpu.Efficiency;
            Parked=$cpu.Parked; Allocated=$cpu.Allocated; Busy=$v[0]; Utility=$v[1];
            ReportedMHz=$v[2]; Limit=$v[3]; InterruptsSec=$v[4]; InterruptPct=$v[5]; DpcPct=$v[6]}
    }
}
function Format-T70CpuSample($Cpu) {
    $fields=foreach($property in 'Busy','Utility','ReportedMHz','Limit','InterruptsSec','InterruptPct','DpcPct') {
        if ($null -eq $Cpu.$property) { '?' }
        else { ([double]$Cpu.$property).ToString('0.##',[Globalization.CultureInfo]::InvariantCulture) }
    }
    'LP={0} set={1} core={2} class={3} parked={4} allocated={5} busy={6} utility={7} reportedMHz={8} limit={9} interruptsSec={10} interruptPct={11} dpcPct={12}' -f
        $Cpu.Processor,$Cpu.SetId,$Cpu.Core,$Cpu.Class,$Cpu.Parked,$Cpu.Allocated,
        $fields[0],$fields[1],$fields[2],$fields[3],$fields[4],$fields[5],$fields[6]
}
if ($MyInvocation.InvocationName -eq '.') { return }
# The CPFM device ACL grants read access to administrators. Keep this
# adjustment local to the collector so a standalone copy also works.
$who=[Security.Principal.WindowsIdentity]::GetCurrent()
try { $admin=([Security.Principal.WindowsPrincipal]$who).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator) }
finally { $who.Dispose() }
if (!$admin) {
    $exe=Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
    if (Test-Path "$env:SystemRoot\Sysnative\WindowsPowerShell\v1.0\powershell.exe") {
        $exe=Join-Path $env:SystemRoot 'Sysnative\WindowsPowerShell\v1.0\powershell.exe'
    }
    $line='-NoProfile -NonInteractive -ExecutionPolicy Bypass -File "{0}" -ProcessId {1} -Seconds {2} -Relaunched' -f $PSCommandPath,$ProcessId,$Seconds
    if ($Relaunched) { throw 'Administrator access was not granted.' }
    $result=Start-Process -FilePath $exe -Verb RunAs -ArgumentList $line -Wait -PassThru
    exit $result.ExitCode
}
$settings=[ordered]@{
    SCHEDPOLICY='93b8b6dc-0698-4d1c-9ee4-0644e900c85d'
    SHORTSCHEDPOLICY='bae08b81-2d5e-4688-ad6a-13243356654b'
    HETEROPOLICY='7f2f5cfa-f10c-4823-b5e1-e93ae85f46b5'
    CPMAXCORES='ea062031-0e34-4ff1-9b6d-eb1059334028'
    CPMAXCORES1='ea062031-0e34-4ff1-9b6d-eb1059334029'
    CPMINCORES='0cc5b647-c1df-4637-891a-dec35c318583'
    CPMINCORES1='0cc5b647-c1df-4637-891a-dec35c318584'
    PROCTHROTTLEMIN='893dee8e-2bef-41e0-89c6-b55d0929964c'
    PROCTHROTTLEMIN1='893dee8e-2bef-41e0-89c6-b55d0929964d'
    PERFINCTHRESHOLD='06cadf0e-64ed-448a-8927-ce7bf90eb35d'
    PERFINCTHRESHOLD1='06cadf0e-64ed-448a-8927-ce7bf90eb35e'
    LATENCYHINTUNPARK1='616cdaa5-695e-4545-97ad-97dc2d1bdd89'
    PROCTHROTTLEMAX='bc5038f7-23e0-4960-96da-33abaf5935ec'
    PROCTHROTTLEMAX1='bc5038f7-23e0-4960-96da-33abaf5935ed'
    PERFEPP='36687f9e-e3a5-4dbf-b1dc-15eb381c6863'
    PERFEPP1='36687f9e-e3a5-4dbf-b1dc-15eb381c6864'
}
$lines = New-Object 'System.Collections.Generic.List[string]'
$lines.Add('T70 UTC. CPFM selectedKHz is the controller selection. reportedMHz and activity come from the timestamped PDH sample.')
$lines.Add([T70CpuView]::Power())
foreach ($entry in $settings.GetEnumerator()) {
    $lines.Add($entry.Key+' '+[T70CpuView]::Setting($entry.Value))
}
$record=Get-ItemProperty -LiteralPath 'HKLM:\SYSTEM\CurrentControlSet\Services\MtkCpu\Parameters' -Name DvfsRecord -ErrorAction SilentlyContinue
foreach ($row in (Format-T70Dvfs $record.DvfsRecord)) { $lines.Add($row) }
$rows=New-Object 'System.Collections.Generic.List[object]'
$perf=[T70CpuView+Perf]::new()
try {
    if (!$ProcessId) {
        Write-Host 'Switch to the busy application within 5 seconds. Only numeric CPU and temperature data will be logged.'
        Start-Sleep -Seconds 5
        $ProcessId=[T70CpuView]::ForegroundId()
    }
    if ($ProcessId) { $lines.Add("Target PID $ProcessId "+[T70CpuView]::TaskInfo($ProcessId)) }
    Write-Host "Sampling CPU activity for $Seconds seconds."
    $clock=[Diagnostics.Stopwatch]::StartNew()
    $tick=0
    do {
        $time=[DateTime]::UtcNow.ToString('o')
        $processors=[T70CpuView]::Snapshot()
        try {
            $snapshot=[T70CpuView]::Controller()
            foreach ($row in [T70CpuView]::FormatController($snapshot)) { $lines.Add("$time $row") }
        } catch { $lines.Add("$time CPFM read unavailable") }
        try { $lines.Add("$time "+[T70CpuView]::Temperatures()) }
        catch { $lines.Add("$time THERMAL SKN0_C=? SOC0_C=?") }
        $frame=$perf.Take()
        if ($null -ne $frame) { $lines.Add("$time PDH utc="+$frame.Utc.ToString('o')) }
        else { $lines.Add("$time PDH unavailable") }
        foreach ($cpu in (Get-T70CpuSample -Frame $frame -Processors $processors)) {
            $rows.Add($cpu)
            $lines.Add("$time "+(Format-T70CpuSample $cpu))
        }
        # Use the sampling clock. Never replay missed ticks in a burst.
        $tick=[Math]::Max($tick+1,1+[int][Math]::Floor($clock.Elapsed.TotalSeconds))
        $delay=[int](1000*[Math]::Min($tick,$Seconds)-$clock.ElapsedMilliseconds)
        if ($delay -gt 0) { Start-Sleep -Milliseconds $delay }
    } while ($tick -lt $Seconds -and $clock.Elapsed.TotalSeconds -lt $Seconds)
} finally { $perf.Dispose() }
foreach ($group in ($rows | Group-Object Processor | Sort-Object Name)) {
    $average=($group.Group | Where-Object { $null -ne $_.Busy } | Measure-Object -Property Busy -Average).Average
    $busy=if ($null -eq $average) { '?' } else { '{0:N1}%' -f $average }
    $line='LP {0} class {1} busy {2} parked {3}/{4} samples' -f $group.Name,$group.Group[0].Class,$busy,
        ($group.Group | Measure-Object -Property Parked -Sum).Sum,$group.Count
    $lines.Add($line)
    Write-Host $line
}
$desktop=[Environment]::GetFolderPath('DesktopDirectory')
if (!$desktop) { $desktop=$PSScriptRoot }
$report=Join-Path $desktop ('T70Cpu-{0}.txt' -f (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
$lines | Set-Content -LiteralPath $report -Encoding UTF8
Write-Host "Saved $report"
