#!/usr/bin/env python3
"""Generate the DP scaler sharpening tables (dp/dp_sharp_lut.h).

The DP input scaler (dpisp) is a 4-tap polyphase FIR. A table is 192 records of 16 bytes:
three planes (Y,U,V or R,G,B) x 64 phases; a record holds two half-phase tap sets of 5 bytes,
each 4 signed 10-bit coefficients (sample n, n-1, n+1, n+2) with the sum 256.
The vendor's "direct" table (mode 1) is an interpolating cubic: at 1:1 it is the identity.
Here an unsharp term is added to it; it keeps the sum at every phase and vanishes for no phase.
Checked against the vendor's own files with --check DIR."""
import sys, pathlib

def unpack(b):
    v = int.from_bytes(b, 'little')
    c = [(v >> (10 * i)) & 1023 for i in range(4)]
    return [x - 1024 if x > 511 else x for x in c]

def pack(c):
    v = 0
    for i, x in enumerate(c):
        assert -512 <= x <= 511
        v |= (x & 1023) << (10 * i)
    return v.to_bytes(5, 'little')

def sharpen(c, t, s):
    # D(d) = s(2-3d) for d<1, -s(2-d) for 1<=d<2: D(0)=2s, D(1)=-s, D(2)=0, sums to 0
    n = [c[0] + s * (2 - 3 * t), c[1] - s * (1 - t), c[2] + s * (2 - 3 * (1 - t)), c[3] - s * t]
    n = [round(x) for x in n]
    n[0 if t < 0.5 else 2] += 256 - sum(n)
    return n

def table(base, s, planes):
    out = bytearray(base)
    for p in planes:
        for ph in range(64):
            o = (p * 64 + ph) * 16
            for half in (0, 1):
                a = o + half * 5
                out[a:a + 5] = pack(sharpen(unpack(base[a:a + 5]), (ph + half / 2) / 64, s))
    return bytes(out)

if __name__ == '__main__':
    d = pathlib.Path(sys.argv[1]); out = pathlib.Path(sys.argv[2])
    for f in d.glob('*.bin'):
        b = f.read_bytes()
        assert len(b) == 3072
        for i in range(0, 3072, 16):
            for h in (0, 5):
                assert pack(unpack(b[i+h:i+h+5])) == b[i+h:i+h+5] and sum(unpack(b[i+h:i+h+5])) == 256, (f.name, i)
    rgb = (d / 'dp_scaler_lut_direct_mode_1_rgb888.bin').read_bytes()
    yuv = (d / 'dp_scaler_lut_direct_mode_1_yuv420.bin').read_bytes()
    for name, s in (('crisp', 20), ('strong', 40)):
        (out / f'{name}_rgb888.bin').write_bytes(table(rgb, s, (0, 1, 2)))
        (out / f'{name}_yuv420.bin').write_bytes(table(yuv, s, (0,)))   # luma only
        print(name, unpack(table(yuv, s, (0,))[:5]))
