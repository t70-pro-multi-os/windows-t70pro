# SPDX-License-Identifier: BSD-2-Clause-Patent
"""What the dump reader reads: Windows ARM64 kernel minidumps (triage dumps; DUMP_HEADER64 and
TRIAGE_DUMP64 of the Windows SDK's ntiodump.h), kernel and complete dumps with a page bitmap,
the memory image of a stopped machine that QEMU writes with dump-guest-memory (ELF, physical
memory and the registers of every processor), and linker maps."""
import bisect
import mmap
import re
import struct

from winpe import canonical

# code: (name, what the four parameters are; '' = not explained here)
BUGCHECKS = {
    0x0a: ('IRQL_NOT_LESS_OR_EQUAL', ('memory referenced', 'IRQL', 'access: 0 read, 1 write, 8 execute', 'code that referenced it')),
    0x18: ('REFERENCE_BY_POINTER', ('object type', 'object', '', '')),
    0x19: ('BAD_POOL_HEADER', ('kind', 'pool block', '', '')),
    0x1a: ('MEMORY_MANAGEMENT', ('kind', '', '', '')),
    0x1e: ('KMODE_EXCEPTION_NOT_HANDLED', ('exception code', 'code that raised it', 'exception parameter 0', 'exception parameter 1')),
    0x34: ('CACHE_MANAGER', ('source file << 16 | line', '', '', '')),
    0x3b: ('SYSTEM_SERVICE_EXCEPTION', ('exception code', 'code that raised it', 'context record', '')),
    0x44: ('MULTIPLE_IRP_COMPLETE_REQUESTS', ('IRP', '', '', '')),
    0x4e: ('PFN_LIST_CORRUPT', ('kind', '', '', '')),
    0x50: ('PAGE_FAULT_IN_NONPAGED_AREA', ('memory referenced', 'access: 0 read, 2 write, 0x10 execute', 'code that referenced it', 'kind of page')),
    0x7a: ('KERNEL_DATA_INPAGE_ERROR', ('lock type or PTE', 'I/O status', 'process', 'memory referenced')),
    0x7b: ('INACCESSIBLE_BOOT_DEVICE', ('device object or ARC name', '', '', '')),
    0x7e: ('SYSTEM_THREAD_EXCEPTION_NOT_HANDLED', ('exception code', 'code that raised it', 'exception record', 'context record')),
    0x9f: ('DRIVER_POWER_STATE_FAILURE', ('kind: 3 = a device object blocked a power IRP too long', 'physical device object', 'nt!TRIAGE_9F_POWER', 'blocked IRP')),
    0xa0: ('INTERNAL_POWER_ERROR', ('kind', '', '', '')),
    0xa3: ('ACPI_DRIVER_INTERNAL', ('kind', '', '', '')),
    0xa5: ('ACPI_BIOS_ERROR', ('kind (MSDN Bug Check 0xA5)', '', '', '')),
    0xc1: ('SPECIAL_POOL_DETECTED_MEMORY_CORRUPTION', ('allocation', 'size', '', 'kind')),
    0xc2: ('BAD_POOL_CALLER', ('kind', '', '', '')),
    0xc4: ('DRIVER_VERIFIER_DETECTED_VIOLATION', ('violation (MSDN Bug Check 0xC4)', '', '', '')),
    0xc5: ('DRIVER_CORRUPTED_EXPOOL', ('memory referenced', 'IRQL', 'access', 'code that referenced it')),
    0xc9: ('DRIVER_VERIFIER_IOMANAGER_VIOLATION', ('I/O verifier error (MSDN Bug Check 0xC9)', '', '', '')),
    0xca: ('PNP_DETECTED_FATAL_ERROR', ('kind', '', '', '')),
    0xcc: ('PAGE_FAULT_IN_FREED_SPECIAL_POOL', ('memory referenced', 'access', 'code that referenced it', '')),
    0xcd: ('PAGE_FAULT_BEYOND_END_OF_ALLOCATION', ('memory referenced', 'access', 'code that referenced it', '')),
    0xce: ('DRIVER_UNLOADED_WITHOUT_CANCELLING_PENDING_OPERATIONS', ('memory referenced', 'access', 'code that referenced it', '')),
    0xd1: ('DRIVER_IRQL_NOT_LESS_OR_EQUAL', ('memory referenced', 'IRQL', 'access: 0 read, 1 write, 8 execute', 'code that referenced it')),
    0xd5: ('DRIVER_PAGE_FAULT_IN_FREED_SPECIAL_POOL', ('memory referenced', 'access', 'code that referenced it', '')),
    0xd6: ('DRIVER_PAGE_FAULT_BEYOND_END_OF_ALLOCATION', ('memory referenced', 'access', 'code that referenced it', '')),
    0xda: ('SYSTEM_PTE_MISUSE', ('kind', 'address', 'pool tag or count', '')),
    0xe6: ('DRIVER_VERIFIER_DMA_VIOLATION', ('violation (MSDN Bug Check 0xE6)', '', '', '')),
    0xef: ('CRITICAL_PROCESS_DIED', ('process or thread object', '0 process, 1 thread', '', '')),
    0xf7: ('DRIVER_OVERRAN_STACK_BUFFER', ('', '', '', '')),
    0xfc: ('ATTEMPTED_EXECUTE_OF_NOEXECUTE_MEMORY', ('memory executed', 'PTE', '', '')),
    0x101: ('CLOCK_WATCHDOG_TIMEOUT', ('clock ticks', '', 'PRCB of the stuck processor', 'its number')),
    0x10d: ('WDF_VIOLATION', ('kind (MSDN Bug Check 0x10D)', '', '', '')),
    0x133: ('DPC_WATCHDOG_VIOLATION', ('0 = one DPC or ISR over its limit, 1 = too long at DISPATCH_LEVEL or above', 'time, ticks', 'limit, ticks (kind 0) or nt!DPC_WATCHDOG_GLOBAL_TRIAGE_BLOCK (kind 1)', '')),
    0x138: ('GPIO_CONTROLLER_DRIVER_ERROR', ('kind', '', '', '')),
    0x139: ('KERNEL_SECURITY_CHECK_FAILURE', ('kind: 2 stack cookie, 3 LIST_ENTRY corrupt, 4 stack limits, 9 invalid lock state', 'trap frame', 'exception record', '')),
    0x13a: ('KERNEL_MODE_HEAP_CORRUPTION', ('kind', 'heap', 'block', '')),
    0x144: ('BUGCODE_USB3_DRIVER', ('kind', '', '', '')),
    0x154: ('UNEXPECTED_STORE_EXCEPTION', ('store context', 'exception information', '', '')),
    0x15d: ('SOC_SUBSYSTEM_FAILURE', ('', '', '', '')),
    0x162: ('KERNEL_AUTO_BOOST_INVALID_LOCK_RELEASE', ('thread', 'lock', '', '')),
    0x1c4: ('DRIVER_VERIFIER_DETECTED_VIOLATION_LIVEDUMP', ('violation', '', '', '')),
    0x1c8: ('MANUALLY_INITIATED_POWER_BUTTON_HOLD', ('', '', '', '')),
    0x1ca: ('SYNTHETIC_WATCHDOG_TIMEOUT', ('', '', '', '')),
}
REGISTERS = [f'x{i}' for i in range(29)] + ['fp', 'lr', 'sp', 'pc']
# Device Manager problem codes (cfg.h CM_PROB_*)
PROBLEMS = {1: 'not configured', 3: 'driver corrupt or out of memory', 10: 'failed to start', 12: 'resource conflict', 14: 'needs a restart',
            18: 'reinstall', 19: 'registry', 21: 'being removed', 22: 'disabled', 24: 'not present', 28: 'no driver', 31: 'AddDevice failed',
            32: 'service disabled', 37: 'DriverEntry failed', 38: 'old driver still loaded', 39: 'driver did not load', 40: 'service key',
            43: 'the driver reported a failure', 45: 'not connected', 48: 'driver blocked', 51: 'waits for a dependency', 52: 'signature',
            54: 'reset', 56: 'class configuration'}


