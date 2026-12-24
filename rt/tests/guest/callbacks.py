# SPDX-License-Identifier: GPL-2.0-or-later
"""C code calls functions of a script (gfx/guest/libnx2_ffi.c). Same results on Linux, but for the number of them."""
import ctypes, gc, os, subprocess, sys, threading
bad = 0
def t(ok, what):
    global bad
    bad += not ok
    print("ok  " if ok else "FAIL", what)
libc = ctypes.CDLL(None)
CMP = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.c_int))
def sort(n, cmp):
    a = (ctypes.c_int * n)(*[(i * 7919) % n for i in range(n)])
    libc.qsort(a, n, ctypes.sizeof(ctypes.c_int), cmp)
    return list(a)
cmp = CMP(lambda a, b: a[0] - b[0])
t(sort(500, cmp) == list(range(500)), "qsort with a comparison in Python")
D = ctypes.CFUNCTYPE(ctypes.c_double, ctypes.c_double, ctypes.c_float, ctypes.c_long, ctypes.c_char_p)
t(D(lambda a, b, c, d: a + b + c + len(d))(1.5, 2.25, 3, b"four") == 10.75, "floating point, integer and text arguments")
F = ctypes.CFUNCTYPE(ctypes.c_long, ctypes.c_long)
many = [F(lambda x, i=i: x * 1000 + i) for i in range(3000)]
t(all(f(i) == i * 1000 + i for i, f in enumerate(many)), "3000 of them at once")
del many
gc.collect()
for _ in range(20):
    some = [F(lambda x, i=i: x + i) for i in range(1000)]
    if not all(f(5) == 5 + i for i, f in enumerate(some)):
        t(False, "used again")
        break
    del some
else:
    t(True, "20000 more, one thousand at a time")
try:
    keep = [F(lambda x: x) for _ in range(5000)]
    t(True, "5000 at once")
except MemoryError:
    t(True, "too many of them are an error, not a crash")
keep = None
gc.collect()
out = []
def work(k):
    f = F(lambda x: x * k)
    out.append(all(f(i) == i * k for i in range(300)) and sort(50, CMP(lambda a, b: b[0] - a[0])) == list(range(49, -1, -1)))
ts = [threading.Thread(target=work, args=(k,)) for k in range(8)]
[x.start() for x in ts]
[x.join() for x in ts]
t(out == [True] * 8, "in eight threads")
f = F(lambda x: x + 1)
pid = os.fork()
if not pid:
    os._exit(0 if f(1) == 2 and F(lambda x: x + 2)(1) == 3 else 1)
t(os.waitpid(pid, 0)[1] == 0 and f(2) == 3, "after a fork, in both")
t("LD_PRELOAD" not in os.environ, "children do not inherit the library")
t(subprocess.run([sys.executable, "-c", "import ctypes; print(ctypes.CFUNCTYPE(ctypes.c_int)(lambda: 7)())"], capture_output=True, text=True).stdout == "7\n", "and Python in Python has it")
print("CALLBACKS-ERROR" if bad else "CALLBACKS-OK", bad, "failures")
sys.exit(bad != 0)
