#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 psigod
# vtouch.py: a virtual uinput touchscreen for testing milux-home without touching the tablet. Coordinates are
# logical screen px (W x H). ROT=<sway output transform> undoes the transform wlroots applies to touch input; run
# `swaymsg input 1:1:milux-vtouch events enabled` once it exists (Sxmo disables new touch devices).
# usage: sudo ROT=90 vtouch.py W H cmd...   cmds: tap X Y | swipe X1 Y1 X2 Y2 MS | hold X Y MS | sleep MS
import fcntl, os, struct, sys, time
W, H = int(sys.argv[1]), int(sys.argv[2])
ROT = os.environ.get("ROT", "0")   # output transform: undo wlroots' apply_output_transform
M = 9999
def tr(x, y):
    X, Y = x / (W - 1), y / (H - 1)
    if ROT == "90": X, Y = 1 - Y, X
    elif ROT == "270": X, Y = Y, 1 - X
    elif ROT == "180": X, Y = 1 - X, 1 - Y
    return int(X * M), int(Y * M)
EV_SYN, EV_KEY, EV_ABS = 0, 1, 3
BTN_TOUCH = 0x14a
ABS_X, ABS_Y, ABS_MT_SLOT, ABS_MT_X, ABS_MT_Y, ABS_MT_TID = 0, 1, 0x2f, 0x35, 0x36, 0x39
fd = os.open("/dev/uinput", os.O_WRONLY | os.O_NONBLOCK)
fcntl.ioctl(fd, 0x40045564, EV_KEY); fcntl.ioctl(fd, 0x40045564, EV_ABS)
fcntl.ioctl(fd, 0x40045565, BTN_TOUCH)
for a in (ABS_X, ABS_Y, ABS_MT_SLOT, ABS_MT_X, ABS_MT_Y, ABS_MT_TID): fcntl.ioctl(fd, 0x40045567, a)
fcntl.ioctl(fd, 0x4004556e, 1)  # INPUT_PROP_DIRECT
absmax = [0] * 64; absmin = [0] * 64
absmax[ABS_X] = absmax[ABS_MT_X] = M; absmax[ABS_Y] = absmax[ABS_MT_Y] = M
absmax[ABS_MT_SLOT] = 1; absmax[ABS_MT_TID] = 65535
dev = struct.pack("80sHHHHI", b"milux-vtouch", 3, 1, 1, 1, 0) + struct.pack("64i", *absmax) + struct.pack("64i", *absmin) + struct.pack("64i", *[0]*64) + struct.pack("64i", *[0]*64)
os.write(fd, dev)
fcntl.ioctl(fd, 0x5501)
time.sleep(1.0)
def ev(t, c, v): os.write(fd, struct.pack("llHHi", 0, 0, t, c, v))
def syn(): ev(EV_SYN, 0, 0)
tid = [100]
def down(x, y):
    x, y = tr(x, y)
    tid[0] += 1
    ev(EV_ABS, ABS_MT_SLOT, 0); ev(EV_ABS, ABS_MT_TID, tid[0]); ev(EV_ABS, ABS_MT_X, x); ev(EV_ABS, ABS_MT_Y, y)
    ev(EV_KEY, BTN_TOUCH, 1); ev(EV_ABS, ABS_X, x); ev(EV_ABS, ABS_Y, y); syn()
def move(x, y):
    x, y = tr(x, y)
    ev(EV_ABS, ABS_MT_X, x); ev(EV_ABS, ABS_MT_Y, y); ev(EV_ABS, ABS_X, x); ev(EV_ABS, ABS_Y, y); syn()
def up():
    ev(EV_ABS, ABS_MT_TID, -1); ev(EV_KEY, BTN_TOUCH, 0); syn()
a = sys.argv[3:]; i = 0
while i < len(a):
    c = a[i]
    if c == "tap":
        x, y = int(a[i+1]), int(a[i+2]); down(x, y); time.sleep(0.08); up(); i += 3
    elif c == "hold":
        x, y, ms = int(a[i+1]), int(a[i+2]), int(a[i+3]); down(x, y); time.sleep(ms / 1000); up(); i += 4
    elif c == "swipe":
        x1, y1, x2, y2, ms = map(int, a[i+1:i+6]); n = max(2, ms // 16)
        down(x1, y1)
        for k in range(1, n + 1):
            time.sleep(ms / 1000 / n); move(x1 + (x2 - x1) * k // n, y1 + (y2 - y1) * k // n)
        up(); i += 6
    elif c == "sleep":
        time.sleep(int(a[i+1]) / 1000); i += 2
    else: sys.exit("bad cmd " + c)
    time.sleep(0.15)
time.sleep(0.3)
fcntl.ioctl(fd, 0x5502)
