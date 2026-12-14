#!/usr/bin/env python3
# Test actual C decoder against independent zlib and the original blobs.
import ctypes as C
import os, pathlib, random, shlex, subprocess, tempfile, zlib
root=pathlib.Path(__file__).resolve().parents[2]
os.chdir(root)
rng=random.Random(6501)
with tempfile.TemporaryDirectory() as tmp:
    so=pathlib.Path(tmp)/'inflate.so'
    subprocess.run(shlex.split(os.environ.get('HOSTCC','gcc'))+['-std=c99','-Wall','-Wextra','-Werror','-O2','-fPIC','-shared','-Iinclude','src/radeon/radeon_fw_inflate.c','-o',str(so)],check=True)
    f=C.CDLL(str(so)).radeon_fw_inflate
    f.argtypes=[C.c_void_p,C.c_size_t,C.c_void_p,C.c_size_t,C.c_uint32]; f.restype=C.c_int
    def run(blob, size, crc, expect=None):
        buf=C.create_string_buffer(b'\xa5'*(size+32),size+32)
        rc=f(blob,len(blob),C.byref(buf,16),size,crc)
        assert buf.raw[:16]==buf.raw[-16:]==b'\xa5'*16
        if expect is not None:
            assert rc==1 and buf.raw[16:-16]==expect
        return rc
    count=0
    for p in sorted(pathlib.Path('firmware/radeon').glob('*.bin')):
        raw=p.read_bytes(); blob=(pathlib.Path('firmware/packed')/(p.stem+'.deflate')).read_bytes(); crc=zlib.crc32(raw)
        run(blob,len(raw),crc,raw)
        assert not run(blob,len(raw),crc^1)
        assert not run(blob,len(raw)-1,crc)
        assert not run(blob,len(raw)+1,crc)
        assert not run(blob+b'\0',len(raw),crc)
        for end in (0,1,len(blob)//2,len(blob)-1): assert not run(blob[:end],len(raw),crc)
        count+=1
    for mode in (0,1,6,9):
        for strategy in (zlib.Z_DEFAULT_STRATEGY,zlib.Z_FIXED,zlib.Z_HUFFMAN_ONLY):
            for size in (1,32,1024,65537):
                raw=bytes(rng.randrange(16) for _ in range(size))
                z=zlib.compressobj(mode,zlib.DEFLATED,-15,8,strategy); blob=z.compress(raw)+z.flush()
                run(blob,size,zlib.crc32(raw),raw)
    for _ in range(3000):
        blob=bytes(rng.randrange(256) for _ in range(rng.randrange(1,100)))
        assert not run(blob,128,0)
    print(f'PASS: C decoder {count} original files byte-for-byte, 48 synthetic streams, truncation/CRC/size/trailing data, 3000 malformed inputs and output guards')
