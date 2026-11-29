import struct,sys,re
d=open(sys.argv[1],'rb').read()
pe=struct.unpack_from('<I',d,0x3c)[0]
nsec=struct.unpack_from('<H',d,pe+6)[0]; optsz=struct.unpack_from('<H',d,pe+20)[0]
opt=pe+24; base=struct.unpack_from('<Q',d,opt+24)[0]
secs=[]
for i in range(nsec):
    name,vs,va=struct.unpack_from('<8sII',d,opt+optsz+i*40)
    secs.append((name.rstrip(b'\0').decode(),va))
print(secs,file=sys.stderr)
txt=open(sys.argv[2]).read()
for m in re.finditer(r'S_PUB32 \[size = \d+\] `([^`]+)`\s+flags = ([^,]*), addr = (\d+):(\d+)',txt):
    n,fl,s,o=m.group(1),m.group(2),int(m.group(3)),int(m.group(4))
    if n.startswith('__imp_') or n.startswith('??_C'): continue
    if 1<=s<=len(secs):
        print('0x%x %s %s %s'%(base+secs[s-1][1]+o,secs[s-1][0],n,fl))