def context(data, at=0):
    """The integer registers of an ARM64 CONTEXT record."""
    regs = dict(zip(REGISTERS, struct.unpack_from('<33Q', data, at + 8)))
    regs['cpsr'] = struct.unpack_from('<I', data, at + 4)[0]
    return regs


def plain(name):
    """Class::member for a decorated C++ name, other names unchanged."""
    match = re.match(r'\?(\?[01])?([A-Za-z_]\w*(?:@[A-Za-z_]\w*)*)@(@|\?\$(\w+)@)', name)
    if not match:
        return name
    scope = ([match.group(4) + '<>'] if match.group(4) else []) + match.group(2).split('@')[::-1]
    if match.group(1):
        scope.append(('~' if match.group(1) == '?1' else '') + scope[-1])
    return '::'.join(scope)


def linker_map(path):
    """[(rva, name, 0)] from a .map file that lld-link or link wrote."""
    text = open(path, errors='replace').read()
    base = int(re.search(r'Preferred load address is ([0-9a-fA-F]+)', text).group(1), 16)
    found = {}
    for segment, name, address in re.findall(r'^ ([0-9a-f]{4}):[0-9a-f]{8}\s+(\S+)\s+([0-9a-f]{16})\s', text, re.M):
        if segment != '0000' and int(address, 16) >= base:
            found.setdefault(int(address, 16) - base, []).append(name)
    return sorted((rva, '/'.join(names[:3]), 0) for rva, names in found.items())


