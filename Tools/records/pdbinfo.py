import struct,sys
d=open(sys.argv[1],'rb').read()
pe=struct.unpack_from('<I',d,0x3c)[0]
nsec=struct.unpack_from('<H',d,pe+6)[0]; optsz=struct.unpack_from('<H',d,pe+20)[0]
opt=pe+24; magic=struct.unpack_from('<H',d,opt)[0]
ddoff=opt+(112 if magic==0x20b else 96)
dbg_rva,dbg_sz=struct.unpack_from('<II',d,ddoff+6*8)
secs=[]
so=opt+optsz
for i in range(nsec):
    name,vs,va,rs,ra=struct.unpack_from('<8sIIII',d,so+i*40)
    secs.append((va,vs,ra))
def r2o(r):
    for va,vs,ra in secs:
        if va<=r<va+max(vs,1): return r-va+ra
for i in range(dbg_sz//28):
    ch,ts,ma,mi,typ,sz,rva,ptr=struct.unpack_from('<IIHHIIII',d,r2o(dbg_rva)+i*28)
    if typ==2:
        sig=d[ptr:ptr+4]
        g=d[ptr+4:ptr+20]; age=struct.unpack_from('<I',d,ptr+20)[0]; name=d[ptr+24:d.index(b'\0',ptr+24)].decode()
        a,b,c=struct.unpack_from('<IHH',g); rest=g[8:]
        print(name, '%08X%04X%04X%s%X'%(a,b,c,rest.hex().upper(),age))
