import sys,struct,random,os
sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
from emu import *
SH=os.path.join(os.path.dirname(os.path.abspath(__file__)),'..')+'/'
pf=load(SH+'cs_fill.s'); pc=load(SH+'cs_copy.s')
W3=4|(5<<3)|(6<<6)|(7<<9)|(4<<12)|(4<<15)
random.seed(2); bad=0
for t in range(20):
    pitch=random.choice([256,2048,7680]); bpp=random.choice([1,2,4])
    x=random.choice([0,4,8,12])//bpp*bpp if bpp<4 else random.randint(0,5)
    w=random.choice([4,8,64,68,260])//bpp
    if (x*bpp)%4 or (w*bpp)%4: continue
    h=3; y=1
    mem=Mem(0x80000); mem.b[:]=bytes(random.getrandbits(8) for _ in range(0x80000))
    ref=bytearray(mem.b)
    dw=w*bpp//4; pat=0xA1B2C3D4
    for gy in range(h):
        for gx in range((dw+63)//64):
            S=[0x1000,0,0xffffffff,W3,pitch,y*pitch+x*bpp,dw,pat,gx,gy]
            run(pf,S,[{0:i} for i in range(64)],mem,64)
    for r in range(h):
        for i in range(dw):
            ref[0x1000+(y+r)*pitch+x*bpp+4*i:0x1000+(y+r)*pitch+x*bpp+4*i+4]=struct.pack('<I',pat)
    if mem.b!=ref: bad+=1; print('fill bad',pitch,bpp,x,w)
    # copy
    mem=Mem(0x80000); mem.b[:]=bytes(random.getrandbits(8) for _ in range(0x80000)); ref=bytearray(mem.b)
    sx=x; sb=0x40000; db=0x1000
    for gy in range(h):
        for gx in range((dw+63)//64):
            S=[db,0,0xffffffff,W3, sb,0,0xffffffff,W3, pitch,pitch, y*pitch+x*bpp, y*pitch+sx*bpp, dw, gx,gy]
            run(pc,S,[{0:i} for i in range(64)],mem,64)
    for r in range(h):
        o=(y+r)*pitch+x*bpp
        ref[db+o:db+o+dw*4]=ref[sb+(y+r)*pitch+sx*bpp:sb+(y+r)*pitch+sx*bpp+dw*4]
    if mem.b!=ref: bad+=1; print('copy bad',pitch,bpp,x,w)
print('cs bad',bad)
