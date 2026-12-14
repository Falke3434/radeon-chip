/* Register-level mock tests. No real GPU or ATOM execution. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include "radeon/radeon_hw.h"
#include "radeon/radeon_cayman_blend.h"
#include "radeon/radeon_cayman_raster.h"
#include "radeon/radeon_cayman_vertex.h"
#include "radeon/radeon_cayman_mask.h"
#include "radeon/radeon_dce5_audio.h"
#include "radeon/radeon_dce5_route.h"
#include "radeon/radeon_telemetry.h"
static uint32 mock_regs[0x20000/4];
static unsigned fail_reg, writes;
static uint32 mock_se_disable[2];
static uint32 agp_top_mask, agp_bot_mask;
static BOOL internal_sensor = TRUE;
static uint32 mock_read(const struct RadeonState *rs, uint32 off)
{
    (void)rs;
    assert(off < sizeof(mock_regs) && !(off & 3));
    if(off==0x8950) return mock_se_disable[(mock_regs[0x802c/4]>>16)&1]<<16;
    return mock_regs[off/4];
}
static void mock_write(const struct RadeonState *rs, uint32 off, uint32 v)
{
    (void)rs;
    assert(off < sizeof(mock_regs) && !(off & 3));
    ++writes;
    if(off==fail_reg) return;
    if(off==0x0bd4) v &= 0x70073777u; /* DMIF readback in Cayman hardware log */
    if(off==0x2028) v &= agp_top_mask;
    if(off==0x202c) v &= agp_bot_mask;
    if(off==0x2034 || off==0x2038 || off==0x203c) v &= 0x0fffffffu;
    mock_regs[off/4]=v;
}
#define rad_rreg32 mock_read
#define rad_wreg32 mock_write
#include "../../src/radeon/radeon_cayman.c"
#undef rad_rreg32
#undef rad_wreg32
void radeon_log(const char *fmt, ...) { va_list args; va_start(args,fmt); vprintf(fmt,args); va_end(args); }
void radeon_udelay(unsigned long us) { (void)us; }
int radeon_num_crtc(enum radeon_family chip) { (void)chip; return 6; }
uint32 radeon_eg_crtc_offset(int crtc) { static const uint32 o[]={0,0xc00,0x9800,0xa400,0xb000,0xbc00}; return o[crtc]; }
BOOL radeon_atom_cayman_internal_thermal(struct RadeonState *rs) { (void)rs; return internal_sensor; }
static void reset(void)
{
    memset(mock_regs,0,sizeof(mock_regs)); mock_se_disable[0]=mock_se_disable[1]=0; fail_reg=0; writes=0; internal_sensor=TRUE;
    agp_top_mask=agp_bot_mask=0x0003ffffu; /* actual Cayman readback */
    mock_regs[0x2024/4]=0xf83ff800u;
    mock_regs[0x2c04/4]=0xf8000000u;
    mock_regs[CP_ME_CNTL/4]=0x14000000u;
    mock_regs[0x5490/4]=3;
    mock_regs[GENERAL_PWRMGT/4]=0x7604;
    mock_regs[NI_THERM_CTRL/4]=0x0619eb62u;
    mock_regs[NI_THERM_INT/4]=0xf100676fu;
    mock_regs[MC_ARB_RAMCFG/4]=0x252u;
    mock_regs[NI_THERM_STATUS/4]=104u<<16;
}
int main(void)
{
    {
        struct RadeonNIRasterView v;
        uint64 lo=0xf800000000ULL, hi=lo+0x1000000;
        assert(radeon_ni_pixel_view(lo+2,3840,1919,1080,2,lo,hi,&v));
        assert(v.x==1 && v.pitch==1920 && v.height==1080);
        assert(radeon_ni_pixel_view(lo+1,2048,17,3,1,lo,hi,&v) && v.x==1 && v.height==8);
        assert(!radeon_ni_pixel_view(lo+1,3840,17,3,2,lo,hi,&v));
        assert(!radeon_ni_pixel_view(lo+254,256,2,1,2,lo,hi,&v));
        assert(!radeon_ni_pixel_view(hi-256,256,1,1,2,lo,hi,&v));
        assert(!radeon_ni_pixel_view(lo,4352,1,1,2,lo,hi,&v));
        assert(radeon_ni_pixel_hwformat(NI_PIX_RAW8)==1 && radeon_ni_pixel_hwformat(NI_PIX_RAW16)==7);
        assert(radeon_ni_pixel_hwformat(NI_PIX_565BE)==8 && radeon_ni_pixel_hwformat(NI_PIX_555LE)==10);
        assert(radeon_ni_pixel_endian(NI_PIX_565BE)==1 && radeon_ni_pixel_endian(NI_PIX_565LE)==0);
        assert(radeon_ni_pixel_mask(NI_PIX_RAW8)==1 && radeon_ni_pixel_mask(NI_PIX_RAW16)==3);
        assert(((radeon_ni_pixel_cbinfo(NI_PIX_565BE)>>2)&63)==8);
        puts("Cayman packed pixel geometry/format tests PASS");
    }
    {
        uint32 fe[6]={0},be[6]={0},en[6]={0};
        fe[2]=1u<<24; fe[0]=(1u<<24)|1u; /* HDMI CRTC0, DVI CRTC1 */
        be[2]=(3u<<16)|(1u<<10); be[0]=(2u<<16)|(1u<<8);
        en[2]=en[0]=0x101;
        assert(radeon_dce5_stale_tmds(fe,be,en,2,0,0));
        assert(!radeon_dce5_stale_tmds(fe,be,en,2,0,2));
        assert(!radeon_dce5_stale_tmds(fe,be,en,2,0,3));
        be[0]|=1u<<10; assert(!radeon_dce5_stale_tmds(fe,be,en,2,0,0));
        be[0]=(2u<<16)|(1u<<8); fe[0]=1u<<24;
        assert(!radeon_dce5_stale_tmds(fe,be,en,2,0,0));
        fe[0]=(1u<<24)|1u; be[0]=(1u<<8); /* DP */
        assert(!radeon_dce5_stale_tmds(fe,be,en,2,0,0));
        be[0]=(2u<<16)|(1u<<8); en[0]=0xffffffffu;
        assert(!radeon_dce5_stale_tmds(fe,be,en,2,0,0));
        struct radeon_load_sample ls={0};
        radeon_load_add(&ls,0x80000000u,100);
        radeon_load_add(&ls,0,120);
        radeon_load_add(&ls,0xffffffffu,0xffffffffu);
        assert(ls.valid==2&&ls.busy==1&&ls.movement==1&&ls.intervals==1);
        assert(radeon_load_percent(&ls)==50);
        radeon_load_clear(&ls); assert(!ls.valid&&!ls.busy&&!ls.movement);
        assert(radeon_fan_curve(4500,4500,7400,9300,2400,6900,10000)==2400);
        assert(radeon_fan_curve(7400,4500,7400,9300,2400,6900,10000)==6900);
        assert(radeon_fan_curve(9300,4500,7400,9300,2400,6900,10000)==10000);
        assert(radeon_fan_curve(4900,4500,7400,9300,2400,6900,10000)==3020);
        assert(radeon_fan_curve(-100,4500,7400,9300,2400,6900,10000)==-1);
        assert(radeon_fan_curve(4900,7400,4500,9300,2400,6900,10000)==-1);
        puts("DCE5 route guards, load sampling and nominal fan curve PASS");
    }
    struct RadeonState rs={0};
    rs.chip=CHIP_CAYMAN; rs.mmio_base=1; rs.mmio_size=sizeof(mock_regs); rs.vram_size=0x40000000u;
    reset();
    assert(radeon_cayman_mc_aperture(&rs,0xf80fd20000ULL)==0);
    assert(mock_regs[0x2034/4]==0x0f800000u && mock_regs[0x2038/4]==0x0f83ffffu);
    assert(mock_regs[0x203c/4]==0x0f80fd20u && mock_regs[0x2024/4]==0xf83ff800u);
    assert(mock_regs[0x2028/4]==0x0003ffffu && mock_regs[0x202c/4]==0x0003ffffu);
    assert(mock_regs[0x5490/4]==3 && mock_regs[0x20ac/4]==0);
    reset(); agp_top_mask=agp_bot_mask=0x00ffffffu;
    assert(radeon_cayman_mc_aperture(&rs,0xf80fd20000ULL)==0);
    reset(); agp_top_mask=agp_bot_mask=0x0fffffffu;
    assert(radeon_cayman_mc_aperture(&rs,0xf80fd20000ULL)==0);
    reset(); agp_top_mask=0x0003fffeu;
    assert(radeon_cayman_mc_aperture(&rs,0xf80fd20000ULL)==-1);
    assert(mock_regs[0x2028/4]==0 && mock_regs[0x202c/4]==0 && mock_regs[0x2034/4]==0);
    reset(); agp_bot_mask=0x00ffffffu;
    assert(radeon_cayman_mc_aperture(&rs,0xf80fd20000ULL)==-1);
    assert(mock_regs[0x2028/4]==0 && mock_regs[0x202c/4]==0);
    reset(); fail_reg=0x2028;
    assert(radeon_cayman_mc_aperture(&rs,0xf80fd20000ULL)==-1);
    assert(mock_regs[0x2028/4]==0 && mock_regs[0x202c/4]==0);
    reset(); fail_reg=0x2034;
    assert(radeon_cayman_mc_aperture(&rs,0xf80fd20000ULL)==-1);
    assert(mock_regs[0x2034/4]==0 && mock_regs[0x2038/4]==0 && mock_regs[0x2028/4]==0);
    assert(mock_regs[0x5490/4]==3 && mock_regs[0x20ac/4]==0);
    reset(); rs.shared=TRUE;
    assert(radeon_cayman_mc_aperture(&rs,0xf80fd20000ULL)==-1 && writes==0);
    assert(radeon_cayman_thermal_enable(&rs)==-1 && writes==0); rs.shared=FALSE;
    reset(); mock_regs[0x6e70/4]=1;
    assert(radeon_cayman_mc_aperture(&rs,0xf80fd20000ULL)==-1 && writes==0);
    reset();
    assert(radeon_cayman_thermal_enable(&rs)==0);
    assert(mock_regs[GENERAL_PWRMGT/4]==0x7600);
    assert((mock_regs[NI_THERM_CTRL/4]&NI_THERM_SRC_MASK)==2);
    assert(((mock_regs[NI_THERM_CTRL/4]&NI_THERM_LIMIT_MASK)>>14)==90);
    assert((mock_regs[NI_THERM_CTRL/4]&~(NI_THERM_SRC_MASK|NI_THERM_LIMIT_MASK))==(0x0619eb62u&~(NI_THERM_SRC_MASK|NI_THERM_LIMIT_MASK)));
    reset(); internal_sensor=FALSE;
    assert(radeon_cayman_thermal_enable(&rs)==-1 && writes==0);
    reset(); mock_regs[NI_THERM_STATUS/4]=0x200u<<16;
    assert(radeon_cayman_thermal_enable(&rs)==-1 && writes==0);
    reset(); mock_regs[NI_THERM_STATUS/4]=182u<<16;
    assert(radeon_cayman_thermal_enable(&rs)==-1 && !(mock_regs[GENERAL_PWRMGT/4]&4));
    reset(); fail_reg=GENERAL_PWRMGT;
    assert(radeon_cayman_thermal_enable(&rs)==-1 && mock_regs[NI_THERM_CTRL/4]==0x0619eb62u);
    reset(); fail_reg=NI_THERM_INT;
    assert(radeon_cayman_thermal_enable(&rs)==-1 && mock_regs[NI_THERM_CTRL/4]==0x0619eb62u);
    reset(); assert(radeon_cayman_thermal_enable(&rs)==0);
    assert(mock_regs[NI_THERM_INT/4]==0xf1005a6fu);
    struct RadeonCaymanTiling t;
    assert(radeon_cayman_decode_tiling(0x02011003,0x252,&t));
    assert(t.tile_config==0x23 && t.pipes==8 && t.banks==16 && t.interleave_bytes==256 && t.row_kb==1 && t.shader_engines==2);
    assert(!radeon_cayman_decode_tiling(0xffffffffu,0x252,&t));
    assert(!radeon_cayman_decode_tiling(0x02011003,0xffffffffu,&t));
    uint32 gb=0;
    assert(radeon_cayman_mc_geometry(0x02011003,0x252,&gb) && gb==0x12011013);
    assert(radeon_cayman_mc_geometry(0x02011003,0x012,&gb) && gb==0x02011003);
    assert(!radeon_cayman_mc_geometry(0x02011003,0xffffffffu,&gb));
    assert(!radeon_cayman_mc_geometry(0x02011003,0,&gb));
    assert(radeon_cayman_decode_tiling(0x12011013,0x252,&t) && t.tile_config==0x1123);
    assert(radeon_cayman_surface_valid(0x1123,1,0x2000,128,8));
    assert(!radeon_cayman_surface_valid(0x1123,1,0x2100,128,8));
    assert(!radeon_cayman_surface_valid(0x1123,1,0x2000,64,8));
    assert(radeon_cayman_surface_valid(0x1123,0,0x2100,64,8));
    assert(radeon_cayman_surface_valid(0x1123,2,0x2000,128,8));
    assert(radeon_cayman_packed_pitch(64)==512 && radeon_cayman_packed_height(7)==8);
    assert(radeon_cayman_packed_pitch(128)==512 && radeon_cayman_packed_height(16)==16);
    assert(radeon_cayman_packed_pitch(129)==1024 && radeon_cayman_packed_height(9)==16);
    assert(!radeon_cayman_packed_pitch(2049) && !radeon_cayman_packed_height(0));
    { unsigned seen[1024]={0};
      for(unsigned y=0;y<8;y++) for(unsigned x=0;x<128;x++) {
          unsigned j=radeon_cayman_pixel_index(2,128,x,y);
          assert(j<1024 && !seen[j]++);
      }
      assert(radeon_cayman_pixel_index(2,128,4,0)==8);
      assert(radeon_cayman_pixel_index(2,128,0,1)==4);
      assert(radeon_cayman_pixel_index(2,128,8,0)==64);
    }
    reset(); assert(radeon_cayman_gpu_init(&rs)==0);
    assert(rs.cayman_active_simds==24);
    assert(mock_regs[GB_ADDR_CONFIG/4]==0x12011013 && mock_regs[HDP_ADDR_CONFIG/4]==0x12011013);
    assert(mock_regs[DMIF_ADDR_CONFIG/4]==0x10011013);
    assert(mock_regs[DMA_TILING_CONFIG/4]==0x12011013 && mock_regs[(DMA_TILING_CONFIG+DMA1_REGISTER_OFFSET)/4]==0x12011013);
    assert(rs.cayman_tiling_valid && rs.cayman_tile_config==0x1123 && rs.cayman_backend_map==0x76543210u);
    assert(rs.cayman_topo_valid && rs.cayman_topo_gb==0x12011013u && rs.cayman_topo_ram==0x252u);
    assert(rs.cayman_topo_simd[0]==0xfffu && rs.cayman_topo_simd[1]==0xfffu);
    assert(rs.cayman_topo_rb[0]==15 && rs.cayman_topo_rb[1]==15);
    reset(); mock_se_disable[0]=1; mock_se_disable[1]=2;
    assert(radeon_cayman_gpu_init(&rs)==0 && rs.cayman_active_simds==22);
    assert(rs.cayman_topo_valid && rs.cayman_topo_simd[0]==0xffeu && rs.cayman_topo_simd[1]==0xffdu);
    reset(); fail_reg=GB_ADDR_CONFIG;
    assert(radeon_cayman_gpu_init(&rs)==-1 && !rs.cayman_tiling_valid && !rs.cayman_topo_valid);
    assert(mock_regs[HDP_ADDR_CONFIG/4]==0 && mock_regs[DMIF_ADDR_CONFIG/4]==0 && mock_regs[DMA_TILING_CONFIG/4]==0);
    reset(); mock_regs[0x6e70/4]=1;
    assert(radeon_cayman_gpu_init(&rs)==0 && !rs.cayman_tiling_valid && !rs.cayman_topo_valid && writes==0);
    reset(); rs.shared=TRUE;
    assert(radeon_cayman_gpu_init(&rs)==-1 && writes==0); rs.shared=FALSE;
    /* Real embedded SMC image, not a synthetic successful header. */
    static uint8 smc[0x79ec];
    FILE *f=fopen("firmware/radeon/CAYMAN_smc.bin","rb");
    assert(f && fread(smc,1,sizeof(smc),f)==sizeof(smc) && fgetc(f)==EOF); fclose(f);
    assert(radeon_cayman_smc_validate(smc,sizeof(smc)));
    assert(!radeon_cayman_smc_validate(smc,sizeof(smc)-1));
    smc[8]=0xff; assert(!radeon_cayman_smc_validate(smc,sizeof(smc)));
    { const uint8 s[]={128,200,60,80}, d[]={64,20,100,40}; uint32 b;
      for(unsigned op=0;op<15;op++) {
          assert(radeon_ni_pd_blend(op,FALSE,&b) && (b&0x60000000u)==0x60000000u);
          assert(radeon_ni_pd_blend(op,TRUE,&b));
          assert(radeon_ni_pd_channel(op,TRUE,s,d,0)==64);
      }
      assert(!radeon_ni_pd_blend(15,FALSE,&b));
      assert(radeon_ni_pd_channel(1,FALSE,s,d,0)==128);
      assert(radeon_ni_pd_channel(1,FALSE,s,d,1)==100);
      assert(radeon_ni_pd_channel(3,FALSE,s,d,0)==160);
      assert(radeon_ni_pd_channel(3,TRUE,s,d,1)==110);
    }
    /* Exhaustive minterm truth tables over all source/destination bytes.
     * A separate per-bit evaluator checks the word-parallel reference. */
    for(unsigned op=0;op<16;op++) for(unsigned a=0;a<256;a++) for(unsigned b=0;b<256;b++) {
        unsigned expect=0;
        for(unsigned k=0;k<8;k++) expect|=((op>>((((a>>k)&1)*2)+((b>>k)&1)))&1)<<k;
        assert(radeon_ni_rop_byte(op,a,b)==expect);
    }
    for(unsigned bpp=1;bpp<=4;bpp*=2) for(unsigned dm=0;dm<4;dm++) for(unsigned set=0;set<2;set++) {
        uint8 p[4]={0},m[4]={0};
        BOOL jam2=(dm&1)!=0,comp=(dm&2)!=0;
        uint32 fg=0x9a12b345u,bg=0x32d4e678u;
        radeon_ni_mono_pixel(p,m,bpp,set,jam2,comp,fg,bg);
        for(unsigned k=0;k<bpp;k++) for(unsigned d=0;d<256;d++) {
            uint8 pen=(uint8)((set?fg:jam2?bg:0)>>(8*(bpp-1-k)));
            uint8 expect=comp?(d^pen):(set||jam2)?pen:d;
            uint8 actual=comp?radeon_ni_rop_byte(6,p[k],d):jam2?p[k]:(d&m[k])|p[k];
            assert(actual==expect);
        }
    }
    puts("test_cayman_raster: 16 exhaustive ROPs and mono pen/mask logic PASS");
    {
        struct RadeonNIRasterView v;
        uint64 b=0xf800000000ULL,e=b+0x100000;
        assert(radeon_ni_raster_view(b+268,768,17,3,b,e,&v));
        assert(v.base==b+256 && v.x==3 && v.pitch==192 && v.height==8);
        assert(radeon_ni_raster_view(b+12,320,64,7,b,e,&v));
        assert(v.x==3 && v.pitch==80 && v.height==8);
        assert(!radeon_ni_raster_view(b+1,512,16,1,b,e,&v));
        assert(!radeon_ni_raster_view(b+252,256,2,1,b,e,&v));
        assert(!radeon_ni_raster_view(b+256,260,16,1,b,e,&v));
        assert(!radeon_ni_raster_view(e-256,512,16,1,b,e,&v));
        assert(!radeon_ni_raster_view(b,512,16,2049,b,e,&v));
        assert(!radeon_ni_raster_view(b,0,16,1,b,e,&v));
        assert(NI_RASTER_CONST_BYTES==32768u);
        uint32 q=0; radeon_ni_store_be(&q,0x12345678u);
        const uint8 *a=(const uint8 *)&q;
        assert(a[0]==0x12 && a[1]==0x34 && a[2]==0x56 && a[3]==0x78);
    }
    puts("test_cayman_raster: direct geometry, staging reservation and BE stores PASS");
    {
        uint32 ratio;
        assert(radeon_dce5_codec_reg(0x25)==0x5f78);
        for(unsigned i=0;i<14;i++) assert(radeon_dce5_codec_reg(0x28+i)==0x5f84+i*4);
        assert(radeon_dce5_codec_reg(0x37)==0x5fe8);
        assert(radeon_dce5_codec_reg(0x38)==0x5fec);
        assert(radeon_dce5_codec_reg(0x54)==0x5e78);
        assert(!radeon_dce5_codec_reg(0x56) && !radeon_dce5_codec_reg(0x3a));
        assert(radeon_dce5_pin_control(0x00201311,TRUE)==0x8f201311);
        assert(radeon_dce5_pin_control(0xff201311,FALSE)==0x70201311);
        const uint32 clocks[]={25175,47999,48000,95999,96000,148500,191999,192000};
        const uint32 ratios[]={0,0,1,1,2,2,2,3};
        for(unsigned i=0;i<sizeof(clocks)/sizeof(clocks[0]);i++) {
            assert(radeon_dce5_dto_phase(clocks[i],&ratio)==(24000u<<ratios[i]));
            assert(ratio==ratios[i]);
            assert(radeon_dce5_dto_control(0xa5a5000f,ratio)==(0xa5a50000u|ratio));
        }
        puts("test_dce5_audio: direct endpoint offsets, pin masks and DTO ratios PASS");
    }
    {
        const float identity[12]={0,0,2,3, 0,16,2,19, 32,16,34,19};
        const float rotate[12]={0,0,16,0, 0,16,0,0, 32,16,0,32};
        const float scale[12]={0,0,0,0, 0,16,0,8, 32,16,16,8};
        float invalid[12]={0}; invalid[0]=9000;
        assert(radeon_ni_vertex_valid(identity) && radeon_ni_vertex_point(identity));
        assert(radeon_ni_vertex_point(rotate) && !radeon_ni_vertex_point(scale));
        assert(!radeon_ni_vertex_valid(invalid));
        struct RadeonNIVertexDraw p={0}; p.alpha=1.0f;
        for(unsigned i=0;i<52;i++) {
            p.op=radeon_ni_vertex_op(i/4); p.bil=(i&2)!=0; p.override_alpha=(i&1)!=0;
            assert(radeon_ni_vertex_mode(&p)==(1ULL<<i));
            assert(radeon_ni_vertex_needs_temp(&p)==(p.bil && !p.override_alpha));
            p.alpha=0.5f;
            assert(radeon_ni_vertex_temp_planes(&p)==(p.bil?2u:1u));
            assert(radeon_ni_vertex_mode(&p)==(1ULL<<i));
            p.alpha=1.0f;
        }
        puts("test_cayman_vertex: point transforms, range and 52 mode bits PASS");
    }
    {
        struct RadeonNIComposite p={0}; uint32 pitch,left,row; uint64 addr;
        p.mask_gpu=0xf801000000ULL; p.mask_bpp=1; p.mask_width=80; p.mask_pitch=80; p.mask_height=9;
        p.sw=63; p.sh=7; p.mask_x=1; p.mask_y=1;
        assert(radeon_ni_mask_crop_geometry(&p,&pitch,&addr,&left,&row));
        assert(pitch==512 && left==1 && row==64 && addr==p.mask_gpu+80);
        p.mask_x=3; p.sw=5;
        assert(radeon_ni_mask_crop_geometry(&p,&pitch,&addr,&left,&row) && left==3 && row==8);
        p.mask_width=79; p.mask_x=76; p.sw=3;
        assert(!radeon_ni_mask_crop_geometry(&p,&pitch,&addr,&left,&row)); /* no padding read */
        p.mask_x=-1; assert(!radeon_ni_mask_crop_geometry(&p,&pitch,&addr,&left,&row));
        p.mask_x=0; p.mask_y=8; assert(!radeon_ni_mask_crop_geometry(&p,&pitch,&addr,&left,&row));
        p.mask_y=0; p.mask_width=80; p.mask_bpp=4; p.mask_pitch=320; p.sw=64;
        assert(radeon_ni_mask_crop_geometry(&p,&pitch,&addr,&left,&row) && !left && row==256);
        puts("test_cayman_mask: cropped A8/ARGB, alignment and bounded row reads PASS");
    }
    puts("test_cayman_init: all passed"); return 0;
}