class Module:
    def __init__(self, name, base, size, checksum, timestamp, mapped=None):
        """mapped: read(rva, size) when the dump holds the image itself."""
        self.name, self.base, self.size, self.checksum, self.timestamp, self.mapped = name, base, size, checksum, timestamp, mapped


class Dump:
    """What every kind of dump gives the reader."""

    def __init__(self, path, data):
        self.path, self.data, self.notes = path, data, []
        self.modules, self.unloaded = [], []
        self.build = self.processors = self.time = self.uptime = 0
        self.bugcheck = 0, [0, 0, 0, 0]

    def header(self):
        """Take the values of the DUMP_HEADER64 the file starts with."""
        data = self.data
        self.build = struct.unpack_from('<I', data, 0xc)[0]
        self.directory, _, self.module_list, _, machine, self.processors, code = struct.unpack_from('<QQQQIII', data, 0x10)
        if machine != 0xaa64:
            raise ValueError(f'{self.path}: machine {machine:#x} is not ARM64')
        self.bugcheck = code, list(struct.unpack_from('<4Q', data, 0x40))
        if data[0xfa8:0xfb0] != b'PAGEPAGE':
            self.time, self.uptime = struct.unpack_from('<Q', data, 0xfa8)[0], struct.unpack_from('<Q', data, 0x1030)[0]

    def complete(self, nt):
        """Fill in what needs the kernel's symbols (nt: its Pdb or None)."""

    def devices(self):
        """The device tree, where the dump holds it (see Memory)."""
        return []

    def _index(self):
        self.modules.sort(key=lambda m: m.base)
        self._bases = [m.base for m in self.modules]

    def module(self, address):
        i = bisect.bisect_right(self._bases, address) - 1
        return self.modules[i] if i >= 0 and address < self.modules[i].base + self.modules[i].size else None


