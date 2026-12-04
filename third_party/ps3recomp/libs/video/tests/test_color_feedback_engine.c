/* Production binding/descriptor/lifetime checks; synthetic addresses only. */
#define main engine_retention_main
#include "test_rsx_draw_engine.c"
#undef main
#include "rsx_draw_engine.c"
static rsx_draw_backend feedback_backend;
static unsigned checks, failures, copies;
static u32 source_seen, snapshot_seen;
static int fail_copy, fail_view;
#define T(c,msg) do{checks++;if(!(c)){failures++;fprintf(stderr,"FAIL %s\n",msg);}}while(0)
static u32 snapshot(void* user,u32 src){(void)user;copies++;source_seen=src;return fail_copy?0:(snapshot_seen=stub_handle());}
static u32 view(void* user,u32 src,u32 remap,u32 fmt){return fail_view?0:stub_surface_view(user,src,remap,fmt);}
static void up(void){engine_up();feedback_backend=g_stub_backend;rsx_draw_engine_set_backend(&feedback_backend);copies=0;fail_copy=fail_view=0;feedback_backend.color_snapshot=snapshot;feedback_backend.surface_view=view;m(M_SURFACE_FORMAT,0x148);m(M_COLOR_A_PITCH,1024);bind_texture_unit(RSX_LOCATION_LOCAL,0x40000);m(M_TEX_UNIT+0x18,(256<<16)|256);m(0x1840,1024);}
static void down(void){engine_down();feedback_backend.color_snapshot=NULL;feedback_backend.surface_view=stub_surface_view;}
static unsigned rect_copies; static u32 rect_w, rect_h, rect_fw, rect_fh;
static u32 rect_seen, rect_src;
static unsigned region_copies; static u32 region_x, region_y, region_w, region_h;
static u32 region_src;
static u32 snap_region(void* user,u32 src,u32 x,u32 y,u32 w,u32 h,u32 fw,u32 fh){(void)user;(void)fw;(void)fh;region_src=src;region_copies++;region_x=x;region_y=y;region_w=w;region_h=h;return stub_handle();}
static u32 snap_rect(void* user,u32 src,u32 w,u32 h,u32 fw,u32 fh){(void)user;rect_src=src;rect_copies++;rect_w=w;rect_h=h;rect_fw=fw;rect_fh=fh;return rect_seen=stub_handle();}
static unsigned cube_copies; static u32 cube_faces[6], cube_w, cube_fw;
/* color_target_copy (overlapping surfaces): every copy the engine asks for, in order. */
typedef struct { u32 dst, dx, dy, src, sx, sy, w, h; } ovl_copy;
static ovl_copy ovl[16]; static unsigned n_ovl;
static int ovl_copy_fn(void* user,u32 dst,u32 dx,u32 dy,u32 src,u32 sx,u32 sy,u32 w,u32 h,u32 dfw,u32 dfh,u32 sfw,u32 sfh){(void)user;(void)dfw;(void)dfh;(void)sfw;(void)sfh;if(n_ovl<16)ovl[n_ovl]=(ovl_copy){dst,dx,dy,src,sx,sy,w,h};n_ovl++;return 1;}
static unsigned n_mips_calls; static u32 mips_levels, mips_src, mips_rects[16][4];
static u32 snap_mips(void* user,u32 src,u32 levels,const u32 (*rects)[4],u32 fw,u32 fh){(void)user;(void)fw;(void)fh;n_mips_calls++;mips_src=src;mips_levels=levels;memcpy(mips_rects,rects,sizeof(u32)*4*(levels<16?levels:16));return stub_handle();}
static u32 slot_handle(void){u32 tr[4];eng_current_target_set(tr);return g.surfaces[tr[0]].handle;}
static u32 snap_cube(void* user,const u32 faces[6],u32 w,u32 h,u32 fw,u32 fh){(void)user;(void)h;(void)fh;cube_copies++;memcpy(cube_faces,faces,sizeof cube_faces);cube_w=w;cube_fw=fw;return stub_handle();}
static char a2c_ps[65536];
static u32 refused_pipeline(void* u,const char* vs,const char* ps,const rsx_be_render_state* rs,const rsx_vertex_layout_plan* l,u32 stride,rsx_be_format f,u32 n){(void)u;(void)vs;(void)ps;(void)rs;(void)l;(void)stride;(void)f;(void)n;return 0;}
static u32 a2c_pipeline(void* u,const char* vs,const char* ps,const rsx_be_render_state* rs,const rsx_vertex_layout_plan* l,u32 stride,rsx_be_format f,u32 n){snprintf(a2c_ps,sizeof a2c_ps,"%s",ps);return stub_pipeline_create(u,vs,ps,rs,l,stride,f,n);}
static void rejection(u32 method,u32 value){up();m(method,value);draw_triangle();T(!stub.n_draw&&copies==0,"unsupported layout rejects before draw or copy");down();}
int main(void){vm_base=calloc(1,GUEST_BYTES);ppu_vm_size=GUEST_BYTES;
 up();draw_triangle();T(copies==1&&stub.n_draw==1,"own target snapshots before emitted draw");T(source_seen==stub.bound_surface&&snapshot_seen==stub.bound_tex[0]&&source_seen!=snapshot_seen,"own target binds distinct copied texture");T(stub.n_texture_create==0,"own target avoids stale guest upload");u32 prior=snapshot_seen;draw_triangle();T(copies==2&&snapshot_seen!=prior&&!stub.alive[prior],"next draw has fresh copy and retires old one");u32 last=snapshot_seen;down();T(!stub.alive[last],"shutdown releases last copy");
 up();m(M_COLOR_A_OFFSET,0x50000);draw_triangle();T(copies==0&&stub.n_texture_create==1,"other address unchanged guest upload");down();
 up();m(M_CONTEXT_DMA_COLOR_A,DMA_MAIN);draw_triangle();T(copies==0&&stub.n_texture_create==1,"other location unchanged guest upload");down();
 up();m(M_TEX_UNIT+0x0C,0);draw_triangle();T(copies==0&&stub.n_draw==1,"disabled unit never snapshots");down();
 up();feedback_backend.color_snapshot=NULL;draw_triangle();T(copies==0&&stub.n_texture_create==1&&stub.n_draw==1,"absent callback preserves legacy fallback");down();
 up();fail_copy=1;draw_triangle();T(copies==1&&!stub.n_draw,"failed copy rejects and no emitted draw");down();
 up();fail_view=1;draw_triangle();T(copies==1&&!stub.n_draw,"failed view rejects and no emitted draw");down();
 up();draw_triangle();prior=snapshot_seen;m(M_SURFACE_CLIP_H,128<<16);m(M_COLOR_A_PITCH,512);m(M_TEX_UNIT+0x18,(128<<16)|256);m(0x1840,512);draw_triangle();T(copies==2&&!stub.alive[prior]&&stub.n_draw==2,"resize releases copied target before replacement");down();
 rejection(M_SURFACE_FORMAT,0x143);rejection(M_SURFACE_FORMAT,0x248);rejection(M_TEX_UNIT+0x18,(128<<16)|256);rejection(0x1840,512);rejection(0x1840,2048);rejection(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0x85<<8)|(1<<16));rejection(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(1<<4)|(0xA5<<8)|(1<<16));rejection(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xA5<<8)|(2<<16));rejection(M_TEX_UNIT+4,1|4|TEX_BORDER_COLOR|(2<<4)|(0xA5<<8)|(1<<16));rejection(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xAC<<8)|(1<<16));rejection(0x1840,1024|(2<<20));
 /* Direct production binding: two referenced units share one per-draw copy. */
 up();u32 targets[4];u32 nt=eng_current_target_set(targets);for(u32 a=0;a<0x20;a+=4)m(M_TEX_UNIT+0x20+a,rsx_dsp_reg(&g.rsx,M_TEX_UNIT+a));m(0x1844,1024);u32 tx[16]={0};rsx_be_sampler_desc ss[16]={0};T(sink_bind_textures(targets,nt,ENG_INVALID,3,tx,ss)==3&&copies==1&&tx[0]==tx[1],"two units reuse one immutable copy in a draw");memset(tx,0,sizeof tx);T(sink_bind_textures(targets,nt,ENG_INVALID,0,tx,ss)==0&&copies==1,"unused enabled units make no copy");down();
 /* Each owned MRT gets its own immutable image. */
 up();m(M_COLOR_TARGET,CELL_GCM_SURFACE_TARGET_MRT1);m(M_CONTEXT_DMA_COLOR_B,DMA_LOCAL);m(M_COLOR_B_OFFSET,0x50000);m(0x021C,1024);for(u32 a=0;a<0x20;a+=4)m(M_TEX_UNIT+0x20+a,rsx_dsp_reg(&g.rsx,M_TEX_UNIT+a));m(0x1844,1024);m(M_TEX_UNIT+0x20,0x50000);nt=eng_current_target_set(targets);memset(tx,0,sizeof tx);T(nt==2&&sink_bind_textures(targets,nt,ENG_INVALID,3,tx,ss)==3&&copies==2&&tx[0]!=tx[1],"MRT feedback snapshots every owned member independently");down();
 up();feedback_backend.surface_view=NULL;draw_triangle();T(copies==1&&stub.n_draw==1&&stub.bound_tex[0]==snapshot_seen,"absent view allows identity copy");down();
 up();feedback_backend.surface_view=NULL;m(M_TEX_UNIT+0x10,0xAA6C);draw_triangle();T(copies==1&&!stub.n_draw,"absent remap view rejects instead of silently changing channels");down();
 /* A compressed texture over the current target is memory, not feedback. */
 up();m(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xA6<<8)|(1<<16));m(M_TEX_UNIT+0x18,(16<<16)|16);draw_triangle();T(copies==0&&stub.n_draw==1,"DXT1 at the target's offset uploads from memory instead of dropping the draw");down();
 /* Independently newer depth at the same address keeps its established route. */
 up();nt=eng_current_target_set(targets);u32 zs=eng_zdepth_get(RSX_LOCATION_LOCAL,0x40000,256,256);g.zdepths[zs].depth_serial=2;g.zdepths[zs].had_write=1;g.zdepths[zs].snapshot_valid=0;m(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xB0<<8)|(1<<16));memset(tx,0,sizeof tx);T(sink_bind_textures(targets,nt,ENG_INVALID,1,tx,ss)==1&&copies==0&&stub.n_depth_snapshot==1,"newer depth wins over own color metadata");down();
 /* The zeta is canvas-sized; the snapshot covers only the texture's region. */
 up();nt=eng_current_target_set(targets);zs=eng_zdepth_get(RSX_LOCATION_LOCAL,0x40000,256,256);g.zdepths[zs].depth_serial=2;g.zdepths[zs].had_write=1;g.zdepths[zs].snapshot_valid=0;m(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xB0<<8)|(1<<16));m(M_TEX_UNIT+0x18,(128<<16)|160);memset(tx,0,sizeof tx);T(g.zdepths[zs].w>128&&sink_bind_textures(targets,nt,ENG_INVALID,1,tx,ss)==1&&stub.snapshot_w==128&&stub.snapshot_h==160,"depth snapshot cropped to the sampled texture");down();
 /* Full physical layouts and matching formats, without reinterpretation. */
 const rsx_be_format f[]={RSX_BE_FMT_R8G8B8A8,RSX_BE_FMT_R16G16B16A16F,RSX_BE_FMT_R32G32B32A32F,RSX_BE_FMT_R32F};const u32 b[]={0xA5,0xBA,0xBB,0xBC},bp[]={4,8,16,4};for(unsigned i=0;i<4;i++){const u32 cf[4]={8,11,12,13};rsx_dsp_surface sf={.color_format=cf[i],.raster_type=1};eng_surface s={.w=128,.h=64,.fmt=f[i],.pitch=128*bp[i]};rsx_dsp_texture t={.format=b[i],.dimension=2,.width=128,.height=64,.mipmaps=1,.pitch=128*bp[i],.depth=1};T(eng_color_feedback_compatible(&s,&t,&sf),"compatible integer/float full physical layout");t.width=64;T(!eng_color_feedback_compatible(&s,&t,&sf),"logical width must not replace AA physical width");t.width=128;s.pitch=t.pitch=0;T(eng_color_feedback_compatible(&s,&t,&sf),"zero pitch means matching packed rows");s.pitch=t.pitch=128*bp[i]+64;T(eng_color_feedback_compatible(&s,&t,&sf),"matching padded pitch supported");}
 /* A smaller texture at the target's own address and pitch reads the target's top-left
  * rectangle: copied and bound when the backend can copy one, rejected on an AA target. */
 up();rect_copies=0;feedback_backend.color_snapshot_rect=snap_rect;m(M_TEX_UNIT+0x18,(128<<16)|64);draw_triangle();T(rect_copies==1&&rect_w==128&&rect_h==64&&rect_fw==256&&rect_fh==256&&copies==0&&stub.n_draw==1,"top-left rectangle of the own target is copied and bound");feedback_backend.color_snapshot_rect=NULL;down();
 up();rect_copies=0;feedback_backend.color_snapshot_rect=snap_rect;m(M_SURFACE_FORMAT,0x148|(3u<<12));m(M_TEX_UNIT+0x18,(128<<16)|64);draw_triangle();T(rect_copies==0&&!stub.n_draw,"antialiased target keeps rejecting rectangle reads");feedback_backend.color_snapshot_rect=NULL;down();
 /* The same for a colour surface that is not a target of the draw: a smaller texture at its
  * address reads its top-left rectangle, not the whole surface spread over the texture's
  * coordinates (GT6's page composites the left 465x536 of its 2048x2176 scratch, D87); a
  * texture of the surface's own size still binds the surface itself. */
 {up();feedback_backend.color_snapshot_rect=snap_rect;draw_triangle();u32 tr[4];eng_current_target_set(tr);const u32 src=g.surfaces[tr[0]].handle;
  m(M_COLOR_A_OFFSET,0x50000);rect_copies=0;copies=0;draw_triangle();T(rect_copies==0&&copies==0&&stub.n_draw==2&&s_bind_src[0]=='S',"a same-size texture of another surface binds that surface");
  m(M_TEX_UNIT+0x18,(128<<16)|64);draw_triangle();T(rect_copies==1&&rect_src==src&&rect_w==128&&rect_h==64&&rect_fw==256&&rect_fh==256&&copies==0&&stub.n_draw==3&&s_bind_src[0]=='s',"a smaller texture of another surface binds a copy of its top-left rectangle");
  feedback_backend.color_snapshot_rect=NULL;draw_triangle();T(stub.n_draw==4&&s_bind_src[0]=='S',"without a rectangle copy the surface is bound as before");down();}
 /* A linear texture whose address lies inside another colour surface, at its pitch, reads
  * that rectangle of the surface (GT6 reads row 324 of its FP16 scratch as a texture at
  * 0x02548000); at another pitch it stays a guest upload. */
 {up();feedback_backend.color_snapshot_region=snap_region;draw_triangle();m(M_COLOR_A_OFFSET,0x50000);region_copies=0;
  m(M_TEX_UNIT+0x00,0x40000+16*1024+32*4);m(M_TEX_UNIT+0x18,(64<<16)|32);unsigned before=stub.n_texture_create;draw_triangle();
  T(region_copies==1&&region_x==32&&region_y==16&&region_w==64&&region_h==32&&s_bind_src[0]=='i'&&stub.n_texture_create==before,"a texture inside another surface binds a copy of that rectangle");
  m(0x1840,512);draw_triangle();T(region_copies==1&&s_bind_src[0]=='G',"at another pitch it is a guest upload");
  feedback_backend.color_snapshot_region=NULL;m(0x1840,1024);draw_triangle();T(region_copies==1&&s_bind_src[0]=='G',"without the backend call it is a guest upload");down();}
 /* The reads inside a surface are counted, and only taken while the surface is what that
  * memory holds (review M-1): drawn in this frame or the last, and not yet stored to guest
  * memory; otherwise guest memory is the source. */
 {up();feedback_backend.color_snapshot_region=snap_region;draw_triangle();u32 tr[4];eng_current_target_set(tr);const u32 inner=tr[0];m(M_COLOR_A_OFFSET,0x50000);region_copies=0;
  m(M_TEX_UNIT+0x00,0x40000+16*1024+32*4);m(M_TEX_UNIT+0x18,(64<<16)|32);draw_triangle();T(region_copies==1&&s_bind_src[0]=='i'&&g.reads_i==1,"a read inside a surface is counted");
  g.frames+=2;draw_triangle();T(region_copies==1&&s_bind_src[0]=='G'&&g.reads_i_stale==1,"a surface not drawn in this frame or the last is left to guest memory, and counted");
  g.surfaces[inner].write_frame=g.frames;g.surfaces[inner].guest_dirty=0;draw_triangle();T(region_copies==1&&s_bind_src[0]=='G'&&g.reads_i_in_step==1,"a surface already stored to guest memory is left to guest memory, and counted");
  g.surfaces[inner].guest_dirty=1;draw_triangle();T(region_copies==2&&s_bind_src[0]=='i'&&g.reads_i==2,"drawn and not stored, it is read again");down();}
 /* GT6's own case (review M-2): an FP16 surface at pitch 1024 (128 pixels a row) holds a
  * 64x32 FP16 tile at row 16, column 0; an RGBA8 texture there does not read it; and of two
  * surfaces holding the address the innermost wins. */
 {up();feedback_backend.color_snapshot_region=snap_region;m(M_SURFACE_FORMAT,0x14B);m(M_TEX_UNIT+0x00,0xA0000);draw_triangle();T(stub.n_draw==1,"the FP16 surface is drawn");u32 tr[4];eng_current_target_set(tr);const u32 fp16=g.surfaces[tr[0]].handle;m(M_COLOR_A_OFFSET,0x90000);region_copies=0;
  m(M_TEX_UNIT+0x00,0x40000+16*1024);m(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xBA<<8)|(1<<16));m(M_TEX_UNIT+0x18,(64<<16)|32);draw_triangle();
  T(region_copies==1&&region_src==fp16&&region_x==0&&region_y==16&&region_w==64&&region_h==32&&s_bind_src[0]=='i',"an FP16 tile at a row of an FP16 surface binds that rectangle");
  m(M_TEX_UNIT+0x18,(129<<16)|32);draw_triangle();T(region_copies==1&&s_bind_src[0]=='G',"an FP16 tile wider than the pitch holds is a guest upload");
  m(M_TEX_UNIT+0x18,(64<<16)|32);m(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xA5<<8)|(1<<16));draw_triangle();T(region_copies==1&&s_bind_src[0]=='G',"an RGBA8 texture inside an FP16 surface is a guest upload");down();}
 {up();feedback_backend.color_snapshot_region=snap_region;draw_triangle();m(M_COLOR_A_OFFSET,0x48000);draw_triangle();u32 tr[4];eng_current_target_set(tr);const u32 second=g.surfaces[tr[0]].handle;m(M_COLOR_A_OFFSET,0x90000);region_copies=0;
  m(M_TEX_UNIT+0x00,0x48000+8*1024+4*4);m(M_TEX_UNIT+0x18,(64<<16)|32);draw_triangle();
  T(region_copies==1&&region_src==second&&region_x==4&&region_y==8,"of two surfaces holding the address the innermost is read");down();}
 /* A rectangle whose rows fit the pitch reads the target's top-left even when the tracked
  * surface is wider than that pitch holds at this format: GT6 renders FP16 into a 2048x2176
  * target first made as RGBA8 at pitch 8192 (1024 FP16 pixels a row), then samples 576x324
  * of it; a row wider than the pitch still rejects. */
 {rsx_dsp_surface sf={.color_format=11,.raster_type=1,.aa_sx=1,.aa_sy=1};eng_surface s={.w=2048,.h=2176,.fmt=RSX_BE_FMT_R16G16B16A16F,.pitch=8192};rsx_dsp_texture t={.format=0xFA,.dimension=2,.width=576,.height=324,.mipmaps=1,.pitch=8192,.depth=1};T(eng_color_feedback_subrect(&s,&t,&sf),"FP16 rectangle within the pitch of a wider tracked target is read");t.width=1100;T(!eng_color_feedback_subrect(&s,&t,&sf),"FP16 rectangle wider than the pitch holds is rejected");}
 /* One surface per format at an address (D94): GT6's post chain draws its scratch 0x022C0000
  * as RGBA8 and as FP16 by turns and reads each format's tiles in that format. A format switch
  * makes a surface beside the first, which keeps its handle (and what it holds); a read takes
  * the surface of its own format; a depth target at the address written before the latest
  * colour write is not read instead (the shadow copy's zeta there, pass-dump source g); a
  * transfer takes the surface written last. */
 {up();m(M_TEX_UNIT+0x00,0x90000);u32 zs=eng_zdepth_get(RSX_LOCATION_LOCAL,0x40000,256,256);g.zdepths[zs].depth_serial=++g.write_serial;g.zdepths[zs].had_write=1;
  draw_triangle();u32 tr[4];eng_current_target_set(tr);const u32 rgba=tr[0],hr=g.surfaces[rgba].handle;
  m(M_SURFACE_FORMAT,0x14B);eng_current_target_set(tr);const u32 fp16=tr[0],hf=g.surfaces[fp16].handle;
  T(fp16!=rgba&&hf!=hr&&stub.alive[hr]&&g.surfaces[rgba].fmt==RSX_BE_FMT_R8G8B8A8,"a target bound in another format at an address gets a surface beside the first, which stays");
  m(M_TEX_UNIT+0x00,0x40000);draw_triangle();
  T(stub.n_draw==2&&s_bind_src[0]=='S'&&stub.bound_tex[0]==hr,"an RGBA8 read there takes the RGBA8 surface, not the FP16 target nor the older depth");
  u32 xb=0,yy=0;T(eng_surface_at(RSX_LOCATION_LOCAL,0x40000,1024,&xb,&yy,RSX_BE_FMT_NONE)==fp16,"a transfer takes the surface written last (FP16)");
  m(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xBA<<8)|(1<<16));m(M_SURFACE_FORMAT,0x148);eng_current_target_set(tr);
  T(tr[0]==rgba&&g.surfaces[rgba].handle==hr&&stub.alive[hf],"switching back finds the first surface again, and the FP16 one stays");
  draw_triangle();T(stub.n_draw==3&&s_bind_src[0]=='S'&&stub.bound_tex[0]==hf,"an FP16 read takes the FP16 surface while the RGBA8 one is the target");
  T(eng_surface_at(RSX_LOCATION_LOCAL,0x40000,1024,&xb,&yy,RSX_BE_FMT_NONE)==rgba,"a transfer takes the surface written last (RGBA8)");
  /* D95 (batch 7 review I-3, M-2): a caller's format wins at a base (a guest write is pushed
   * into an RGBA8 surface only); a same-format sibling much older than the newest write at the
   * address is passed over; a format that matches no sibling takes the newest. */
  T(eng_surface_at(RSX_LOCATION_LOCAL,0x40000,1024,&xb,&yy,RSX_BE_FMT_R16G16B16A16F)==fp16,"a transfer that wants FP16 takes the FP16 surface though the RGBA8 one is newer");
  {u64 nw=0;g.surfaces[rgba].write_frame=10;g.surfaces[fp16].write_frame=9;
   T(eng_surface_for_texture(RSX_LOCATION_LOCAL,0x40000,0xBA,&nw)==fp16&&nw==g.surfaces[rgba].color_serial,"an FP16 read takes the FP16 sibling written the frame before the newest, and reports the newest serial");
   g.surfaces[fp16].write_frame=2;const u64 st=g.siblings_stale;
   T(eng_surface_for_texture(RSX_LOCATION_LOCAL,0x40000,0xBA,&nw)==rgba&&g.siblings_stale==st+1,"an FP16 sibling 8 frames older than the newest write is passed over, and counted");
   T(eng_surface_for_texture(RSX_LOCATION_LOCAL,0x40000,0x81,&nw)==rgba,"a format no sibling has (B8) takes the newest");
   g.surfaces[fp16].write_frame=9;}
  /* 0068 (batch 7 review M-2): a depth written after every colour sibling at the address is
   * read instead of any of them (the shadow copy's zeta, read through guest memory). */
  {const u32 nd=stub.n_draw;g.zdepths[zs].depth_serial=++g.write_serial;draw_triangle();
   T(stub.n_draw==nd+1&&s_bind_src[0]!='S'&&s_bind_src[0]!='?',"a depth newer than every colour sibling at the address is read, not a sibling");}
  T(g.surfaces_shared==1,"the surface made beside another is counted once");down();}
 /* SET_SURFACE_COLOR_TARGET NONE (a depth-only pass) writes no colour: its colour
  * registers must not replace the target at that address. GT6's shadow pass leaves colour
  * offset 0, pitch 64, 1024x1024 there while display buffer 0 is at offset 0. NONE is
  * also the reset value, so it counts only after the title has selected a target. */
 {up();u32 tr[4];T(eng_current_target_set(tr)==1&&g.surfaces[tr[0]].location==RSX_LOCATION_LOCAL,"the reset value NONE still draws through A");m(M_COLOR_TARGET,CELL_GCM_SURFACE_TARGET_0);u32 t0[4];T(eng_current_target_set(t0)==1,"colour target A resolves");const u32 disp=t0[0],h0=g.surfaces[disp].handle;
  m(M_COLOR_TARGET,CELL_GCM_SURFACE_TARGET_NONE);m(M_COLOR_A_PITCH,64);m(M_SURFACE_CLIP_H,128<<16);u32 t1[4];
  T(eng_current_target_set(t1)==1&&t1[0]!=disp&&g.surfaces[t1[0]].location!=RSX_LOCATION_LOCAL&&g.surfaces[t1[0]].location!=RSX_LOCATION_MAIN,"a NONE target set binds a private colour target, not the guest address");
  T(g.surfaces[t1[0]].pitch==0&&!eng_guest_ptr(NULL,g.surfaces[t1[0]].location,0x1000,4),"the private target has no pitch and no guest memory");
  m(M_COLOR_TARGET,CELL_GCM_SURFACE_TARGET_0);m(M_COLOR_A_PITCH,1024);m(M_SURFACE_CLIP_H,256<<16);u32 t2[4];
  T(eng_current_target_set(t2)==1&&t2[0]==disp&&g.surfaces[disp].handle==h0,"the target at that address survives a depth-only pass");down();}
 /* Guest writes into a display buffer (D85): GT6 has the picture written into the display
  * buffer outside the RSX's draws and draws the HUD over it without a clear. When the guest
  * memory behind a display buffer's surface changes outside the engine, its rectangle is
  * taken into the surface before the next draw into it, once; not for other surfaces, and
  * not after the engine's own store to guest memory. */
 {up();rsx_draw_engine_set_display_buffer(0,RSX_LOCATION_LOCAL,0x40000,1024,256,128);u32 tr[4];eng_current_target_set(tr);const u32 h=g.surfaces[tr[0]].handle;g_written.n=0;draw_triangle();
  T(g_written.n==0,"an unchanged display buffer is not reloaded");
  memset(vm_base+GUEST_LOCAL_EA+0x40000u+48u*1024u+96u*4u,0x7F,8);draw_triangle();
  T(g_written.n==1&&g_written.surface==h&&g_written.x==0&&g_written.y==0&&g_written.w==256&&g_written.h==128,"a guest write into a display buffer is taken into its surface before the next draw");
  draw_triangle();T(g_written.n==1,"it is taken once");
  rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL,0x40000,1024,256,128);draw_triangle();T(g_written.n==1,"the engine's own store to guest memory is not taken back");
  memset(vm_base+GUEST_LOCAL_EA+0x40000u+48u*1024u+96u*4u,0x3C,8);rsx_draw_engine_guest_wrote(RSX_LOCATION_LOCAL,0x40000,1024,256,128);T(g_written.n==2,"an NV3089 write into a display buffer is pushed into its surface");
  draw_triangle();T(g_written.n==2,"a pushed write is not taken again at the next bind, over the draws since");
  /* The texture unit moves off the display buffer first: 0x50000 lies inside its rows, so a
   * read of it would take this write (0069). */
  bind_texture_unit(RSX_LOCATION_LOCAL,0xC0000);m(M_COLOR_A_OFFSET,0x50000);eng_current_target_set(tr);memset(vm_base+GUEST_LOCAL_EA+0x50000u+48u*1024u+96u*4u,0x7F,8);draw_triangle();T(g_written.n==2,"a surface that is not a display buffer is not reloaded");down();}
