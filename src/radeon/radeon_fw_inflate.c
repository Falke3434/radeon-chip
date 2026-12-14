/* SPDX-License-Identifier: MIT */
#include "radeon/radeon_fw_inflate.h"

struct bits { const uint8_t *p; size_t len, pos; unsigned buf, n; int bad; };
struct huff { unsigned short count[16], sym[288]; };
static unsigned get(struct bits *b, unsigned n)
{
    while (b->n < n) {
        if (b->pos == b->len) { b->bad = 1; return 0; }
        b->buf |= (unsigned)b->p[b->pos++] << b->n;
        b->n += 8;
    }
    unsigned v = b->buf & ((1u << n) - 1);
    b->buf >>= n; b->n -= n;
    return v;
}
/* Canonical Huffman tree; reject oversubscribed trees. Incomplete trees
 * are safe: decode returns failure for any missing code. */
static int build(struct huff *h, const uint8_t *lens, unsigned n)
{
    unsigned offs[16]; int left = 1;
    for (unsigned i=0;i<16;i++) h->count[i]=0;
    for (unsigned i=0;i<n;i++) {
        if (lens[i]>15) return 0;
        h->count[lens[i]]++;
    }
    offs[1]=0;
    for (unsigned i=1;i<=15;i++) {
        left=2*left-h->count[i]; if(left<0) return 0;
        if(i<15) offs[i+1]=offs[i]+h->count[i];
    }
    for(unsigned i=0;i<n;i++) if(lens[i]) h->sym[offs[lens[i]]++]=(unsigned short)i;
    return 1;
}
static int decode(struct bits *b, const struct huff *h)
{
    unsigned code=0, first=0, index=0;
    for(unsigned len=1;len<=15;len++) {
        code |= get(b,1);
        if(b->bad) return -1;
        unsigned n=h->count[len];
        if(code>=first && code-first<n) return h->sym[index+code-first];
        index+=n; first=(first+n)<<1; code<<=1;
    }
    return -1;
}
static int trees(struct bits *b, unsigned type, struct huff *lit, struct huff *dist)
{
    uint8_t lens[320]; unsigned nl=288, nd=32;
    if(type==1) {
        for(unsigned i=0;i<288;i++) lens[i]=i<144?8:i<256?9:i<280?7:8;
        for(unsigned i=288;i<320;i++) lens[i]=5;
    } else {
        static const uint8_t order[19]={16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15};
        struct huff code; uint8_t cl[19]={0};
        nl=get(b,5)+257; nd=get(b,5)+1; unsigned nc=get(b,4)+4;
        if(b->bad||nl>286||nd>32) return 0;
        for(unsigned i=0;i<nc;i++) cl[order[i]]=(uint8_t)get(b,3);
        if(b->bad||!build(&code,cl,19)) return 0;
        for(unsigned i=0;i<nl+nd;) {
            int v=decode(b,&code); unsigned run=1; uint8_t len;
            if(v<0) return 0;
            if(v<16) len=(uint8_t)v;
            else if(v==16) { if(!i) return 0; len=lens[i-1]; run=get(b,2)+3; }
            else { len=0; run=v==17?get(b,3)+3:get(b,7)+11; }
            if(b->bad||run>nl+nd-i) return 0;
            while(run--) lens[i++]=len;
        }
    }
    return lens[256] && build(lit,lens,nl) && build(dist,lens+nl,nd);
}
static uint32_t crc32_bytes(const uint8_t *p, size_t n)
{
    uint32_t c=0xffffffffu;
    while(n--) { c^=*p++; for(unsigned j=0;j<8;j++) c=(c>>1)^((0u-(c&1u))&0xedb88320u); }
    return ~c;
}
int radeon_fw_inflate(const uint8_t *src,size_t in_len,uint8_t *dst,size_t out_len,uint32_t expected_crc)
{
    static const unsigned short lb[29]={3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258};
    static const uint8_t le[29]={0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0};
    static const unsigned short db[30]={1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,1025,1537,2049,3073,4097,6145,8193,12289,16385,24577};
    struct bits b={src,in_len,0,0,0,0}; size_t pos=0; unsigned last;
    if(!src||!dst||!in_len||!out_len) return 0;
    do {
        last=get(&b,1); unsigned type=get(&b,2);
        if(b.bad||type==3) return 0;
        if(type==0) {
            (void)get(&b,b.n&7u);
            unsigned n=get(&b,16), inv=get(&b,16);
            if(b.bad||(n^inv)!=65535u||n>out_len-pos) return 0;
            while(n--) dst[pos++]=(uint8_t)get(&b,8);
            if(b.bad) return 0;
            continue;
        }
        struct huff lit,dist;
        if(!trees(&b,type,&lit,&dist)) return 0;
        for(;;) {
            int s=decode(&b,&lit);
            if(s<0||s>285) return 0;
            if(s==256) break;
            if(s<256) { if(pos==out_len) return 0; dst[pos++]=(uint8_t)s; continue; }
            unsigned len=lb[s-257]+get(&b,le[s-257]);
            int d=decode(&b,&dist);
            if(d<0||d>29) return 0;
            unsigned extra=d<4?0u:(unsigned)d/2-1;
            unsigned off=db[d]+get(&b,extra);
            if(b.bad||off>pos||len>out_len-pos) return 0;
            while(len--) { dst[pos]=dst[pos-off]; pos++; }
        }
    } while(!last);
    return !b.bad && pos==out_len && b.pos==in_len && crc32_bytes(dst,pos)==expected_crc;
}