class Triage(Dump):
    kind = 'kernel minidump'

    def __init__(self, path, data):
        super().__init__(path, data)
        self.header()
        t = struct.unpack_from('<18IQ16xQ6I', data, 0x2000)
        (_, _, _, self.context_at, _, _, unloaded, self.prcb_at, self.process_at, self.thread_at, stack_at, stack_size,
         drivers, count, strings) = t[:15]
        top, blocks, block_count = t[18], t[24], t[25]
        self.ranges = [(top, data[stack_at:stack_at + stack_size])]
        for i in range(block_count):
            address, at, size = struct.unpack_from('<QII', data, blocks + 16 * i)
            self.ranges.append((address, data[at:at + size]))
        self.stack = self.ranges[0]
        self.ranges.sort()
        self._starts = [r[0] for r in self.ranges]
        size = (strings - drivers) // count if count else 0
        for i in range(count):
            at = drivers + i * size
            name = struct.unpack_from('<I', data, at)[0]
            name = data[name + 4:name + 4 + 2 * struct.unpack_from('<I', data, name)[0]].decode('utf-16-le')
            self.modules.append(Module(name, struct.unpack_from('<Q', data, at + 0x38)[0], struct.unpack_from('<I', data, at + 0x48)[0],
                                       struct.unpack_from('<I', data, at + 0x80)[0], struct.unpack_from('<I', data, at + 0x88)[0]))
        self._index()
        for i in range(struct.unpack_from('<Q', data, unloaded)[0] if unloaded else 0):
            at = unloaded + 8 + 56 * i
            name = data[at + 16:at + 40].decode('utf-16-le').split('\0')[0]
            self.unloaded.append((name, *struct.unpack_from('<QQ', data, at + 40)))

    def read(self, address, size):
        i = bisect.bisect_right(self._starts, address) - 1
        while i >= 0:
            base, data = self.ranges[i]
            if address + size <= base + len(data):
                return data[address - base:address - base + size]
            i -= 1
        return None

    def stack_memory(self):
        return [self.stack]

    def contexts(self, nt):
        number = ''
        if nt and 'Number' in nt.fields('_KPRCB'):
            number = f' on processor {struct.unpack_from("<I", self.data, self.prcb_at + nt.fields("_KPRCB")["Number"][0])[0]}'
        return [(f'crashing thread{number}', context(self.data, self.context_at))]

    def process(self, nt):
        fields = nt.fields('_EPROCESS') if nt else {}
        if 'ImageFileName' not in fields or not self.process_at:
            return ''
        at = self.process_at + fields['ImageFileName'][0]
        return self.data[at:at + 15].split(b'\0')[0].decode('latin1')


