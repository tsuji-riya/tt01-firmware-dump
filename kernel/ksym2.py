#!/usr/bin/env python3
# kallsyms extractor (ARM32, BASE_RELATIVE) using the offsets/relative_base/num_syms signature.
import sys, struct
BASE = 0xA0100000
d = open(sys.argv[1] if len(sys.argv)>1 else "kernel32.bin","rb").read()
N=len(d)
def u16(o): return struct.unpack_from("<H",d,o)[0]
def u32(o): return struct.unpack_from("<I",d,o)[0]

# token tables (from ksym.py result)
def find_tokens():
    o=0
    while o+512<=N:
        if u16(o)==0:
            prev=0; idx=[0]*256; ok=True
            for k in range(256):
                v=u16(o+2*k); idx[k]=v
                if v<prev or v-prev>40: ok=False;break
                prev=v
            if ok and idx[255]>200:
                for slack in range(1,80):
                    st=o-(idx[255]+slack)
                    if st<0: continue
                    pos=st; good=True
                    for k in range(256):
                        if pos-st!=idx[k]: good=False;break
                        e=d.find(b"\x00",pos,o)
                        if e==-1: good=False;break
                        pos=e+1
                    if good and pos==o:
                        toks=[]; pos=st
                        for k in range(256):
                            e=d.find(b"\x00",pos,o); toks.append(d[pos:e]); pos=e+1
                        return toks
        o+=2
    return None
tokens=find_tokens()
assert tokens,"no tokens"

# find num_syms: u32(o) in [20000,400000], u32(o-4)=relative_base ~ kernel base,
# and the num offsets before are non-decreasing starting small.
def find_syms():
    for o in range(8, N-8, 4):
        num=u32(o)
        if not (20000<=num<=400000): continue
        rb=u32(o-4)
        if not (0xA0100000<=rb<=0xA0180000): continue
        off_off=o-4-4*num
        if off_off<0: continue
        # validate non-decreasing on a sample
        ok=True; prev=0
        step=max(1,num//64)
        for i in range(0,num,step):
            v=u32(off_off+4*i)
            if v<prev or v> 0x4000000: ok=False;break
            prev=v
        if ok and u32(off_off)<0x10000:
            return off_off,rb,num,o+4
    return None
r=find_syms()
assert r,"no syms sig"
offsets_off,relative_base,num,names_off=r
print("num=%d relative_base=0x%x offsets@0x%x names@0x%x"%(num,relative_base,offsets_off,names_off))

def addr_of(i): return relative_base+u32(offsets_off+4*i)
# decode names
syms=[]; p=names_off
for s in range(num):
    ln=d[p]; p+=1; raw=d[p:p+ln]; p+=ln
    syms.append(b"".join(tokens[b] for b in raw))
targets=[b"sel_read_enforce",b"sel_write_enforce",b"selinux_enforcing",b"enforcing_setup",
         b"selinux_status_update_setenforce",b"avc_denied",b"ss_initialized",b"selinux_enabled",
         b"sel_write_disable"]
for i in range(num):
    nm=syms[i]; t=chr(nm[0]); base=nm[1:]
    if base in targets:
        print("%-34s %c 0x%08x"%(base.decode(),t,addr_of(i)))
