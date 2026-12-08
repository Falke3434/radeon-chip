#!/usr/bin/env python3
"""Optional read-only fixture check for the supplied HD6950 ATOM image.
No vendor ROM is distributed or embedded. Not a generic ROM parser.
"""
import struct
import sys
from pathlib import Path

b = Path(sys.argv[1]).read_bytes()
assert len(b) >= 0x4a and b[:2] == b'\x55\xaa'
size = b[2] * 512
assert 0 < size <= len(b) and sum(b[:size]) % 256 == 0
b = b[:size]
def u16(p):
    assert 0 <= p <= len(b)-2
    return struct.unpack_from('<H', b, p)[0]
h = u16(0x48)
assert b[h+4:h+8] == b'ATOM'
d = u16(h+32)
assert u16(d) >= 4 + 16*2
p = u16(d+4+15*2)
end = p + u16(p)
assert end <= len(b) and end >= p+44 and b[p+2] >= 5
ctl, line, addr, params, lo, hi, _, flags = b[p+25:p+33]
f = p + u16(p+42)
assert p <= f <= end-14
fmt,hyst,*v = struct.unpack_from('<BB6H', b, f)
assert fmt >= 1 and ctl == 15 and not params & 0x80
assert v[:3] == [4500,7400,9300] and v[3:] == [2400,6900,10000]
assert (params & 15, lo*100, hi*100, hyst) == (2,800,6000,6)
print(f'ATOM image {size} bytes, checksum PASS; PowerPlay {p:#06x}, fan table {f:#06x}')
print(f'NI thermal type {ctl}; {params&15} pulses/revolution; nominal {lo*100}..{hi*100} RPM')
print(f'Temperature/PWM points: {list(zip(v[:3],v[3:]))}; hysteresis {hyst} C; fixture PASS')