class Memory(Dump):
    """A dump that holds physical memory: addresses go through the kernel's page tables, and the
    module list, the bug check, the processors and their threads are read from the kernel's own
    data once its symbols are known."""
    # KLDR_DATA_TABLE_ENTRY and KUSER_SHARED_DATA members, the same in every 64-bit Windows
    BASE, SIZE, NAME, SHARED, INTERRUPT_TIME, SYSTEM_TIME = 0x30, 0x40, 0x58, 0xfffff78000000000, 0x08, 0x14

    def __init__(self, path, data):
        super().__init__(path, data)
        # cpus: [processor number or None, registers, True for the one that stopped Windows]
        self.cpus, self.list_head, self.at, self.nt = [], 0, {}, None

    def translate(self, address):
        """Physical address of a kernel address (4 KiB granule, 48 bits), or None."""
        table = self.root
        for shift in (39, 30, 21, 12):
            entry = self.physical(table + 8 * (address >> shift & 0x1ff), 8)
            entry = int.from_bytes(entry, 'little') if entry else 0
            if not entry & 1 or (shift == 12 and not entry & 2):
                return None
            table = entry & 0xfffffffff000
            if shift == 12 or not entry & 2:                # a page, or a block of 1 GiB or 2 MiB
                return (table & -(1 << shift)) + (address & (1 << shift) - 1)

    def read(self, address, size):
        out = b''
        while len(out) < size:
            at = self.translate(address + len(out))
            part = self.physical(at, min(size - len(out), 4096 - (at & 4095))) if at is not None else None
            if part is None:
                return None
            out += part
        return out

    def _u64(self, address):
        data = self.read(address, 8)
        return struct.unpack('<Q', data)[0] if data else 0

    def _text(self, at):
        """A UNICODE_STRING."""
        length, = struct.unpack('<H', self.read(at, 2) or bytes(2))
        return (self.read(self._u64(at + 8), length) or b'').decode('utf-16-le', 'replace')

    def _module(self, base, name=None, size=0):
        """The module whose image is mapped at base; its name is the export name unless given."""
        mapped = lambda rva, length: self.read(base + rva, length) or b''
        try:
            pe = struct.unpack('<I', mapped(0x3c, 4))[0]
            stamp, = struct.unpack('<I', mapped(pe + 8, 4))
            full, _, checksum = struct.unpack('<III', mapped(pe + 24 + 56, 12))
            if name is None:
                exports = struct.unpack('<I', mapped(pe + 24 + 112, 4))[0]
                name = mapped(struct.unpack('<I', mapped(exports + 12, 4))[0], 64).split(bytes(1))[0].decode('latin1')
        except struct.error:
            if name is None:
                return None
            stamp = checksum = full = 0
        return Module(name, base, size or full, checksum, stamp, mapped)

    def _modules(self, head):
        """Follow PsLoadedModuleList."""
        entry, self.modules = self._u64(head), []
        while entry and entry != head and len(self.modules) < 1024:
            base, size = self._u64(entry + self.BASE), struct.unpack('<I', self.read(entry + self.SIZE, 4) or bytes(4))[0]
            self.modules.append(self._module(base, self._text(entry + self.NAME), size))
            entry = self._u64(entry)
        self._index()

    def complete(self, nt):
        kernel = next((m.base for m in self.modules if m.name.lower() == 'ntoskrnl.exe'), 0)
        if not nt or not kernel:
            self.notes.append('the kernel\'s PDB is missing (--download): no bug check data, module list or threads from the kernel\'s own data')
            return
        self.nt, self.at = nt, {name: kernel + rva for rva, name, _ in nt.names()}
        at = self.at
        if not self.build:
            self.build = struct.unpack('<I', self.read(at.get('NtBuildNumber', 0), 4) or bytes(4))[0] & 0xffff
        if not self.bugcheck[0]:
            code = struct.unpack('<5Q', self.read(at.get('KiBugCheckData', 0), 40) or bytes(40))
            self.bugcheck = code[0] & 0xffffffff, list(code[1:])
        shared = self.read(self.SHARED, 0x20)
        if shared and not self.time:
            self.uptime = struct.unpack_from('<Q', shared, self.INTERRUPT_TIME)[0]
            self.time = struct.unpack_from('<Q', shared, self.SYSTEM_TIME)[0]
        if len(self.modules) < 2:
            self._modules(at.get('PsLoadedModuleList', 0))
        gone = self._u64(at.get('MmUnloadedDrivers', 0))    # UNLOADED_DRIVERS[50]: name, start, end, time
        for i in range(50 if gone else 0):
            name, (first, last) = self._text(gone + 40 * i), struct.unpack('<QQ', self.read(gone + 40 * i + 16, 16) or bytes(16))
            if first:
                self.unloaded.append((name, first, last))
        self._processors()

    def devices(self):
        """The PnP manager's device tree, parents first:
        [(depth, instance path, service, state, problem code, problem status)]."""
        if not self.nt or 'IopRootDeviceNode' not in self.at:
            return []
        node = {name: field[0] for name, field in self.nt.fields('_DEVICE_NODE').items()}
        states = {value: name.removeprefix('DeviceNode') for name, (value, _) in self.nt.fields('_PNP_DEVNODE_STATE').items()}
        out, todo = [], [(self._u64(self.at['IopRootDeviceNode']), 0)]
        while todo and len(out) < 4096:
            at, depth = todo.pop()
            if at:
                state, problem, status = (struct.unpack('<I', self.read(at + node[name], 4) or bytes(4))[0]
                                          for name in ('State', 'Problem', 'ProblemStatus'))
                out.append((depth, self._text(at + node['InstancePath']), self._text(at + node['ServiceName']),
                            states.get(state, f'state {state:#x}'), problem, status))
                todo += [(self._u64(at + node['Sibling']), depth), (self._u64(at + node['Child']), depth + 1)]
        return out

    def _processors(self):
        """Hook: the registers of the processors that the file itself does not give."""

    def _prcb(self, number):
        return self._u64(self.at.get('KiProcessorBlock', 0) + 8 * number)

    def _saved(self, number):
        """The registers the kernel saved for a processor when it stopped: KPRCB.ProcessorState.ContextFrame."""
        at = self.nt.fields('_KPRCB')['ProcessorState'][0] + self.nt.fields('_KPROCESSOR_STATE')['ContextFrame'][0]
        saved = self.read(self._prcb(number) + at, 0x110) if self._prcb(number) else None
        return context(saved) if saved else None

    def contexts(self, nt):
        out = []
        for number, regs, stopped in self.cpus:
            title = 'crashing thread' if number is None else f'processor {number}'
            if nt and number is not None and regs['pc'] >> 63:
                # KPRCB.CurrentThread -> KTHREAD.Process -> EPROCESS.ImageFileName
                prcb = self._prcb(number)
                thread = self._u64(prcb + nt.fields('_KPRCB')['CurrentThread'][0]) if prcb else 0
                process = self._u64(thread + nt.fields('_KTHREAD')['Process'][0]) if thread else 0
                name = self.read(process + nt.fields('_EPROCESS')['ImageFileName'][0], 15) if process else None
                idle = thread and thread == self._u64(prcb + nt.fields('_KPRCB')['IdleThread'][0])
                title += f', thread {thread:#x}' + (' (idle thread)' if idle else '') + \
                    (f' of {name.split(bytes(1))[0].decode("latin1")}' if name else '')
            elif not regs['pc'] >> 63:
                title += ', in user mode'
            out.append((title + (': STOPPED WINDOWS' if stopped and number is not None else ''), regs))
        return sorted(out, key=lambda c: 'STOPPED' not in c[0])

    def stack_memory(self):
        """The mapped stack above every processor's stack pointer."""
        out = []
        for _, regs, _ in self.cpus:
            base, data = regs['sp'] & -8, b''
            while len(data) < 0x6000 and self.translate(base + len(data)) is not None:
                data += self.read(base + len(data), 4096 - (base + len(data) & 4095))
            out.append((base, data))
        return out

    def process(self, nt):
        return ''


