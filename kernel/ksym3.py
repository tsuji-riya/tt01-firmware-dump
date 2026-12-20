#!/usr/bin/env python3
import sys, struct
d=open("kernel32.bin","rb").read()
def u16(o): return struct.unpack_from("<H",d,o)[0]
def u32(o): return struct.unpack_from("<I",d,o)[0]

RELBASE=0xA0008000
NUM=56067
OFFSETS=0x1021EA0
NUM_OFF=0x1058ac0

# token tables (reuse finder)
def find_tokens():
    o=0; N=len(d)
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
                        return toks,st
        o+=2
    return None,None
tokens,tt=find_tokens()
assert tokens
# names start after num_syms; skip zero padding
p=NUM_OFF+4
while d[p]==0: p+=1
names_off=p
def addr_of(i): return RELBASE+u32(OFFSETS+4*i)
# decode
syms=[]; p=names_off
for s in range(NUM):
    ln=d[p]; p+=1; raw=d[p:p+ln]; p+=ln
    syms.append(b"".join(tokens[b] for b in raw))
# sanity
print("first 5 syms:")
for i in range(5):
    nm=syms[i]; print("  0x%08x %c %s"%(addr_of(i),chr(nm[0]),nm[1:].decode('latin1')))
print("names end file off 0x%x (markers expected ~ tt=0x%x)"%(p,tt))
targets=[b"sel_read_enforce",b"sel_write_enforce",b"selinux_enforcing",b"enforcing_setup",
         b"selinux_status_update_setenforce",b"avc_denied",b"ss_initialized",b"selinux_enabled",
         b"sel_write_disable",b"selinux_init"]
print("--- targets ---")
hit=set()
for i in range(NUM):
    nm=syms[i]; b=nm[1:]
    if b in targets:
        print("%-34s %c 0x%08x"%(b.decode(),chr(nm[0]),addr_of(i))); hit.add(b)
for t in targets:
    if t not in hit: print("%-34s NOT FOUND"%t.decode())