#define tex_layout_flag(off) ({int _r=-1;for(u32 _i=0;_i<g.n_textures;_i++)if(g.textures[_i].offset==(off)){_r=(g.textures[_i].format&RSX_TEX_LAYOUT_BORDER)?1:0;break;}_r;})
 /* Border textures (D112, D114): FORMAT bit 3 clear keys a guest upload with
  * RSX_TEX_LAYOUT_BORDER; DXT and volumes keep the plain layout; a border texture inside a
  * colour surface is not read from the surface's top-left (i) but stored to guest memory and
  * decoded with its border (B); with bit 3 set the same binding reads the rectangle (i). */
 {up();feedback_backend.color_snapshot_region=snap_region;draw_triangle();m(M_COLOR_A_OFFSET,0x90000);region_copies=0;
  m(M_TEX_UNIT+0x00,0x40000+16*1024);m(M_TEX_UNIT+4,1|(2<<4)|(0xA5<<8)|(1<<16));m(M_TEX_UNIT+0x18,(64<<16)|32);m(0x1840,1024);draw_triangle();
  T(s_bind_src[0]=='B'&&region_copies==0&&tex_layout_flag(0x40000+16*1024)==1,"a border texture inside a drawn surface is stored and decoded with its border");
  m(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xA5<<8)|(1<<16));draw_triangle();
  T(s_bind_src[0]!='B'&&tex_layout_flag(0x40000+16*1024)==1,"with bit 3 set the binding does not take the border path");
  m(M_TEX_UNIT+0x00,0xC0000);m(M_TEX_UNIT+4,1|(2<<4)|(0x86<<8)|(1<<16));m(M_TEX_UNIT+0x18,(16<<16)|16);m(0x1840,0);draw_triangle();
  T(s_bind_src[0]=='G'&&tex_layout_flag(0xC0000)==0,"DXT1 with bit 3 clear keeps the plain layout");
  m(M_TEX_UNIT+0x00,0xC8000);m(M_TEX_UNIT+4,1|(3<<4)|(0xA5<<8)|(1<<16));m(M_TEX_UNIT+0x18,(4<<16)|4);m(0x1840,(2u<<20)|16);draw_triangle();
  T(tex_layout_flag(0xC8000)==0,"a volume with bit 3 clear keeps the plain layout");
  m(M_TEX_UNIT+0x00,0xD0000);m(M_TEX_UNIT+4,1|(2<<4)|(0xA5<<8)|(1<<16));m(M_TEX_UNIT+0x18,(4<<16)|4);m(0x1840,24);draw_triangle();
  T(s_bind_src[0]=='G'&&tex_layout_flag(0xD0000)==1,"a border texture in plain memory is a guest upload with the border layout");
  T(g.reads_b_stored==1&&g.reads_b_bytes==(u64)((34*1024+0+1023)/1024)*1024,"the B store is counted, only the texture's rows");down();}
 /* D115: the B store keeps the recency rule of the region read (i): a containing surface not
  * drawn this frame or the last is not stored over guest memory, which keeps newer bytes; a
  * border texture exactly at a fresh surface's address is stored and read too. */
 {up();draw_triangle();m(M_COLOR_A_OFFSET,0x90000);draw_triangle();
  m(M_TEX_UNIT+0x00,0x40000);m(M_TEX_UNIT+4,1|(2<<4)|(0xA5<<8)|(1<<16));m(M_TEX_UNIT+0x18,(64<<16)|32);m(0x1840,1024);draw_triangle();
  T(s_bind_src[0]=='B'&&g.reads_b_stored==1,"a border texture at a fresh surface's own address is stored and read (B)");
  rsx_draw_engine_present();draw_triangle();rsx_draw_engine_present();draw_triangle();rsx_draw_engine_present();
  memset(vm_base+GUEST_LOCAL_EA+0x40000u+5u*1024u,0x5C,64);
  m(M_TEX_UNIT+0x00,0x40000+4*1024);draw_triangle();
  T(s_bind_src[0]=='G'&&g.reads_b_refused>=1&&vm_base[GUEST_LOCAL_EA+0x40000u+5u*1024u+8u]==0x5C,"a stale containing surface is not stored over newer guest bytes (G)");down();}
 /* D116: a border read stores a surface's rows once per redraw of the surface (two binds with
  * no draw into it in between store once); a swizzled border texture at a surface's address is
  * stored too (the surface's bytes, read as the texture's layout, as RSX memory would be); a
  * surface with no transfer layout (R32F) is not stored and the bind reads guest memory. */
 {up();draw_triangle();m(M_COLOR_A_OFFSET,0x90000);draw_triangle();
  m(M_TEX_UNIT+0x00,0x40000+16*1024);m(M_TEX_UNIT+4,1|(2<<4)|(0xA5<<8)|(1<<16));m(M_TEX_UNIT+0x18,(64<<16)|32);m(0x1840,1024);
  draw_triangle();draw_triangle();
  T(g.reads_b_stored==1&&g.reads_b_clean==1&&s_bind_src[0]=='B',"two binds with no redraw in between store the rows once");
  m(M_COLOR_A_OFFSET,0x40000);draw_triangle();m(M_COLOR_A_OFFSET,0x90000);draw_triangle();
  T(g.reads_b_stored==2,"a redraw of the surface stores again at the next bind");
  m(M_TEX_UNIT+0x00,0x40000);m(M_TEX_UNIT+4,1|(2<<4)|(0x85<<8)|(1<<16));m(M_TEX_UNIT+0x18,(16<<16)|16);m(0x1840,0);draw_triangle();
  T(s_bind_src[0]=='B'&&g.reads_b_stored==3&&tex_layout_flag(0x40000)==1,"a swizzled border texture at a fresh surface's address is stored and read (B)");down();}
 /* D117 (re-review S-1): the stored record is whole rows, one range per redraw. Two border
  * textures with a gap between them, then a third in the gap, store three times (the record
  * is not their union); a texture at a lower column inside an earlier one's rows finds its
  * bytes stored, because whole rows are. GUARD marks guest bytes no store has written. */