class Machine(Memory):
    """The ELF file of QEMU's dump-guest-memory: physical memory and the registers of every
    processor at the moment the machine was stopped. The page tables are found from those
    registers and the kernel image by its export name."""
    kind = 'memory image of the machine'

    def __init__(self, path, data):
        super().__init__(path, data)
        if data[4:6] != b'\x02\x01' or struct.unpack_from('<H', data, 18)[0] != 183:
            raise ValueError(f'{path}: not a 64-bit ARM ELF file')
        start, (size, count) = struct.unpack_from('<Q', data, 32)[0], struct.unpack_from('<HH', data, 54)
        self.runs = []
        for at in range(start, start + size * count, size):
            kind, _, offset, _, address, length = struct.unpack_from('<IIQQQQ', data, at)
            if kind == 1:
                self.runs.append((address, offset, length))
            end = offset + length if kind == 4 else 0
            while offset < end:                             # notes: NT_PRSTATUS holds x0..x30, sp, pc, pstate at 112
                name, length, kind = struct.unpack_from('<III', data, offset)
                body = offset + 12 + (name + 3 & ~3)
                if kind == 1 and length >= 112 + 34 * 8:
                    values = struct.unpack_from('<34Q', data, body + 112)
                    self.cpus.append([len(self.cpus), {**dict(zip(REGISTERS, values)), 'cpsr': values[33]}, False])
                offset = body + (length + 3 & ~3)
        self.processors = len(self.cpus)
        probes = [a for _, regs, _ in self.cpus for a in (regs['pc'], regs['sp']) if a >> 63]
        if not probes:
            raise ValueError(f'{path}: no processor is in kernel mode, so its page tables cannot be told')
        slot = 8 * (probes[0] >> 39 & 0x1ff)
        for base, offset, length in self.runs:              # the top-level table that maps all that code and stack
            for page in range(0, length, 4096):
                if data[offset + page + slot] & 3 == 3:
                    self.root = base + page
                    if all(self.translate(p) is not None for p in probes):
                        break
            else:
                continue
            break
        else:
            raise ValueError(f'{path}: no page table maps the code and stacks of the processors')
        table = int.from_bytes(self.physical(self.root + slot, 8), 'little') & 0xfffffffff000
        for address, at in self._pages(table, 30, canonical(probes[0] >> 39 << 39)):
            if self.physical(at, 2) == b'MZ':
                module = self._module(address)
                if module and module.name == 'ntoskrnl.exe':
                    self.modules.append(module)
                    break
        else:
            self.notes.append('no kernel image found in memory: addresses stay numbers')
        self._index()

    def physical(self, address, size):
        for base, offset, length in self.runs:
            if base <= address and address + size <= base + length:
                return self.data[offset + address - base:offset + address - base + size]
        return None

    def _pages(self, table, shift, base):
        """(address, physical address) of every page mapped below one table."""
        raw = self.physical(table, 4096)
        for i, entry in enumerate(struct.unpack('<512Q', raw) if raw else ()):
            address, target = base + (i << shift), entry & 0xfffffffff000
            if not entry & 1:
                continue
            if shift == 12:
                if entry & 2:
                    yield address, target
            elif entry & 2:
                yield from self._pages(target, shift - 9, address)
            else:
                for o in range(0, 1 << shift, 4096):
                    yield address + o, (target & -(1 << shift)) + o

    def _processors(self):
        # The processor that stopped Windows is shown from the registers the bug check saved, as a
        # dump shows it; what it did afterwards (writing the dump, waiting) is left out.
        start = self.at.get('KeBugCheck2', 0)
        for cpu in self.cpus:
            saved = self._saved(cpu[0]) if self.bugcheck[0] else None
            if saved and 0 <= saved['pc'] - start < 0x2000:
                cpu[1], cpu[2] = saved, True


