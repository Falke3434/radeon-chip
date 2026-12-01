# Minimal per-lane interpreter of the GCN assembly text used in tools/shaders
import struct, re, math, os
def f2u(f): return struct.unpack('<I',struct.pack('<f',f))[0]
def u2f(u): return struct.unpack('<f',struct.pack('<I',u&0xffffffff))[0]
INL={'1.0':f2u(1.0),'-1.0':f2u(-1.0),'0.5':f2u(0.5),'-0.5':f2u(-0.5),'2.0':f2u(2.0)}
def load(path):
    out=[]; d=os.path.dirname(path)
    for l in open(path):
        l=l.split('//')[0].strip()
        if not l: continue
        if l.startswith('.include'):
            out+=load(os.path.join(d,l.split('"')[1])); continue
        out.append(l)
    return out
class Lane: pass
def run(prog, sgpr_init, vgpr_init, mem, nlanes=1):
    # mem: dict-like bytearray accessor: mem.read(addr,n) mem.write(addr,bytes)
    labels={}; ins=[]
    for l in prog:
        if l.endswith(':'): labels[l[:-1]]=len(ins); continue
        ins.append(l)
    S=[0]*128; S[:len(sgpr_init)]=sgpr_init
    V=[[0]*64 for _ in range(nlanes)]
    for ln,vi in enumerate(vgpr_init):
        for k,v in vi.items(): V[ln][k]=v
    exec_=[True]*nlanes; scc=0; vcc=[0]*nlanes; exports=[None]*nlanes
    pc=0
    def sreg(t):
        t=t.strip()
        if t in INL: return INL[t]
        if re.match(r'^-?(0x[0-9a-f]+|\d+)$',t): return int(t,0)&0xffffffff
        m=re.match(r'^s(\d+)$',t); 
        if m: return S[int(m.group(1))]
        raise Exception('sop '+t)
    def vop(t,ln):
        t=t.strip()
        m=re.match(r'^v(\d+)$',t)
        if m: return V[ln][int(m.group(1))]
        return sreg(t)
    def rng(t):
        m=re.match(r'^[sv]\[(\d+):(\d+)\]$',t.strip()); return int(m.group(1)),int(m.group(2))
    def vbuf(base):
        lo=S[base]; hi=S[base+1]&0xffff; addr=lo|(hi<<32); w3=S[base+3]
        sel=[(w3>>(3*i))&7 for i in range(4)]; fmt=(w3>>15)&0xf; num=(w3>>12)&7
        return addr,sel,fmt,num
    steps=0
    while pc<len(ins):
        steps+=1; assert steps<100000
        l=ins[pc]; pc+=1
        op,_,rest=l.partition(' ')
        args=[a.strip() for a in re.split(r',(?![^\[]*\])',rest)] if rest else []
        mods=''
        if args and ' ' in args[-1] and not args[-1].startswith('s[') :
            parts=args[-1].split(); args[-1]=parts[0]; mods=' '.join(parts[1:])
        if op.startswith('s_'):
            if op=='s_endpgm': break
            if op=='s_waitcnt': continue
            if op=='s_branch': pc=labels[args[0]]; continue
            if op=='s_cbranch_scc1':
                if scc: pc=labels[args[0]]
                continue
            if op=='s_cbranch_scc0':
                if not scc: pc=labels[args[0]]
                continue
            if op=='s_cselect_b64':
                a_,_=rng(args[0]); b_,_=rng(args[1]); c_,_=rng(args[2])
                src=b_ if scc else c_; S[a_]=S[src]; S[a_+1]=S[src+1]; continue
            if op=='s_and_b64':
                m_,_=rng(args[2])
                if args[0]=='exec' and args[1]=='exec':
                    exec_=[e and bool((S[m_]>>i)&1) for i,e in enumerate(exec_)]
                    continue
                raise Exception('unk '+l)
            if op=='s_bitcmp1_b32':
                scc=int((sreg(args[0])>>(sreg(args[1])&31))&1); continue
            if op=='s_cbranch_execz':
                if not any(exec_): pc=labels[args[0]]
                continue
            d=int(args[0][1:]) if args[0].startswith('s') and '[' not in args[0] else None
            if op.startswith('s_load_dword'):
                n={'s_load_dword':1,'s_load_dwordx2':2,'s_load_dwordx4':4,'s_load_dwordx8':8,'s_load_dwordx16':16}[op]
                r0,_=rng(args[0]) if '[' in args[0] else (int(args[0][1:]),0)
                b0,_=rng(args[1]); base=S[b0]|((S[b0+1]&0xffff)<<32); off=int(args[2],0)*4
                for i in range(n): S[r0+i]=struct.unpack('<I',mem.read(base+off+4*i,4))[0]
                continue
            if op=='s_mov_b64':
                a,_=rng(args[0]); b,_=rng(args[1]); S[a]=S[b]; S[a+1]=S[b+1]; continue
            if op=='s_mov_b32': S[d]=sreg(args[1])
            elif op=='s_and_b32': S[d]=sreg(args[1])&sreg(args[2]); scc=int(S[d]!=0)
            elif op=='s_or_b32': S[d]=sreg(args[1])|sreg(args[2]); scc=int(S[d]!=0)
            elif op=='s_lshr_b32': S[d]=sreg(args[1])>>(sreg(args[2])&31)
            elif op=='s_lshl_b32': S[d]=(sreg(args[1])<<(sreg(args[2])&31))&0xffffffff
            elif op=='s_mul_i32': S[d]=(sreg(args[1])*sreg(args[2]))&0xffffffff
            elif op=='s_add_u32': S[d]=(sreg(args[1])+sreg(args[2]))&0xffffffff
            elif op=='s_bfe_u32':
                v=sreg(args[1]); c=sreg(args[2]); o=c&31; w=(c>>16)&0x7f
                S[d]=(v>>o)&((1<<w)-1)
            elif op=='s_cmp_eq_u32': scc=int(sreg(args[0])==sreg(args[1]))
            elif op=='s_cselect_b32': S[d]=sreg(args[1]) if scc else sreg(args[2])
            elif op=='s_and_saveexec_b64':
                exec_=[e and bool(vcc[i]) for i,e in enumerate(exec_)]
            else: raise Exception('unk '+l)
            continue
        if op=='exp':
            regs=re.findall(r'v\d+',rest)[:4]
            for ln in range(nlanes):
                if exec_[ln]: exports[ln]=[u2f(V[ln][int(r[1:])]) for r in regs]
            continue
        if op.startswith('v_cmp_') and op.endswith('_e64'):
            r0,_=rng(args[0]); S[r0]=0; S[r0+1]=0
        for ln in range(nlanes):
            if not exec_[ln]: continue
            def dv(): return int(args[0][1:])
            F=lambda t:u2f(vop(t,ln))
            if op=='v_mov_b32': V[ln][dv()]=vop(args[1],ln)
            elif op=='v_mac_f32': V[ln][dv()]=f2u(F(args[0])+F(args[1])*F(args[2]))
            elif op=='v_mul_f32': V[ln][dv()]=f2u(F(args[1])*F(args[2]))
            elif op=='v_add_f32':
                r=F(args[1])+F(args[2])
                if 'clamp' in mods: r=min(1.0,max(0.0,r))
                V[ln][dv()]=f2u(r)
            elif op=='v_sub_f32': V[ln][dv()]=f2u(F(args[1])-F(args[2]))
            elif op=='v_subrev_f32': V[ln][dv()]=f2u(F(args[2])-F(args[1]))
            elif op=='v_min_f32': V[ln][dv()]=f2u(min(F(args[1]),F(args[2])))
            elif op=='v_max_f32': V[ln][dv()]=f2u(max(F(args[1]),F(args[2])))
            elif op=='v_floor_f32': V[ln][dv()]=f2u(math.floor(F(args[1])))
            elif op=='v_cvt_i32_f32': V[ln][dv()]=int(F(args[1]))&0xffffffff
            elif op=='v_cvt_u32_f32': V[ln][dv()]=max(0,int(F(args[1])))&0xffffffff
            elif op in('v_max_i32','v_min_i32'):
                a=vop(args[1],ln); b=vop(args[2],ln)
                a=a-(1<<32) if a&0x80000000 else a; b=b-(1<<32) if b&0x80000000 else b
                V[ln][dv()]=(max(a,b) if op=='v_max_i32' else min(a,b))&0xffffffff
            elif op=='v_lshlrev_b32': V[ln][dv()]=(vop(args[2],ln)<<(vop(args[1],ln)&31))&0xffffffff
            elif op=='v_mul_u32_u24': V[ln][dv()]=((vop(args[1],ln)&0xffffff)*(vop(args[2],ln)&0xffffff))&0xffffffff
            elif op=='v_mad_u32_u24': V[ln][dv()]=((vop(args[1],ln)&0xffffff)*(vop(args[2],ln)&0xffffff)+vop(args[3],ln))&0xffffffff
            elif op=='v_add_i32': V[ln][dv()]=(vop(args[2],ln)+vop(args[3],ln))&0xffffffff
            elif op=='v_cmp_gt_u32': vcc[ln]=int(vop(args[1],ln)>vop(args[2],ln))
            elif op in ('v_cmp_ge_f32_e64','v_cmp_gt_f32_e64'):
                r0,_=rng(args[0]); x=F(args[1]); y=F(args[2])
                bit=int(x>=y) if op=='v_cmp_ge_f32_e64' else int(x>y)
                S[r0]=(S[r0]&~(1<<ln))|(bit<<ln); S[r0+1]=0
            elif op in ('buffer_load_format_xyzw','buffer_load_dword','buffer_store_dword'):
                addr,sel,fmt,num=vbuf(rng(args[2])[0]); off=vop(args[1],ln)
                a=addr+off
                if op=='buffer_load_dword':
                    V[ln][dv()]=struct.unpack('<I',mem.read(a,4))[0]
                elif op=='buffer_store_dword':
                    mem.write(a,struct.pack('<I',V[ln][int(args[0][1:])]))
                else:
                    assert fmt in (1,10) and num==0
                    nrec=S[rng(args[2])[0]+2]
                    if off>=nrec: b=bytes(4)
                    else: b=mem.read(a,4) if fmt==10 else mem.read(a,1)+bytes(3)
                    ch=[x/255.0 for x in b]
                    r0,_=rng(args[0])
                    for i in range(4):
                        s_=sel[i]; val=0.0 if s_==0 else 1.0 if s_==1 else ch[s_-4]
                        V[ln][r0+i]=f2u(val)
            else: raise Exception('unk '+l)
    return exports
class Mem:
    def __init__(s,n): s.b=bytearray(n)
    def read(s,a,n): return bytes(s.b[a:a+n])
    def write(s,a,d): s.b[a:a+len(d)]=d
