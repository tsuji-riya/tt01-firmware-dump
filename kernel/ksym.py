#!/usr/bin/env python3
# Minimal, dependency-free kallsyms extractor for ARM32 CONFIG_KALLSYMS_BASE_RELATIVE=y.
# Locates kallsyms tables in a raw in-memory kernel image and resolves function symbols.
import sys, struct

BASE = 0xA0100000
f = sys.argv[1] if len(sys.argv) > 1 else "kernel32.bin"
d = open(f, "rb").read()
N = len(d)

def u16(o): return struct.unpack_from("<H", d, o)[0]
def u32(o): return struct.unpack_from("<I", d, o)[0]
def s32(o): return struct.unpack_from("<i", d, o)[0]

# ---- 1) locate kallsyms_token_table + kallsyms_token_index ----------------
# token_index: 256 x u16, [0]=0, non-decreasing, index[i] = sum(len(tok[j])+1 for j<i)
# It sits immediately after token_table (256 NUL-terminated strings).
def find_token_tables():
    # scan for 256 NUL-terminated strings followed by a matching 256-u16 index.
    i = 0
    cands = []
    # token_table bytes are mostly printable; find runs, then verify index follows.
    # Instead, search for the index array directly: 256 u16, strictly structured.
    o = 0
    while o + 512 <= N:
        if u16(o) == 0:
            # tentatively treat [o, o+512) as token_index
            ok = True
            prev = 0
            idx = [0]*256
            for k in range(256):
                v = u16(o + 2*k)
                idx[k] = v
                if v < prev or v - prev > 40:  # token len bounded
                    ok = False; break
                prev = v
            if ok:
                # token_table should be the 'prev + lastlen' bytes ending at o.
                total = idx[255]
                tt_start = o - (total)  # token_table length == index[255] + len(last)+1; approx
                # verify: reconstruct tokens from a plausible start by matching index
                # find token_table start: the byte right before 'o' must be a NUL ending token 255's predecessor region
                # We validate by walking tokens from tt_guess and checking offsets match idx.
                for slack in range(1, 60):
                    start = o - (total + slack)
                    if start < 0: continue
                    if _verify_tokens(start, o, idx):
                        cands.append((start, o))
                        break
        o += 2
    return cands

def _verify_tokens(tt_start, tt_end, idx):
    # tokens are NUL-terminated; idx[k] must equal offset of k-th token from tt_start
    pos = tt_start
    for k in range(256):
        if pos - tt_start != idx[k]:
            return False
        # advance past one NUL-terminated string
        e = d.find(b"\x00", pos, tt_end+1)
        if e == -1: return False
        pos = e + 1
    return pos == tt_end  # consumed exactly up to index start

# This brute approach is slow; narrow search to the rodata window near the strings.
# "enforcing" was ~offset 18.2M; kallsyms rodata typically a bit before the C strings.
def tokens_in_window(lo, hi):
    o = lo
    while o + 512 <= hi:
        if u16(o) == 0:
            prev = 0; idx=[0]*256; ok=True
            for k in range(256):
                v=u16(o+2*k); idx[k]=v
                if v<prev or v-prev>40: ok=False;break
                prev=v
            if ok and idx[255] > 200:
                for slack in range(1,80):
                    start=o-(idx[255]+slack)
                    if start<0: continue
                    if _verify_tokens(start,o,idx):
                        return start,o,idx
        o+=2
    return None

win = tokens_in_window(0, N)
if not win:
    print("token tables not found"); sys.exit(1)
tt_start, ti_start, idx = win
ti_end = ti_start + 512
# token strings
tokens=[]
pos=tt_start
for k in range(256):
    e=d.find(b"\x00",pos,ti_start)
    tokens.append(d[pos:e]); pos=e+1
print("token_table @ file 0x%x (va 0x%x), token_index @ 0x%x" % (tt_start, BASE+tt_start, ti_start))

# ---- 2) kallsyms_markers precedes token_table; names precede markers -------
# Layout order in memory: offsets, relative_base, num_syms, names, markers, token_table, token_index
# markers: u32 array, one per 256 symbols, last entry ~ size of names. markers end right at tt_start.
# names: compressed; starts after num_syms.
# We walk BACKWARDS to find markers then names then num_syms then offsets.