class KernelDump(Memory):
    """MEMORY.DMP as a bitmap dump (kernel or complete): DUMP_HEADER64, then at 0x2000 'SDMP' or
    'FDMP', 'DUMP', the file offset of the first page (0x20), the number of pages (0x28), the
    number of bitmap bits (0x30) and the bitmap (0x38); the pages follow in the order of the bits."""
    kind = 'kernel dump'

    def __init__(self, path, data):
        super().__init__(path, data)
        self.header()
        if data[0x2000:0x2008] not in (b'SDMPDUMP', b'FDMPDUMP'):
            raise ValueError(f'{path}: dump type {struct.unpack_from("<I", data, 0xf98)[0]} without a page bitmap is not read')
        self.first, _, bits = struct.unpack_from('<QQQ', data, 0x2020)
        self.bitmap = data[0x2038:0x2038 + (bits + 7) // 8]
        self.before = [0]                                   # pages in the file before every 4096 bits of the bitmap
        for at in range(0, len(self.bitmap), 512):
            self.before.append(self.before[-1] + int.from_bytes(self.bitmap[at:at + 512], 'little').bit_count())
        self.root = self.directory
        self.cpus = [[None, context(data, 0x348), True]]
        self._modules(self.module_list)

    def physical(self, address, size):
        page, block = address >> 12, address >> 24
        if page >> 3 >= len(self.bitmap) or not self.bitmap[page >> 3] >> (page & 7) & 1:
            return None
        part = int.from_bytes(self.bitmap[block * 512:(page >> 3) + 1], 'little') & (1 << (page & 4095)) - 1
        at = self.first + (self.before[block] + part.bit_count() << 12) + (address & 4095)
        return self.data[at:at + size]

    def _processors(self):
        # The other processors, from the registers the kernel saved when it froze them.
        for number in range(self.processors):
            regs = self._saved(number)
            if regs and regs['sp'] == self.cpus[0][1]['sp']:
                self.cpus[0][0] = number
            elif regs:
                self.cpus.append([number, regs, False])


def open_dump(path):
    with open(path, 'rb') as file:
        data = mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ)
    if data[:4] == b'\x7fELF':
        return Machine(path, data)
    if data[:8] != b'PAGEDU64':
        raise ValueError(f'{path}: neither a 64-bit Windows kernel dump nor an ELF memory image')
    return Triage(path, data[:]) if struct.unpack_from('<I', data, 0xf98)[0] == 4 else KernelDump(path, data)
