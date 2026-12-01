import random, struct, sys, os
sys.path.insert(0,os.path.dirname(os.path.abspath(__file__)))
from emu import *
SH=os.path.join(os.path.dirname(os.path.abspath(__file__)),'..')+'/'
pd=[(0,0),(1,0),(0,1),(1,5),(7,1),(6,0),(0,4),(7,0),(0,5),(6,5),(7,4),(7,5),(1,1),(1,1),(1,1)]
def code(t): return {1:1,4:1<<2,5:1|(2<<2),6:1<<4,7:1|(2<<4)}.get(t,0)
def fac(t,sa,da): return {0:0,1:1,4:sa,5:1-sa,6:da,7:1-da}[t]
def ref(op,S,D,dalpha):
    sa=S[3]; da=D[3] if dalpha else 1.0
    s=[S[0]*sa,S[1]*sa,S[2]*sa,sa]; d=[D[0]*da,D[1]*da,D[2]*da,da]
    fs,fd=pd[op]; Fs=fac(fs,sa,da); Fd=fac(fd,sa,da)
    a=[x*Fs for x in s]; b=[x*Fd for x in d]
    if op==13: return [max(x,y) for x,y in zip(a,b)]
    if op==14: return [min(x,y) for x,y in zip(a,b)]
    return [min(1,max(0,x+y)) for x,y in zip(a,b)]
prog_n=load(SH+'composite_n.s'); prog_b=load(SH+'composite_b.s')
def pack(op,src,spitch,dst,dpitch,stepx,stepy,offx,offy,sx0,sx1,sy0,sy1,ka,kb,dalpha):
    ssel=[1,2,3,0]   # A8R8G8B8
    w3=(4+ssel[0])|((4+ssel[1])<<3)|((4+ssel[2])<<6)|((4+ssel[3])<<9)|(10<<15)
    ds=[1,2,3,0]
    sel=(4+ds[0])|((4+ds[1])<<3)|((4+ds[2])<<6)|((4+ds[3] if dalpha else 1)<<9)
    codes=code(pd[op][0])|(code(pd[op][1])<<6)
    comb=3 if op==13 else 2 if op==14 else 0
    return [src&0xffffffff,(src>>32)&0xffff,0xffffffff,w3,spitch,f2u(stepx),f2u(stepy),f2u(offx),f2u(offy),
            sx0|(sx1<<16),sy0|(sy1<<16),f2u(ka),f2u(kb),dst&0xffffffff,((dst>>32)&0xff)|(sel<<8)|(codes<<20),
            (dpitch//4)|(comb<<16)]
random.seed(1)
bad=0
for op in range(15):
  for dalpha in (True,False):
    for t in range(6):
        mem=Mem(0x20000)
        S=[random.random() for _ in range(4)]; D=[random.random() for _ in range(4)]
        if t==0: S[3]=1.0
        if t==1: S[3]=0.0
        q=lambda c:[round(x*255) for x in c]
        Sb=q(S); Db=q(D)
        # A8R8G8B8 memory bytes A,R,G,B
        mem.write(0x1000+4*3, bytes([Sb[3],Sb[0],Sb[1],Sb[2]]))
        mem.write(0x8000+4*5, bytes([Db[3],Db[0],Db[1],Db[2]]))
        sg=pack(op,0x1000,256,0x8000,256,1.0,1.0,-2.0,0.0,0,63,0,3,1.0,0.0,dalpha)
        ex=run(prog_n,sg,[{2:f2u(5.5),3:f2u(0.5)}],mem)[0]
        want=ref(op,[x/255 for x in Sb],[x/255 for x in Db],dalpha)
        if max(abs(a-b) for a,b in zip(ex,want))>1e-5:
            bad+=1; print('nearest op',op,dalpha,ex,want)
print('nearest bad',bad)
# bilinear: two texels, half way, op 3
bad=0
for op in range(15):
    mem=Mem(0x20000)
    t0=[0x80,0xFF,0x00,0x00]; t1=[0x40,0x00,0xFF,0x20]
    mem.write(0x1000, bytes([t0[0],t0[1],t0[2],t0[3]]))
    mem.write(0x1004, bytes([t1[0],t1[1],t1[2],t1[3]]))
    Db=[0x20,0x40,0x60,0xFF]
    mem.write(0x8000, bytes([Db[3],Db[0],Db[1],Db[2]]))
    sg=pack(op,0x1000,256,0x8000,256,1.0,1.0,0.5,0.0,0,1,0,0,1.0,0.0,True)
    ex=run(prog_b,sg,[{2:f2u(0.5),3:f2u(0.5)}],mem)[0]
    # premultiplied lerp
    def pm(t): a=t[0]/255; return [t[1]/255*a,t[2]/255*a,t[3]/255*a,a]
    s=[(x+y)/2 for x,y in zip(pm(t0),pm(t1))]
    sa=s[3]; da=1.0; d=[Db[0]/255,Db[1]/255,Db[2]/255,1.0]
    fs,fd=pd[op]; Fs=fac(fs,sa,da); Fd=fac(fd,sa,da)
    a=[x*Fs for x in s]; b=[x*Fd for x in d]
    want=[max(x,y) for x,y in zip(a,b)] if op==13 else [min(x,y) for x,y in zip(a,b)] if op==14 else [min(1,x+y) for x,y in zip(a,b)]
    if max(abs(p-q) for p,q in zip(ex,want))>1e-5: bad+=1; print('bil',op,ex,want)
print('bilinear bad',bad)
