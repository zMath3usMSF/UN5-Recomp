# Fixed per-frame float steps in recompiled functions: field += const (lui/ori -> mtc1), stored back to the same field.
# Usage: python tools/overlays/un5_stepscan.py <dir with recompiled .cpp>  (prints mtc1 address, register, constant, field)
import os,re,struct,sys
INS=re.compile(r"^\s*// 0x([0-9a-f]+): 0x[0-9a-f]+\s+(\S+)\s*(.*)$")
d=sys.argv[1]; pref=sys.argv[2] if len(sys.argv)>2 else ''
res=[]
for f in sorted(os.listdir(d)):
    if not f.endswith('.cpp') or '_0x' not in f: continue
    ins=[]
    for line in open(os.path.join(d,f),errors='replace'):
        m=INS.match(line)
        if m: ins.append((int(m.group(1),16),m.group(2),[o.strip() for o in m.group(3).split(',')] if m.group(3) else []))
    for i,(a,mn,ops) in enumerate(ins):
        if mn not in ('add.s','sub.s') or i+1>=len(ins): continue
        a2,mn2,ops2=ins[i+1]
        if mn2!='swc1' or ops2[0]!=ops[0]: continue
        field=ops2[1]
        # find sources
        src={}
        for r in ops[1:3]:
            for j in range(i-1,max(i-12,-1),-1):
                aj,mj,oj=ins[j]
                if oj and oj[0]==r and mj in('lwc1','mtc1'): src[r]=(j,mj,oj); break
                if mj=='mtc1' and len(oj)==2 and oj[1]==r: src[r]=(j,mj,oj); break
        fl=[r for r in ops[1:3] if r in src and src[r][1]=='lwc1' and src[r][2][1]==field]
        mt=[r for r in ops[1:3] if r in src and src[r][1]=='mtc1']
        if not fl or not mt: continue
        j,_,oj=src[mt[0]]; g=oj[0]
        # constant: lui (+ori) into g before j
        val=None
        for k in range(j-1,max(j-6,-1),-1):
            ak,mk,ok=ins[k]
            if ok and ok[0]==g and mk=='lui':
                hi=int(ok[1],16)<<16; lo=0
                for kk in range(k+1,j):
                    if ins[kk][1]=='ori' and ins[kk][2][0]==g: lo=int(ins[kk][2][2],16)
                val=struct.unpack('<f',struct.pack('<I',hi|lo))[0]; break
        if val is None or not (0<abs(val)<=1.5): continue
        fr=int(mt[0][2:]); gr=int(g[2:]) if g[1:].isdigit() else None
        res.append((f,ins[j][0],g,mt[0],val,a,field))
for r in res: print("%s mtc1@%x %s->%s %.4f  %s@%x %s"%(r[0][4:12],r[1],r[2],r[3],r[4],'',r[5],r[6]))
