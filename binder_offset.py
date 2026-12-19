#!/usr/bin/env python3
# Compute offsetof(binder_thread, wait) for the TT01 kernel (4.9.44_hi3798cv2x,
# ARM32, SMP+preempt, NO lockdep / NO spinlock-debug -- confirmed from vendor .ko
# vermagic + absence of lockdep symbols). Pure arithmetic from the exact kernel
# source structs. 32-bit ARM: ptr=long=int=enum=u32=4, bool=1, all 4-aligned.

P = 4  # pointer / long / int / enum / u32
def lay(fields):
    off = 0; out = []
    for name, size, align in fields:
        off = (off + align - 1) // align * align
        out.append((name, off, size)); off += size
    return out, off

rb_node   = (12, 4)   # {unsigned long __rb_parent_color; rb*; rb*}
list_head = (8, 4)    # {next, prev}
binder_work = (list_head[0] + P, 4)              # list_head + enum type
binder_error = (binder_work[0] + 4, 4)           # binder_work + u32 cmd
wqh = (P + list_head[0], 4)                       # spinlock_t(4,no-debug) + list_head

# android-4.9-o (Oreo/Treble binder rework -- has waiting_thread_node, return/reply_error, task)
android = [
    ("proc",P,4),("rb_node",*rb_node),("waiting_thread_node",*list_head),
    ("pid",4,4),("looper",4,4),("looper_need_return",1,1),
    ("transaction_stack",P,4),("todo",*list_head),
    ("return_error",*binder_error),("reply_error",*binder_error),
    ("wait",*wqh),
]
# mainline v4.9.44 (old binder -- no rework)
mainline = [
    ("proc",P,4),("rb_node",*rb_node),("pid",4,4),("looper",4,4),
    ("transaction_stack",P,4),("todo",*list_head),
    ("return_error",4,4),("return_error2",4,4),("wait",*wqh),
]

for label, fs in [("android-4.9-o", android), ("mainline v4.9.44", mainline)]:
    out, _ = lay(fs)
    w = dict((n,o) for n,o,_ in out)["wait"]
    print(f"\n{label}:  wait @ 0x{w:02x}   (wait.lock @ 0x{w:02x}, wait.task_list @ 0x{w+P:02x})")
    for n,o,s in out: print(f"   0x{o:02x}  {n} ({s})")

# self-check: known field offsets independent of my arithmetic
oa = dict((n,o) for n,o,_ in lay(android)[0])
assert oa["proc"] == 0x00 and oa["rb_node"] == 0x04 and oa["todo"] == 0x28, oa
assert oa["wait"] == 0x50, f"android wait expected 0x50 got {oa['wait']:#x}"
om = dict((n,o) for n,o,_ in lay(mainline)[0])
assert om["wait"] == 0x2c, f"mainline wait expected 0x2c got {om['wait']:#x}"
print("\nself-check OK")
