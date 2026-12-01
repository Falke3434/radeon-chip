import random, struct, sys, os
sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
from emu import *
from test_comp import pack, pd, fac, code
SH=os.path.join(os.path.dirname(os.path.abspath(__file__)),'..')+'/'
prog=load(SH+'composite_m.s')
def run_case(op, solid, mask8, mask32, mod, ka, kb, dalpha, seed):
    random.seed(seed)
    mem=Mem(0x40000)
    S=[random.randrange(256) for _ in range(4)]   # A R G B bytes order: we store A,R,G,B
    D=[random.randrange(256) for _ in range(4)]
    M=random.randrange(256)
    col=[random.random() for _ in range(4)]     # r g b a solid colour
    c1=[random.random() for _ in range(4)]
    # source pixel (x=3,y=1) in A8R8G8B8, pitch 256
    mem.write(0x1000+1*256+3*4, bytes(S))
    mem.write(0x8000+5*4, bytes(D))
    # mask at (3+2, 1+1): 8-bit pitch 64 at 0x10000, or 32-bit pitch 256 at 0x12000 (alpha in byte 0)
    if mask8: mem.write(0x10000+2*64+5, bytes([M]))
    if mask32: mem.write(0x12000+2*256+5*4, bytes([M,1,2,3]))
    u=pack(op,0x1000,256,0x8000,256,1.0,1.0,-2.0,1.0,0,63,0,3,ka,kb,dalpha)
    if solid: u[2]=0     # num_records 0
    blk=u[:]
    if mask8:   mv=[0x10000,0,0xffffffff,(4<<9)|(1<<15)]; mp,mb=64,1; mx=(0x40,0x40)
    elif mask32:mv=[0x12000,0,0xffffffff,(4<<9)|(10<<15)]; mp,mb=256,4
    else:       mv=[0,0,0,(4<<9)|(1<<15)]; mp,mb=0,1
    blk+=mv+[mp,mb,2,1,63,63]
    mul=[0,0,0,0] if solid else (c1 if mod else [1,1,1,1])
    add=col if solid else [0,0,0,0]
    blk+=[f2u(x) for x in mul]+[f2u(x) for x in add]+[f2u(1.0 if (mask8 or mask32) else 0.0), 0]
    assert len(blk)==36
    for i,w in enumerate(blk): mem.write(0x20000+4*i, struct.pack('<I',w))
    ex=run(prog,[0x20000,0],[{2:f2u(5.5),3:f2u(0.5)}],mem)[0]
    # reference
    T=[S[1]/255,S[2]/255,S[3]/255,S[0]/255]
    T=[t*m+a for t,m,a in zip(T,mul,add)] if not solid else add[:]
    if mask8 or mask32: T[3]=M/255
    a=T[3]*ka+kb
    s=[T[0]*a,T[1]*a,T[2]*a,a]
    da=D[0]/255 if dalpha else 1.0
    d=[D[1]/255*da,D[2]/255*da,D[3]/255*da,da]
    Fs=fac(pd[op][0],a,da); Fd=fac(pd[op][1],a,da)
    x=[p*Fs for p in s]; y=[q*Fd for q in d]
    want=[max(i,j) for i,j in zip(x,y)] if op==13 else [min(i,j) for i,j in zip(x,y)] if op==14 else [min(1,i+j) for i,j in zip(x,y)]
    return max(abs(p-q) for p,q in zip(ex,want)), ex, want
bad=0; n=0
for op in range(15):
  for solid,m8,m32,mod in [(1,1,0,0),(1,0,0,0),(0,1,0,0),(0,0,1,0),(0,0,0,1),(0,1,0,1),(1,0,1,0)]:
    for dal in (True,False):
      for ka,kb in [(1.0,0.0),(0.5,0.0),(0.0,0.75)]:
        n+=1
        e,ex,w=run_case(op,solid,m8,m32,mod,ka,kb,dal,n)
        if e>1e-5: bad+=1; print(op,solid,m8,m32,mod,dal,ka,kb,ex,w)
print('masked composite cases',n,'bad',bad)
