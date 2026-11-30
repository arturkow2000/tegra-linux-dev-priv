#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the /dev/nvhost-ctrl syncpoint ioctls of nvhost-compat."""

import errno
import fcntl
import os
import struct
import threading
import time

def _ioc(dir_, nr, size):
    return (dir_ << 30) | (size << 16) | (ord("H") << 8) | nr

W, R = 1, 2
SYNCPT_READ = _ioc(R | W, 1, 8)
SYNCPT_INCR = _ioc(W, 2, 4)
SYNCPT_WAIT = _ioc(W, 3, 12)
SYNCPT_WAITEX = _ioc(R | W, 6, 16)
CHANNEL_GET_SYNCPOINTS = _ioc(R, 2, 4)

failed = 0

def check(name, ok, detail=""):
    global failed
    print(("PASS" if ok else "FAIL"), name, detail)
    failed += not ok

def ioctl(fd, cmd, fmt, *args):
    buf = bytearray(struct.pack(fmt, *args))
    fcntl.ioctl(fd, cmd, buf)
    return struct.unpack(fmt, buf)

def err_of(fn):
    try:
        fn()
    except OSError as e:
        return e.errno
    return 0

ctrl = os.open("/dev/nvhost-ctrl", os.O_RDWR)
gr3d = os.open("/dev/nvhost-gr3d", os.O_RDWR)
mask = ioctl(gr3d, CHANNEL_GET_SYNCPOINTS, "I", 0)[0]
sp = mask.bit_length() - 1
print(f"gr3d syncpoint {sp}")

def read(id_):
    return ioctl(ctrl, SYNCPT_READ, "II", id_, 0)[1]

val = read(sp)
check("read", True, f"value {val}")
check("read invalid id", err_of(lambda: read(0xffff)) == errno.EINVAL)

# reached thresholds return at once, with the current value
_, _, _, v = ioctl(ctrl, SYNCPT_WAITEX, "IIiI", sp, val, 1000, 0)
check("waitex reached", v == val, f"value {v}")
ioctl(ctrl, SYNCPT_WAIT, "IIi", sp, val, 0)
check("wait reached", True)

# a future threshold times out
t = time.monotonic()
e = err_of(lambda: ioctl(ctrl, SYNCPT_WAITEX, "IIiI", sp, val + 1, 100, 0))
dt = time.monotonic() - t
check("waitex timeout", e == errno.EAGAIN and 0.08 < dt < 1, f"errno {e} {dt:.3f}s")
e = err_of(lambda: ioctl(ctrl, SYNCPT_WAIT, "IIi", sp, val + 1, 0))
check("wait poll", e == errno.EAGAIN, f"errno {e}")
e = err_of(lambda: ioctl(ctrl, SYNCPT_WAITEX, "IIiI", 0xffff, 0, 0, 0))
check("waitex invalid id", e == errno.EINVAL)

# gr2d's second syncpoint is client managed, like downstream's 2D_1
gr2d = os.open("/dev/nvhost-gr2d", os.O_RDWR)
mask2d = ioctl(gr2d, CHANNEL_GET_SYNCPOINTS, "I", 0)[0]
sp1 = mask2d.bit_length() - 1
print(f"gr2d syncpoints {mask2d:#x}, incrementing {sp1}")
v0 = read(sp1)
ioctl(ctrl, SYNCPT_INCR, "I", sp1)
check("incr", read(sp1) == v0 + 1, f"{v0} -> {read(sp1)}")

# an increment wakes a waiter
res = {}
def waiter():
    try:
        res["v"] = ioctl(ctrl, SYNCPT_WAITEX, "IIiI", sp1, v0 + 2, 2000, 0)[3]
    except OSError as e:
        res["e"] = e.errno
th = threading.Thread(target=waiter)
th.start()
time.sleep(0.1)
ioctl(ctrl, SYNCPT_INCR, "I", sp1)
th.join()
check("incr wakes waitex", res.get("v") == v0 + 2, str(res))

# other syncpoints can't be incremented
e = err_of(lambda: ioctl(ctrl, SYNCPT_INCR, "I", 0))
check("incr foreign syncpoint", e == errno.EINVAL, f"errno {e}")
e = err_of(lambda: ioctl(ctrl, SYNCPT_INCR, "I", 0xffff))
check("incr invalid id", e == errno.EINVAL, f"errno {e}")

print("FAIL" if failed else "PASS")
raise SystemExit(failed != 0)