# markers are 4-byte, non-decreasing, ending just before tt_start (with alignment padding).
# Find num_syms + names first by searching backwards for a plausible structure is hard;
# instead use names-forward decoding once we find num_syms.
# Heuristic: kallsyms_markers is right before token_table (after optional padding).
# Each marker = offset into names of every 256th symbol. markers[0]=0.
def find_markers(end):
    # try alignments; markers array length = ceil(num_syms/256)+1, unknown. Scan backward for a
    # u32 array ending near 'end' that is non-decreasing and starts at 0 somewhere.
    # We look for the longest run ending at 'end' (minus padding) of non-decreasing u32 with marker[0]==0.
    for pad in range(0,4):
        e=end-pad
        # find start by extending backward while non-decreasing and values reasonable
        o=e-4
        vals=[]
        while o>=0:
            v=u32(o)
            if vals and v>vals[-1]: break
            if v> (1<<24): break
            vals.append(v); o-=4
            if len(vals)>5000: break
        vals=vals[::-1]
        # trim to where it starts at 0
        if 0 in vals:
            z=len(vals)-1-vals[::-1].index(0)
            run=vals[z:]
            if len(run)>=2 and run[0]==0 and run[-1]>100:
                return (e-4*len(run), e, run)
    return None

mk = find_markers(tt_start)
if not mk:
    print("markers not found (will try names scan)")
mk_start, mk_end, markers = mk
print("markers @ file 0x%x count=%d last=0x%x" % (mk_start, len(markers), markers[-1]))

# names region ends at mk_start; names start = mk_start - markers[-1] (names total size ~ markers[-1]+tail)
# Actually names size >= markers[-1]; the last 256-block extends beyond last marker. Find num_syms before names.
# num_syms (u32) sits just before names start. names start is not exactly mk_start-markers[-1] because
# markers[-1] is offset of the last (k*256)th symbol, not the end. So decode names forward from a guessed
# start using num_syms. Find num_syms by scanning a small window before (mk_start-markers[-1]).
guess = mk_start - markers[-1]
# search a window before 'guess' for num_syms then validate by decoding names and matching markers.
def decode_names(names_off, num):
    syms=[]; p=names_off
    for s in range(num):
        ln=d[p]; p+=1
        # 4.9: length may have high bit continuation? standard: single length byte (<128). handle >=128 rare.
        raw=d[p:p+ln]; p+=ln
        name=b"".join(tokens[b] for b in raw)
        syms.append(name)
    return syms, p

found=None
for ns_off in range(guess-4, max(0,guess-4096), -4):
    num=u32(ns_off)
    if 20000<=num<=400000:
        names_off=ns_off+4
        # validate: marker[1] should equal byte-offset of 256th symbol within names
        try:
            p=names_off
            good=True
            for s in range(257):
                if s==256:
                    if p-names_off!=markers[1]: good=False
                    break
                ln=d[p]; p+=1+ln
            if good:
                found=(ns_off,num,names_off); break
        except Exception:
            pass
if not found:
    print("num_syms not pinned; dumping guess")
    sys.exit(1)
ns_off,num,names_off=found
print("num_syms=%d @ file 0x%x names @ 0x%x" % (num,ns_off,names_off))

# ---- 3) offsets + relative_base precede num_syms --------------------------
# offsets: num x s32, then relative_base (u32), then num_syms. So:
relbase_off = ns_off-4
relative_base = u32(relbase_off)
offsets_off = relbase_off - 4*num
print("relative_base=0x%x offsets @ file 0x%x" % (relative_base, offsets_off))

# ---- 4) decode all names, resolve addresses -------------------------------
names,_ = decode_names(names_off, num)
def addr_of(i):
    off=u32(offsets_off+4*i)   # base-relative, !ABSOLUTE_PERCPU: unsigned offset from relative_base
    return relative_base + off

targets=[b"sel_read_enforce", b"sel_write_enforce", b"selinux_enforcing",
         b"enforcing_setup", b"selinux_status_update_setenforce", b"selinux_init",
         b"avc_denied", b"ss_initialized", b"selinux_enabled"]
res={}
for i in range(num):
    nm=names[i]
    # names include a 1-char type prefix
    t=chr(nm[0]); base=nm[1:]
    if base in targets:
        res.setdefault(base,[]).append((t,addr_of(i)))
for tsym in targets:
    if tsym in res:
        for t,a in res[tsym]:
            print("%-34s %c 0x%08x" % (tsym.decode(), t, a))
    else:
        print("%-34s NOT FOUND" % tsym.decode())
