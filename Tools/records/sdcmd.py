import struct, sys
d = open(sys.argv[1], 'rb').read()
pe = struct.unpack_from('<I', d, 0x3c)[0]
nsec = struct.unpack_from('<H', d, pe + 6)[0]
opt = struct.unpack_from('<H', d, pe + 20)[0]
base = struct.unpack_from('<Q', d, pe + 24 + 24)[0]
secs = []
o = pe + 24 + opt
for i in range(nsec):
    name, vs, va, rs, ro = struct.unpack_from('<8sIIII', d, o + 40 * i)
    secs.append((va, vs, ro))
def rd(va, n):
    rva = va - base
    for s_va, s_vs, s_ro in secs:
        if s_va <= rva < s_va + s_vs:
            return d[s_ro + rva - s_va: s_ro + rva - s_va + n]
for a in sys.argv[2:]:
    a = int(a, 16)
    idx, typ, cls, rsp, xt, xd, xm, arg = struct.unpack_from('<B3xIIIIIII', rd(a, 32))
    print(f'{a:#x}: CMD{idx} type {typ} class {cls} resp {rsp} xfer {xt} dir {xd} method {xm} arg {arg:#x}')