#define GUARD 0x5Cu
#define GB(row,col) vm_base[GUEST_LOCAL_EA+0x40000u+(row)*1024u+(col)*4u]
#define BTEX(off,w,h) do{m(M_TEX_UNIT+0x00,(off));m(M_TEX_UNIT+4,1|(2<<4)|(0xA5<<8)|(1<<16));m(M_TEX_UNIT+0x18,((w)<<16)|(h));m(0x1840,1024);draw_triangle();}while(0)
 {up();draw_triangle();m(M_COLOR_A_OFFSET,0x90000);draw_triangle();memset(vm_base+GUEST_LOCAL_EA+0x40000u,GUARD,256u*1024u);
  BTEX(0x40000,64,32);BTEX(0x40000+60*1024,64,32);
  T(g.reads_b_stored==2&&GB(0,0)!=GUARD&&GB(60,0)!=GUARD&&GB(45,0)==GUARD,"two border textures with a gap store their own rows");
  BTEX(0x40000+40*1024,8,8);
  T(g.reads_b_stored==3&&g.reads_b_clean==0&&s_bind_src[0]=='B'&&GB(45,0)!=GUARD&&GB(45,9)!=GUARD,"a third between them is stored, not taken as already stored");
  BTEX(0x40000+40*1024,8,8);T(g.reads_b_stored==3&&g.reads_b_clean==1,"binding it again stores nothing");down();}
 {up();draw_triangle();m(M_COLOR_A_OFFSET,0x90000);draw_triangle();memset(vm_base+GUEST_LOCAL_EA+0x40000u,GUARD,256u*1024u);
  BTEX(0x40000+64*4,64,32);
  T(g.reads_b_stored==1&&GB(10,0)!=GUARD&&GB(10,255)!=GUARD,"a border texture at column 64 stores whole surface rows");
  BTEX(0x40000+10*1024,8,8);
  T(g.reads_b_stored==1&&g.reads_b_clean==1&&s_bind_src[0]=='B'&&GB(12,0)!=GUARD&&GB(12,9)!=GUARD,"a texture at a lower column in those rows is clean and its bytes are stored");down();}
