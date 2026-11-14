import struct,sys
d=open(__import__("sys").argv[1],"rb").read()  # path to your own SLES_556.05
assert d[:4]==b'\x7fELF'
phoff=struct.unpack_from('<I',d,0x1c)[0]; phnum=struct.unpack_from('<H',d,0x2c)[0]; phes=struct.unpack_from('<H',d,0x2a)[0]
segs=[]
for i in range(phnum):
    t,off,va,pa,fs,ms,fl,al=struct.unpack_from('<8I',d,phoff+i*phes)
    if t==1: segs.append((va,off,fs,ms))
def rd(a,n=4):
    for va,off,fs,ms in segs:
        if va<=a<va+ms:
            o=a-va
            if o+n<=fs: return d[off+o:off+o+n]
            return b'\0'*n
    return None
def u32(a):
    b=rd(a); return None if b is None else struct.unpack('<I',b)[0]
if __name__=="__main__":
    for i in range(0,0x100):
        a=0x5AC8C0+i*8
        init,data=u32(a),u32(a+8-4)
        if not data or data<0x100000 or data>0x2000000: 
            print(hex(i),'end?',hex(init or 0),hex(data or 0)); 
            if i>0x80: break
            continue
        tab=u32(data+0x1c)
        fns=[u32(tab+4*k) for k in range(8)] if tab and tab<0x2000000 else None
        print(hex(i),hex(init),hex(data),hex(tab or 0),[hex(x) for x in fns] if fns else None)
