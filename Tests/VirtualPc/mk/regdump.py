import struct,sys
d=open(sys.argv[1],'rb').read()
B=4096
def cell(off): return B+off+4
def nk(off):
    p=cell(off); assert d[p:p+2]==b'nk',(hex(off),d[p:p+2])
    f=struct.unpack_from('<HQIIIIIIIIIIIIIIIHH',d,p+2)
    flags=f[0];nsub=f[4];sublist=f[6];nval=f[8];vallist=f[9];sec=f[10];nl=f[17]
    name=d[p+76:p+76+nl].decode('latin1')
    return name,nsub,sublist,nval,vallist,sec,flags
def subkeys(lst):
    p=cell(lst);sig=d[p:p+2];n=struct.unpack_from('<H',d,p+2)[0]
    if sig in(b'lf',b'lh'): return [struct.unpack_from('<I',d,p+4+8*i)[0] for i in range(n)],sig
    if sig==b'li': return [struct.unpack_from('<I',d,p+4+4*i)[0] for i in range(n)],sig
    if sig==b'ri':
        out=[]
        for i in range(n): out+=subkeys(struct.unpack_from('<I',d,p+4+4*i)[0])[0]
        return out,sig
    raise Exception(sig)
def values(lst,n):
    p=cell(lst);out=[]
    for i in range(n):
        v=struct.unpack_from('<I',d,p+4*i)[0];q=cell(v);assert d[q:q+2]==b'vk'
        nl,ds,do,dt,fl=struct.unpack_from('<HIIIH',d,q+2);name=d[q+20:q+20+nl].decode('latin1')
        if ds&0x80000000: data=struct.pack('<I',do)[:ds&0x7fffffff]
        else: data=d[cell(do):cell(do)+ds]
        out.append((name,dt,data))
    return out
def walk(off,path,depth):
    name,nsub,sl,nv,vl,sec,fl=nk(off)
    full=path+'\\'+name
    vals=values(vl,nv) if nv else []
    vs=' '.join(f"{n or '@'}={t}:{x[:24].hex()}{'..' if len(x)>24 else ''}" for n,t,x in vals)
    print('  '*depth+name,f"[{nsub}]",vs)
    if nsub:
        ks,sig=subkeys(sl)
        for k in ks: walk(k,full,depth+1)
root=struct.unpack_from('<I',d,36)[0]
print('seq',struct.unpack_from('<II',d,4),'size',struct.unpack_from('<I',d,40)[0],'filelen',len(d))
walk(root,'',0)