#undef BTEX
#undef GB
#undef GUARD
 {up();m(M_SURFACE_FORMAT,0x14D);draw_triangle();u32 tr[4];eng_current_target_set(tr);const int r32=g.surfaces[tr[0]].fmt==RSX_BE_FMT_R32F;m(M_COLOR_A_OFFSET,0x90000);m(M_SURFACE_FORMAT,0x148);draw_triangle();
  m(M_TEX_UNIT+0x00,0x40000);m(M_TEX_UNIT+4,1|(2<<4)|(0xBC<<8)|(1<<16));m(M_TEX_UNIT+0x18,(16<<16)|16);m(0x1840,1024);draw_triangle();
  T(r32&&s_bind_src[0]=='G'&&g.reads_b_stored==0&&g.reads_b_refused==1,"a border texture over an R32F surface is not stored and reads guest memory (G)");down();}
#define PUT(ea,n) do{if(g_gcm_spu_put_observer)g_gcm_spu_put_observer((ea),(n));}while(0)
 /* An SPU PUT into a display buffer is a write even when it carries the bytes already there
  * (D113): GT6's SPU puts the same paused picture every frame while the RSX draws the
  * tutorial box and its dimming over it; with the sampled words unchanged the surface was
  * never reloaded and the dimming piled up into black. A PUT elsewhere changes nothing. */
 {up();rsx_draw_engine_set_display_buffer(0,RSX_LOCATION_LOCAL,0x40000,1024,256,128);u32 tr[4];eng_current_target_set(tr);const u32 h=g.surfaces[tr[0]].handle;draw_triangle();g_written.n=0;
  T(g_gcm_spu_put_observer!=NULL,"the engine watches SPU PUTs");
  PUT(GUEST_LOCAL_EA+0x40000u+10u*1024u,1024u);draw_triangle();
  T(g_written.n==1&&g_written.surface==h,"a PUT of unchanged bytes into a display buffer is taken before the next draw");
  draw_triangle();T(g_written.n==1,"it is taken once");
  PUT(GUEST_LOCAL_EA+0x40000u+128u*1024u,1024u);PUT(GUEST_LOCAL_EA+0x30000u,0x10000u);draw_triangle();
  T(g_written.n==1,"PUTs just past or before the buffer are not");
  rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL,0x40000,1024,256,128);PUT(GUEST_LOCAL_EA+0x40000u+5u*1024u,64u);m(M_COLOR_A_OFFSET,0x80000);eng_current_target_set(tr);g_written.n=0;draw_triangle();
  T(g.reads_db_taken>=1&&g_written.n==1,"a PUT is taken before the display buffer is read as a texture");down();}
 /* A display buffer read as a texture takes its guest writes first (0069, D98): GT6's
  * paused drive reads the display buffer the SPU wrote its picture into while the target is
  * another surface; the read must see the SPU's picture, not the surface's stale pixels. */
 {up();rsx_draw_engine_set_display_buffer(0,RSX_LOCATION_LOCAL,0x40000,1024,256,256);u32 tr[4];eng_current_target_set(tr);const u32 db=tr[0],h=g.surfaces[db].handle;draw_triangle();
  m(M_COLOR_A_OFFSET,0x80000);eng_current_target_set(tr);T(tr[0]!=db,"the target moved off the display buffer");g_written.n=0;draw_triangle();
  T(g.reads_db==1&&g.reads_db_taken==0&&g_written.n==0,"a display buffer read with unchanged guest memory is not reloaded");
  memset(vm_base+GUEST_LOCAL_EA+0x40000u+96u*1024u+96u*4u,0x5A,8);draw_triangle();
  T(g.reads_db==2&&g.reads_db_taken==1&&g_written.n==1&&g_written.surface==h,"a guest write into a display buffer is taken before it is read as a texture");
  draw_triangle();T(g.reads_db_taken==1&&g_written.n==1,"it is taken once");
  /* A store of the display buffer to guest memory (a copy engine reading it) takes an SPU's
   * newer write first, so the store does not put the surface's older pixels over it. */
  memset(vm_base+GUEST_LOCAL_EA+0x40000u+96u*1024u+96u*4u,0x6B,8);rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL,0x40000,1024,256,256);
  T(g.stores_db==1&&g.stores_db_taken==1&&g_written.n==2&&g_written.surface==h,"a store of a display buffer takes its guest writes first");
  rsx_draw_engine_guest_read(RSX_LOCATION_LOCAL,0x40000,1024,256,256);T(g.stores_db==2&&g.stores_db_taken==1&&g_written.n==2,"an unchanged one is stored without a take");down();}
 {setenv("PS3RECOMP_ENG_DB_READ_TAKE","0",1);up();rsx_draw_engine_set_display_buffer(0,RSX_LOCATION_LOCAL,0x40000,1024,256,256);u32 tr[4];eng_current_target_set(tr);draw_triangle();
  m(M_COLOR_A_OFFSET,0x80000);eng_current_target_set(tr);draw_triangle();g_written.n=0;memset(vm_base+GUEST_LOCAL_EA+0x40000u+96u*1024u+96u*4u,0x33,8);draw_triangle();
  T(g.reads_db>=1&&g.reads_db_taken==0&&g_written.n==0,"PS3RECOMP_ENG_DB_READ_TAKE=0 leaves the read as before");down();unsetenv("PS3RECOMP_ENG_DB_READ_TAKE");}
 /* SET_ANTI_ALIASING_CONTROL bit 4, alpha to coverage (0064): the program gets the coverage
  * threshold and the state is a pipeline of its own; without the bit nothing changes. */
 {up();feedback_backend.pipeline_create=a2c_pipeline;{u8 vp[16];rsx_test_vp_mov_out(vp,0,RSX_TEST_VP_SWZ_IDENT,0,1);m(0x1E9C,0);for(u32 i=0;i<4;i++){u32 w;memcpy(&w,vp+i*4,4);m(0xB80+i*4,w);}m(0x1EA0,0);}rsx_test_fp_instr(vm_base+0x70000,RSX_TEST_FP_OPC(0x01)|RSX_TEST_FP_MASK_XYZW|RSX_TEST_FP_INSRC_TC0|RSX_TEST_FP_END,RSX_TEST_FP_SRC_INPUT|RSX_TEST_FP_SWZ_IDENT);m(0x8E4,0x70000|2);m(0x1D60,64);m(M_TEX_UNIT+0x0C,0);draw_triangle();const int base=stub.n_pipeline_create;T(!strstr(a2c_ps,"_rsx_a2c_t"),"no alpha to coverage without the bit");
  m(M_AA_CONTROL,0xFFFF0011);draw_triangle();T(stub.n_pipeline_create==base+1&&strstr(a2c_ps,"_rsx_a2c_t")&&stub.n_draw==2,"alpha to coverage makes its own pipeline with the coverage threshold");
  m(M_AA_CONTROL,0xFFFF0001);draw_triangle();T(stub.n_pipeline_create==base+1&&stub.n_draw==3,"clearing the bit returns to the first pipeline");
  /* Bit 8, alpha to one (D92): GT6's trees set 0xFFFF0110; the alpha is written as 1
   * after the coverage, in a pipeline of its own. */
  T(!strstr(a2c_ps,"_rsx_a2one_out"),"no alpha to one without bit 8");
  m(M_AA_CONTROL,0xFFFF0110);draw_triangle();T(stub.n_pipeline_create==base+2&&strstr(a2c_ps,"_rsx_a2c_t")&&strstr(a2c_ps,"_rsx_a2one_out.a = 1.0;")&&strstr(a2c_ps,"_rsx_a2c_t")<strstr(a2c_ps,"_rsx_a2one_out")&&stub.n_draw==4,"alpha to one sets alpha after the coverage, in its own pipeline");
  /* A program the backend refuses drops its draw, and the drop is counted by reason (D93); a state not seen before, so a new pipeline is asked for. */
  {unsigned long long d0[RSX_ENGINE_DROP_REASONS],d1[RSX_ENGINE_DROP_REASONS];rsx_draw_engine_drop_counts(d0);feedback_backend.pipeline_create=refused_pipeline;m(M_AA_CONTROL,0xFFFF0100);const int nd=stub.n_draw;draw_triangle();rsx_draw_engine_drop_counts(d1);
   T(stub.n_draw==nd&&d1[5]==d0[5]+1&&d1[0]==d0[0],"a draw whose pipeline does not build is counted as a pipeline drop");}
  feedback_backend.pipeline_create=stub_pipeline_create;down();}
 /* A cube map whose six faces are colour surfaces (0064): GT6 renders a 32x32 FP16 cube
  * face by face into targets 0x4000 apart and samples it in the drive. The six faces become
  * one cube copy (C); with a face missing, or without the backend call, the cube is a guest
  * upload, never a 2D surface in a cube slot (S). */
 {up();feedback_backend.color_snapshot_cube=snap_cube;m(M_SURFACE_CLIP_H,32u<<16);m(M_SURFACE_CLIP_V,32u<<16);m(M_COLOR_A_PITCH,128);m(M_TEX_UNIT+0x00,0xA0000);u32 h[6];
  for(u32 f=0;f<6;f++){m(M_COLOR_A_OFFSET,0x40000+f*0x1000);draw_triangle();u32 tr[4];eng_current_target_set(tr);h[f]=g.surfaces[tr[0]].handle;}
  m(M_COLOR_A_OFFSET,0x90000);m(M_SURFACE_CLIP_H,256u<<16);m(M_SURFACE_CLIP_V,256u<<16);m(M_COLOR_A_PITCH,1024);
  m(M_TEX_UNIT+0x00,0x40000);m(M_TEX_UNIT+4,1|4|TEX_BORDER_COLOR|(2<<4)|(0xA5<<8)|(1<<16));m(M_TEX_UNIT+0x18,(32<<16)|32);m(0x1840,128);cube_copies=0;draw_triangle();
  T(cube_copies==1&&!memcmp(cube_faces,h,sizeof h)&&cube_w==32&&cube_fw==32&&s_bind_src[0]=='C'&&g.reads_cube==1,"a cube of six colour surfaces binds one cube copy of the faces in order");
  m(M_TEX_UNIT+0x00,0x40000+0x1000);draw_triangle();T(cube_copies==1&&s_bind_src[0]=='G',"a cube with a face missing is a guest upload, not a 2D surface");
  feedback_backend.color_snapshot_cube=NULL;m(M_TEX_UNIT+0x00,0x40000);draw_triangle();T(cube_copies==1&&s_bind_src[0]=='G',"without the backend call the cube is a guest upload");down();}
 /* SET_WINDOW_OFFSET (0x02B8, x in the low half, y in the high half) moves the colour and
  * zeta surfaces' addresses by y rows of their pitch and x texels, as the reference does
  * (behaviour follows RPCS3): GT6 draws face k of its 258x258 reflection cube with y = k, so
  * face k lands at the cube's face stride. */
 {up();m(M_ZETA_OFFSET,0x100000);m(M_ZETA_PITCH,2048);m(0x02B8,(3u<<16)|2u);rsx_dsp_surface sf;rsx_dsp_get_surface(&g.rsx,&sf);
  T(sf.color_offset[0]==0x40000u+3u*1024u+2u*4u,"the window offset moves colour A by y rows of its pitch and x texels");
  T(sf.zeta_offset==0x100000u+3u*2048u+2u*4u,"the window offset moves the zeta by y rows of its pitch and x texels");
  u32 tr[4];eng_current_target_set(tr);T(g.surfaces[tr[0]].offset==0x40000u+3u*1024u+2u*4u,"the target is bound at the moved address");
  m(0x02B8,0);rsx_dsp_get_surface(&g.rsx,&sf);T(sf.color_offset[0]==0x40000u&&sf.zeta_offset==0x100000u,"no window offset, no move");down();}
 /* Overlapping colour surfaces of one location, format and pitch are one memory: a surface
  * bound or sampled first takes, by an ordered copy, what a newer overlapping surface drew
  * this frame. GT6 draws faces 1-5 of a 258-wide cube into targets inside a 258x3174 target,
  * then draws that whole target (its mip chain) and samples it as the cube: faces 1-5 were
  * black. */
 {up();n_ovl=0;feedback_backend.color_target_copy=ovl_copy_fn;m(M_TEX_UNIT+0x0C,0);
  draw_triangle();const u32 big=slot_handle();
  m(M_COLOR_A_OFFSET,0x40000+64*1024);m(M_SURFACE_CLIP_V,64u<<16);const u32 small=slot_handle();
  T(n_ovl==1&&ovl[0].dst==small&&ovl[0].src==big&&ovl[0].sx==0&&ovl[0].sy==64&&ovl[0].dx==0&&ovl[0].dy==0&&ovl[0].w==256&&ovl[0].h==64,"a surface inside a newer one takes the rows that one drew there");
  m(M_SCISSOR_H,(16u<<16)|8u);m(M_SCISSOR_V,(10u<<16)|4u);draw_triangle();m(M_SCISSOR_H,0);m(M_SCISSOR_V,0);
  m(M_COLOR_A_OFFSET,0x40000);m(M_SURFACE_CLIP_V,256u<<16);n_ovl=0;const u32 again=slot_handle();
  T(again==big&&n_ovl==1&&ovl[0].dst==big&&ovl[0].src==small&&ovl[0].sx==8&&ovl[0].sy==4&&ovl[0].dx==8&&ovl[0].dy==68&&ovl[0].w==16&&ovl[0].h==10,"the containing surface takes exactly what the inner one drew, at its place");
  n_ovl=0;slot_handle();T(n_ovl==0,"bound again with no new draw, nothing is copied");
  draw_triangle();T(stub.n_draw==3&&n_ovl==0,"the containing surface's own draw copies nothing");
  /* Sampled rather than bound: a texture at the containing surface takes the inner draw too. */
  m(M_COLOR_A_OFFSET,0x40000+64*1024);m(M_SURFACE_CLIP_V,64u<<16);m(M_SCISSOR_H,(4u<<16)|0u);m(M_SCISSOR_V,(2u<<16)|0u);draw_triangle();m(M_SCISSOR_H,0);m(M_SCISSOR_V,0);
  m(M_COLOR_A_OFFSET,0x90000);n_ovl=0;bind_texture_unit(RSX_LOCATION_LOCAL,0x40000);m(M_TEX_UNIT+0x18,(256u<<16)|256u);m(0x1840,1024);draw_triangle();
  T(n_ovl>=1&&ovl[n_ovl-1].dst==big&&ovl[n_ovl-1].dy==64&&ovl[n_ovl-1].w==4&&ovl[n_ovl-1].h==2&&g.overlap_copies>=3,"a surface sampled after an inner draw takes it first, and the copies are counted");
  down();}
 {up();n_ovl=0;feedback_backend.color_target_copy=ovl_copy_fn;m(M_TEX_UNIT+0x0C,0);draw_triangle();
  m(M_COLOR_A_OFFSET,0x40000+64*1024);m(M_COLOR_A_PITCH,512);m(M_SURFACE_CLIP_V,64u<<16);slot_handle();draw_triangle();
  T(n_ovl==0,"at another pitch the memory is laid out differently: nothing is copied");
  m(M_COLOR_A_PITCH,1024);m(M_COLOR_A_OFFSET,0x40000+300*1024);slot_handle();T(n_ovl==0,"a surface past the other's rows takes nothing");
  m(M_SURFACE_FORMAT,0x14B);m(M_COLOR_A_OFFSET,0x40000+64*1024);slot_handle();T(n_ovl==0,"another format takes nothing");
  feedback_backend.color_target_copy=NULL;m(M_SURFACE_FORMAT,0x148);slot_handle();T(n_ovl==0&&g.overlap_copies==0,"without the backend call nothing is copied, as before");down();}
 /* GT6's showroom cube as the pass dump shows it: the 258x3174 target at the base (pitch
  * 1280) draws face 0 with clip 258x529; face k is a target at base + k*0xA5000 with window
  * offset y = k and clip 258x(529+k), scissor 1,1 256x256; then the whole 258x3174 target is
  * drawn again. Each face k must reach it at row k*529 + 1. */
 {up();n_ovl=0;feedback_backend.color_target_copy=ovl_copy_fn;m(M_TEX_UNIT+0x0C,0);const u32 B=0x03DC0000u;
  m(M_COLOR_A_PITCH,1280);m(M_SURFACE_CLIP_H,258u<<16);m(M_SURFACE_CLIP_V,3174u<<16);m(M_COLOR_A_OFFSET,B);draw_triangle();g.frames++;
  m(M_SURFACE_CLIP_V,529u<<16);m(M_SCISSOR_H,(256u<<16)|1u);m(M_SCISSOR_V,(256u<<16)|1u);draw_triangle();const u32 tall=slot_handle();
  for(u32 k=1;k<6;k++){m(M_COLOR_A_OFFSET,B+k*0xA5000u);m(0x02B8,k<<16);m(M_SURFACE_CLIP_V,(529u+k)<<16);draw_triangle();}
  m(0x02B8,0);m(M_SCISSOR_H,0);m(M_SCISSOR_V,0);m(M_COLOR_A_OFFSET,B);m(M_SURFACE_CLIP_V,3174u<<16);n_ovl=0;
  T(slot_handle()==tall,"the whole target is the one face 0 was drawn into");
  int ok=n_ovl==5;for(u32 k=1;k<6&&k<=n_ovl;k++)ok&=ovl[k-1].dst==tall&&ovl[k-1].dx==1&&ovl[k-1].dy==k*529u+1u&&ovl[k-1].w==256&&ovl[k-1].h==256&&ovl[k-1].sx==1&&ovl[k-1].sy==1;
  if(!ok)fprintf(stderr,"n_ovl %u first dst %u dx %u dy %u w %u h %u\n",n_ovl,ovl[0].dst,ovl[0].dx,ovl[0].dy,ovl[0].w,ovl[0].h);
  T(ok,"faces 1-5 reach the whole target at k*529+1");down();}
 /* A linear mipmapped texture at a surface's own address and pitch reads its levels from the
  * surface, level k sum(h_j) rows down (0090): GT6's showroom floor samples 512x256 of a
  * 512x512 target, ten levels, its blurred levels drawn below level 0; bound as the whole
  * surface (S) the floor read the black right of each level. */
 {up();n_mips_calls=0;feedback_backend.color_snapshot_mips=snap_mips;m(M_TEX_UNIT+0x0C,0);
  m(M_COLOR_A_PITCH,2048);m(M_SURFACE_CLIP_H,512u<<16);m(M_SURFACE_CLIP_V,512u<<16);draw_triangle();const u32 surf=slot_handle();
  m(M_COLOR_A_OFFSET,0x200000);bind_texture_unit(RSX_LOCATION_LOCAL,0x40000);
  m(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xA5<<8)|(10u<<16));m(M_TEX_UNIT+0x18,(512u<<16)|256u);m(0x1840,2048);draw_triangle();
  T(n_mips_calls==1&&mips_src==surf&&mips_levels==10&&s_bind_src[0]=='m',"a ten-level 512x256 texture in a 512x512 surface binds a mipmapped copy of its levels");
  T(mips_rects[0][0]==0&&mips_rects[0][1]==0&&mips_rects[0][2]==512&&mips_rects[0][3]==256&&mips_rects[1][1]==256&&mips_rects[1][2]==256&&mips_rects[1][3]==128&&mips_rects[2][1]==384&&mips_rects[2][2]==128&&mips_rects[9][1]==511&&mips_rects[9][2]==1&&mips_rects[9][3]==1,"level k is sum(h_j) rows down at the pitch, half the size");
  m(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xA5<<8)|(1u<<16));draw_triangle();T(n_mips_calls==1&&s_bind_src[0]=='S',"one level keeps the surface read as before");
  m(M_TEX_UNIT+4,1|TEX_BORDER_COLOR|(2<<4)|(0xA5<<8)|(10u<<16));m(M_TEX_UNIT+0x18,(512u<<16)|512u);draw_triangle();T(n_mips_calls==1&&s_bind_src[0]=='S',"levels that run past the surface's rows are not read from it");
  feedback_backend.color_snapshot_mips=NULL;m(M_TEX_UNIT+0x18,(512u<<16)|256u);draw_triangle();T(n_mips_calls==1&&s_bind_src[0]=='S',"without the backend call the surface is read as before");down();}
 free(vm_base);printf("engine feedback checks=%u failures=%u\n",checks,failures);return failures?1:0;}
