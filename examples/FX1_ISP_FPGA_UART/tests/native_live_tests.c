/* Real native mapping through the real backend/table loader, host MMIO model. */
#define main native_algorithm_tests_unused
#include "native_tests.c"
#undef main
#include "isp/neon_isp_claim.h"
#include "isp/platform/fx1/fx1_isp_profile_txn.h"
#define CHECK(expr) assert(expr)
#include "host/isp_runtime_mmio.h"
static isp_mmio_t mmio;
static fx1_isp_backend_t backend;
static fx1_isp_profile_t baseline_profile;
static uint32_t ch1_done_writes,ch1_free_writes,last_ch1_done;
static uint32_t ch2_done_writes,ch2_free_writes,last_ch2_done;
static unsigned mask_writes,rejected_mask_writes;
static void assert_output_setup(const isp_mmio_t *m)
{
 assert(mask_writes && !rejected_mask_writes);
 assert(m->reg[R(OUTPUT_ENABLE)/4]==6u);
 assert(m->reg[R(CH1_CROP_CTRL)/4]==0u);
 assert(m->reg[R(CH1_CROP_ORIGIN)/4]==0u);
 assert(m->reg[R(CH1_CROP_SIZE)/4]==0u);
 assert(m->reg[R(CH1_RESIZER_CTRL)/4]==0u);
 assert(m->reg[R(CH1_ODMA_Y_STRIDE)/4]==DMA_STRIDE);
 assert(m->reg[R(CH1_ODMA_UV_STRIDE)/4]==DMA_STRIDE);
 assert(m->reg[R(CH2_CROP_CTRL)/4]==1u && m->reg[R(CH2_RESIZER_CTRL)/4]==0x85u);
 assert(m->reg[R(CH2_CROP_ORIGIN)/4]==420u && m->reg[R(CH2_CROP_SIZE)/4]==((1080u<<16)|1080u));
 assert(m->reg[R(CH2_ODMA_Y_STRIDE)/4]==1920);
 for(unsigned i=0;i<4;++i) {
  assert(m->reg[(R(CH2_ODMA_Y_ADDR_L0)+16u*i)/4]==FX1_ISP_CH2_RGB_BASE+FX1_ISP_CH2_RGB_SLOT_STRIDE*i);
  assert(!m->reg[(R(CH2_ODMA_Y_ADDR_H0)+16u*i)/4]);
 }
 assert(m->reg[R(OFMT_CTRL)/4]==0u);
 for(unsigned i=0;i<4;++i) {
  assert(m->reg[(R(CH1_ODMA_Y_ADDR_L0)+16u*i)/4]==0xd2000000u+i*0x400000u);
  assert(m->reg[(R(CH1_ODMA_Y_ADDR_H0)+16u*i)/4]==0u);
  assert(m->reg[(R(CH1_ODMA_UV_ADDR_L0)+16u*i)/4]==0xd2000000u+i*0x400000u+Y_DMA_BYTES);
  assert(m->reg[(R(CH1_ODMA_UV_ADDR_H0)+16u*i)/4]==0u);
 }
}
static void ch1_write(void *u,uint32_t offset,uint32_t value)
{
 isp_mmio_t *m=u;
 /* Zero margins require no optional demosaic register access. */
 assert(offset!=R(TUNE_DEMOSAIC_MARGIN));
 if(offset==R(OUTPUT_ENABLE)) {
  /* Conservative stopped/legacy setup contract for MAS 9.9.3.
   * Reject illegal writes, preserve mask and expose MODE to the caller. */
  if((m->reg[R(COMMON_CTRL)/4]&M(COMMON_CTRL_ISP_EN)) ||
     (m->reg[R(TUNE_MODE)/4]&M(TUNE_MODE_ENABLE))) {
   ++rejected_mask_writes;m->reg[R(TUNE_ERROR)/4]|=M(TUNE_ERROR_MODE);return;
  }
  assert(backend.phase==FX1_SETUP_REST);assert(value==6u);
  ++mask_writes;
 }
 if((offset==R(TUNE_MODE) && (value&M(TUNE_MODE_ENABLE))) ||
    (offset==R(COMMON_CTRL) && (value&M(COMMON_CTRL_ISP_EN))))assert_output_setup(m);
 if(offset==R(DMA_CTRL) && (value&3u)) {
  assert_output_setup(m);
  assert(m->reg[R(CH2_ODMA_BUF_FREE)/4]==15u);
  assert(m->reg[R(CH1_ODMA_BUF_FREE)/4]==15u && m->reg[R(ODMA_BUF_FREE)/4]==0u);
 }
 if(offset==R(CH1_CROP_CTRL) || offset==R(CH1_CROP_ORIGIN) ||
    offset==R(CH1_CROP_SIZE) || offset==R(CH1_RESIZER_CTRL) ||
    offset==R(CH1_ODMA_Y_STRIDE) || offset==R(OFMT_CTRL) ||
    (offset>=R(CH1_ODMA_Y_ADDR_L0) && offset<=R(CH1_ODMA_Y_ADDR_H3))) {
  assert(!(m->reg[R(COMMON_CTRL)/4]&M(COMMON_CTRL_ISP_EN)));
  assert(!(m->reg[R(TUNE_MODE)/4]&M(TUNE_MODE_ENABLE)));
  assert(!(m->reg[R(DMA_CTRL)/4]&3u));
 }
 assert(offset!=R(ODMA_BUF_FREE));
 if(offset==R(CH2_ODMA_BUF_DONE)) {
  ++ch2_done_writes;last_ch2_done=value;m->reg[offset/4]&=~value;return;
 }
 if(offset==R(CH2_ODMA_BUF_FREE)) {
  if(ch2_free_writes)assert(last_ch2_done==value && !(m->reg[R(CH2_ODMA_BUF_DONE)/4]&value));
  ++ch2_free_writes;m->reg[offset/4]|=value;return;
 }
 if(offset==R(CH1_ODMA_BUF_DONE)) {
  ++ch1_done_writes;last_ch1_done=value;m->reg[offset/4]&=~value;return;
 }
 if(offset==R(CH1_ODMA_BUF_FREE)) {
  if(ch1_free_writes)assert(last_ch1_done==value && !(m->reg[R(CH1_ODMA_BUF_DONE)/4]&value));
  ++ch1_free_writes;m->reg[offset/4]|=value;return;
 }
 assert(offset!=R(CH1_RESIZER_CUSTOM_W) && offset!=R(CH1_RESIZER_CUSTOM_H));
 mmio_write(u,offset,value);
}
static void clean_errors(void)
{
 assert(mmio.reg[R(LSC_ERROR)/4]==0);
 assert(!(mmio.reg[R(EE_STATUS)/4]&M(EE_STATUS_ERROR)));
 assert(mmio.reg[R(TUNE_ERROR)/4]==0);
}
static void arm_and_apply(const neon_isp_session_backend_t *ops,unsigned profile)
{
 neon_isp_session_observation_t o;
 const unsigned masks_before=mask_writes;
 for(unsigned i=0;i<512 && !(mmio.reg[R(TUNE_STATUS)/4]&M(TUNE_STATUS_PENDING));++i) {
  neon_camera_result_t r=ops->poll(&backend,&o);
  assert(r==NEON_CAMERA_OK || r==NEON_CAMERA_NO_DATA || r==NEON_CAMERA_PENDING);
  if(o.flags&NEON_ISP_OBS_FAULT)fprintf(stderr,"native live fault: profile=%u phase=%u table=%u index=%u\n",profile,backend.phase,backend.table_stage,backend.table_index);
  assert(!(o.flags&NEON_ISP_OBS_FAULT));
  if(backend.phase!=FX1_SETUP_RECOVERY)clean_errors();
 }
 assert(mmio.reg[R(TUNE_STATUS)/4]&M(TUNE_STATUS_PENDING));
 if(profile==1) {
  assert(!backend.outputs_armed && !ch1_free_writes && !mmio.free_writes);
  assert(mask_writes==masks_before+1u && !rejected_mask_writes);assert_output_setup(&mmio);
  assert(mmio.reg[R(CH1_CROP_CTRL)/4]==0u);
  assert(mmio.reg[R(CH1_CROP_ORIGIN)/4]==0u);
  assert(mmio.reg[R(CH1_CROP_SIZE)/4]==0u);
  assert(mmio.reg[R(CH1_RESIZER_CTRL)/4]==0u);
  assert(mmio.reg[R(CH1_ODMA_Y_STRIDE)/4]==DMA_STRIDE);
  for(unsigned i=0;i<4;++i)assert(mmio.reg[(R(CH1_ODMA_Y_ADDR_L0)+16u*i)/4]==0xd2000000u+i*0x400000u);
  mmio.reg[R(CH2_GEOMETRY_STATUS)/4]=0;
  mmio.reg[R(CH1_RESIZER_OUT_W)/4]=WIDTH;mmio.reg[R(CH1_RESIZER_OUT_H)/4]=HEIGHT;
  mmio.reg[R(CH1_GEOMETRY_STATUS)/4]=M(CH1_GEOMETRY_STATUS_VALID)|M(CH1_GEOMETRY_STATUS_BUSY);
  (void)ops->poll(&backend,&o);assert(!backend.outputs_armed && !ch1_free_writes && !mmio.reg[R(CH2_ODMA_BUF_FREE)/4]);
  mmio.reg[R(CH1_GEOMETRY_STATUS)/4]=M(CH1_GEOMETRY_STATUS_VALID);
  mmio.reg[R(CH1_RESIZER_STATUS)/4]=M(CH1_RESIZER_STATUS_BUSY);
  (void)ops->poll(&backend,&o);assert(!backend.outputs_armed && !ch1_free_writes && !mmio.reg[R(CH2_ODMA_BUF_FREE)/4]);
  mmio.reg[R(CH1_RESIZER_STATUS)/4]=0;
  (void)ops->poll(&backend,&o);assert(!backend.outputs_armed && !ch1_free_writes && !mmio.reg[R(CH2_ODMA_BUF_FREE)/4]);
  mmio.reg[R(CH2_RESIZER_OUT_W)/4]=640;mmio.reg[R(CH2_RESIZER_OUT_H)/4]=640;
  mmio.reg[R(CH2_GEOMETRY_STATUS)/4]=M(CH2_GEOMETRY_STATUS_VALID)|M(CH2_GEOMETRY_STATUS_BUSY);
  (void)ops->poll(&backend,&o);assert(!backend.outputs_armed && !ch1_free_writes && !mmio.reg[R(CH2_ODMA_BUF_FREE)/4]);
  mmio.reg[R(CH2_GEOMETRY_STATUS)/4]=M(CH2_GEOMETRY_STATUS_VALID);
  mmio.reg[R(CH2_RESIZER_STATUS)/4]=M(CH2_RESIZER_STATUS_BUSY);
  (void)ops->poll(&backend,&o);assert(!backend.outputs_armed && !ch1_free_writes && !mmio.reg[R(CH2_ODMA_BUF_FREE)/4]);
  mmio.reg[R(CH2_RESIZER_STATUS)/4]=0;
  (void)ops->poll(&backend,&o);assert(backend.outputs_armed && ch1_free_writes==1 && ch2_free_writes==1);
  assert(mmio.reg[R(OUTPUT_ENABLE)/4]==6u);
  assert(mmio.reg[R(DMA_CTRL)/4]==((63u<<8)|3u));
  assert(!mmio.free_writes && mmio.reg[R(ODMA_BUF_FREE)/4]==0u);
  /* Verify cross-slot CH1/CH2 frame pairing and DONE W1C -> FREE W1S on both channels. */
  mmio.reg[R(CH1_ODMA_BUF_DONE)/4]=15u;mmio.reg[R(CH1_ODMA_BUF_FREE)/4]=0;
  mmio.reg[R(CH2_ODMA_BUF_DONE)/4]=15u;mmio.reg[R(CH2_ODMA_BUF_FREE)/4]=0;
  for(unsigned i=0;i<4;++i) {
   unsigned rgb_slot=(i+1u)%4u;
   mmio.reg[(R(TUNE_CH1_BUF0_FRAME)+4u*i)/4]=10u+i;
   mmio.reg[(R(TUNE_CH1_BUF0_PROFILE)+4u*i)/4]=1u;
   mmio.reg[(R(TUNE_CH2_BUF0_FRAME)+4u*rgb_slot)/4]=10u+i;
   mmio.reg[(R(TUNE_CH2_BUF0_PROFILE)+4u*rgb_slot)/4]=1u;
  }
  (void)ops->poll(&backend,&o);assert(o.output_count==4 && backend.published==15u && backend.rgb_published==15u);
  for(unsigned i=0;i<4;++i) {
   unsigned rgb_slot=(o.outputs[i].slot+1u)%4u;
   assert(o.outputs[i].identity.ingress_frame==10u+o.outputs[i].slot && o.outputs[i].identity.profile_id==1u);
   assert(o.outputs[i].rgb.valid && o.outputs[i].rgb.address==FX1_ISP_CH2_RGB_BASE+FX1_ISP_CH2_RGB_SLOT_STRIDE*rgb_slot);
   assert(o.outputs[i].rgb.bytes==FX1_ISP_CH2_RGB_SLOT_BYTES && o.outputs[i].rgb.stride==FX1_ISP_CH2_RGB_STRIDE);
  }
  assert(ops->release_outputs(&backend,16)==NEON_CAMERA_STALE);
  for(unsigned i=0;i<4;++i)assert(ops->release_outputs(&backend,1u<<i)==NEON_CAMERA_OK);
  assert(ch1_done_writes==4 && ch1_free_writes==5);
  assert(ch2_done_writes==4 && ch2_free_writes==5);
  assert(!mmio.reg[R(CH1_ODMA_BUF_DONE)/4] && !mmio.reg[R(CH2_ODMA_BUF_DONE)/4]);
  assert(mmio.reg[R(CH1_ODMA_BUF_FREE)/4]==15u && mmio.reg[R(CH2_ODMA_BUF_FREE)/4]==15u);
 }
 mmio_admit(&mmio);
 assert(ops->poll(&backend,&o)==NEON_CAMERA_OK);
 assert((o.flags&NEON_ISP_OBS_APPLIED) && o.applied_id==profile);clean_errors();
 unsigned bank=mmio.reg[R(TUNE_STATUS)/4]&1u,resident=backend.bank_resident[bank];
 assert(mmio.nr[bank][16]==p.iq.noise.variance_curve[16]);
 assert(mmio.reg[R(TUNE_NR_CTRL)/4]==(p.iq.noise.mode|((uint32_t)p.iq.noise.median_enabled<<2)|((uint32_t)p.iq.noise.levels<<3)));
 for(unsigned i=0;i<4;++i) {
  assert(mmio.reg[(R(TUNE_NR_L2_LL_SCALE)+4*i)/4]==p.iq.noise.subband_l2_scale_q8[i]);
  assert(mmio.reg[(R(TUNE_NR_L3_LL_SCALE)+4*i)/4]==p.iq.noise.subband_l3_scale_q8[i]);
 }
 assert(mmio.reg[R(CNF_GF_EPS)/4]==(p.iq.cnf.gf_eps|((uint32_t)p.iq.cnf.gf_radius<<16)));
 assert(mmio.reg[R(TUNE_CNF_BLEND)/4]==p.iq.cnf.blend_q8);
 assert(mmio.bpc[bank][1]==(p.iq.bpc.points[1].x|((uint32_t)p.iq.bpc.points[1].y<<16)));
 assert(mmio.ee[resident][0][63]==p.iq.ee.luma_q15[63]);
 assert(mmio.ee[resident][1][63]==p.iq.ee.activity_q15[63]);
 assert(mmio.ee[resident][2][31]==p.iq.ee.contrast_pos_q15[31]);
 assert(mmio.ee[resident][3][31]==p.iq.ee.contrast_neg_q15[31]);
}
int main(void)
{
 (void)mmio_retire; /* Output retirement is covered by the owner/session suites. */
 /* Verify fixture rejects each forbidden state independently, even with no
  * frame in flight. Old arm-time OUTPUT_ENABLE writes must fail this model. */
 for(unsigned state=1;state<=3;++state) {
  mmio_init(&mmio);mmio.reg[R(OUTPUT_ENABLE)/4]=1;
  mmio.reg[R(COMMON_CTRL)/4]=(state&1u)?M(COMMON_CTRL_ISP_EN):0u;
  mmio.reg[R(TUNE_MODE)/4]=(state&2u)?M(TUNE_MODE_ENABLE):0u;
  mmio_write(&mmio,R(OUTPUT_ENABLE),5u);
  assert(mmio.reg[R(OUTPUT_ENABLE)/4]==1u);
  assert(mmio.reg[R(TUNE_ERROR)/4]&M(TUNE_ERROR_MODE));
  mmio.reg[R(TUNE_ERROR)/4]=0;
  ch1_write(&mmio,R(OUTPUT_ENABLE),5u);
  assert(mmio.reg[R(OUTPUT_ENABLE)/4]==1u);
  assert(mmio.reg[R(TUNE_ERROR)/4]&M(TUNE_ERROR_MODE));
 }
 assert(rejected_mask_writes==3u);rejected_mask_writes=0;
 fpga_profile(&p);assert(test_native_init(&n,&p));install_gain_fixture(&n);
 assert(native_gain_iq(&n,256,&p));assert_gain_mapping(&n,256,&p);
 neon_isp_session_config_t config=test_geometry(&p);config.stream_drop=true;
 for(unsigned i=0;i<4;++i) {
  uint32_t base=0xd2000000u+i*0x400000u;
  config.outputs[i].y=(neon_isp_session_span_t){base,Y_DMA_BYTES};
  config.outputs[i].uv=(neon_isp_session_span_t){base+Y_DMA_BYTES,UV_DMA_BYTES};
 }
 mmio_init(&mmio);mmio.reg[R(CH0_GEOMETRY_STATUS)/4]=0;fx1_isp_backend_port_t port=mmio_port(&mmio);port.io.write=ch1_write;
 assert(fx1_isp_backend_init(&backend,&port)==NEON_CAMERA_OK);
 backend.ch1_only=true;backend.ch2_rgb=true;
 const neon_isp_session_backend_t *ops=fx1_isp_backend_ops();
 assert(ops->claim(&backend,&backend)==NEON_CAMERA_OK);mmio.owner=&backend;
 baseline_profile=p;
 neon_isp_session_profile_t baseline={&p,sizeof(p),1};
 assert(ops->begin(&backend,&config,&baseline)==NEON_CAMERA_PENDING);
 mmio_recovery_done(&mmio,0);arm_and_apply(ops,1);
 for(unsigned profile=2;profile<=4;++profile) {
  sample();a.identity.frame=w.identity.frame=profile*8;
  assert(native_process(&n,&a,&w,&p));assert_gain_mapping(&n,n.input_gain,&p);
  /* Startup and live IQ use the same compiled 17x13 mesh geometry. */
  assert(p.iq.lsc.nx==baseline_profile.iq.lsc.nx && p.iq.lsc.ny==baseline_profile.iq.lsc.ny);
  neon_isp_session_config_t geometry=test_geometry(&p);
  assert(fx1_isp_iq_valid(&p) && fx1_isp_iq_geometry(&p,&geometry));
  neon_isp_session_transaction_t tx={{&p,sizeof(p),profile},NEON_ISP_APPLY_NEXT,0};
  assert(ops->apply(&backend,&tx)==NEON_CAMERA_PENDING);arm_and_apply(ops,profile);
 }
 assert((mmio.reg[R(TUNE_STATUS)/4]&1u)==1u);
 assert(mmio.reg[R(LSC_PROFILE_SEL)/4]==backend.bank_resident[1]);
 assert(mmio.reg[R(LSC_PROFILE_STATUS)/4]&(1u<<backend.bank_resident[1]));
 for(unsigned i=0;i<4;++i) {
  mmio.reg[(R(TUNE_CH1_BUF0_FRAME)+4u*i)/4]=100u+i;
  mmio.reg[(R(TUNE_CH1_BUF0_PROFILE)+4u*i)/4]=4u;
  mmio.reg[(R(TUNE_CH2_BUF0_FRAME)+4u*i)/4]=100u+i;
  mmio.reg[(R(TUNE_CH2_BUF0_PROFILE)+4u*i)/4]=4u;
 }
 mmio.reg[R(CH1_ODMA_BUF_DONE)/4]=15u;mmio.reg[R(CH2_ODMA_BUF_DONE)/4]=15u;
 unsigned frees=ch1_free_writes,ch2_frees=ch2_free_writes;
 assert(ops->stop(&backend)==NEON_CAMERA_PENDING);
 neon_isp_session_observation_t o;
 for(unsigned i=0;i<8;++i) {
  mmio_recovery_done(&mmio,0);(void)ops->poll(&backend,&o);
  if(i==0) {
   assert(!(o.flags&NEON_ISP_OBS_DRAINED));
   assert(ops->release_outputs(&backend,15u)==NEON_CAMERA_OK);
   assert(ch1_free_writes==frees && ch2_free_writes==ch2_frees); /* stop drains DONE, never grants FREE */
  }
 }
 assert(o.flags&NEON_ISP_OBS_DRAINED);ops->release(&backend,&backend);
 /* Second run with resident firmware's stale 17x9 mesh, selector 1, open
  * load and late/sticky rejection. No FPGA/MMIO reset between the sessions. */
 mmio.reg[R(LSC_MESH_NODES)/4]=17u|(9u<<8);mmio.reg[R(LSC_PROFILE_SEL)/4]=1;
 mmio.reg[R(LSC_PROFILE_STATUS)/4]=0;mmio.reg[R(LSC_CTRL)/4]=1;
 mmio.reg[R(TUNE_MODE)/4]=1;mmio.reg[R(LSC_ERROR)/4]=2;
 mmio.reg[R(LSC_LOAD_STATUS)/4]=M(LSC_LOAD_STATUS_LOAD_BUSY)|(1u<<18);
 mmio.reg[R(TUNE_ACTIVE_ID)/4]=0x220;mmio.reg[R(CH1_ODMA_FRAME_COUNT)/4]=0x24ef;
 mmio.lsc_restart_mode=true;mmio.mesh_prepare_reads=32;
 ch1_free_writes=ch1_done_writes=last_ch1_done=0;
 ch2_free_writes=ch2_done_writes=last_ch2_done=0;
 /* Defer output arming until arm_and_apply supplies the geometry completion. */
 mmio.reg[R(CH1_GEOMETRY_STATUS)/4]=M(CH1_GEOMETRY_STATUS_BUSY);
 p=baseline_profile;
 assert(ops->claim(&backend,&backend)==NEON_CAMERA_OK);
 neon_isp_session_profile_t restart={&p,sizeof(p),1};
 assert(ops->begin(&backend,&config,&restart)==NEON_CAMERA_PENDING);
 mmio_recovery_done(&mmio,0);arm_and_apply(ops,1);
 assert(mmio.reg[R(LSC_MESH_NODES)/4]==(17u|(13u<<8)));
 assert(mmio.lsc_aborts==1 && mmio.lsc_clears==1);clean_errors();
 assert(ops->stop(&backend)==NEON_CAMERA_PENDING);
 for(unsigned j=0;j<8u;++j){mmio_recovery_done(&mmio,0);(void)ops->poll(&backend,&o);}
 assert(o.flags&NEON_ISP_OBS_DRAINED);ops->release(&backend,&backend);
 puts("PASS repeated native begin: stale 17x9/SEL=1/ERROR=2/ID=0x220, abort+W1C+PREP wait, 17x13 startup applied");
 /* Valid-looking stale OUT registers never override geometry ERROR; a
  * validated wrong dimension also faults before either channel gets FREE. */
 for(unsigned scenario=0;scenario<6;++scenario) {
  mmio_init(&mmio);port=mmio_port(&mmio);port.io.write=ch1_write;
  assert(fx1_isp_backend_init(&backend,&port)==NEON_CAMERA_OK);
  backend.ch1_only=true;backend.ch2_rgb=true;
  assert(ops->claim(&backend,&backend)==NEON_CAMERA_OK);mmio.owner=&backend;
  neon_isp_session_profile_t initial={&baseline_profile,sizeof(baseline_profile),1};
  assert(ops->begin(&backend,&config,&initial)==NEON_CAMERA_PENDING);
  mmio_recovery_done(&mmio,0);
  for(unsigned j=0;j<512 && !(mmio.reg[R(TUNE_STATUS)/4]&M(TUNE_STATUS_PENDING));++j)
   (void)ops->poll(&backend,&o);
  assert(mmio.reg[R(TUNE_STATUS)/4]&M(TUNE_STATUS_PENDING));
  mmio.reg[R(CH1_GEOMETRY_STATUS)/4]=M(CH1_GEOMETRY_STATUS_VALID)|(scenario==0?0x10u:0u);
  mmio.reg[R(CH1_RESIZER_OUT_W)/4]=scenario==1?1918u:1920u;
  mmio.reg[R(CH1_RESIZER_OUT_H)/4]=scenario==2?1078u:1080u;
  mmio.reg[R(CH2_GEOMETRY_STATUS)/4]=M(CH2_GEOMETRY_STATUS_VALID)|(scenario==3?M(CH2_GEOMETRY_STATUS_ERROR):0u);
  mmio.reg[R(CH2_RESIZER_OUT_W)/4]=scenario==4?638u:640u;
  mmio.reg[R(CH2_RESIZER_OUT_H)/4]=scenario==5?638u:640u;
  uint32_t free_before=ch1_free_writes;
  (void)ops->poll(&backend,&o);
  assert((o.flags&NEON_ISP_OBS_FAULT) && !backend.outputs_armed);
  assert(!mmio.free_writes && ch1_free_writes==free_before && mmio.reg[R(OUTPUT_ENABLE)/4]==6u);
  assert(!mmio.reg[R(CH2_ODMA_BUF_FREE)/4]);
  assert(!(mmio.reg[R(DMA_CTRL)/4]&3u));
  assert(ops->stop(&backend)==NEON_CAMERA_PENDING);
  for(unsigned j=0;j<8;++j) {mmio_recovery_done(&mmio,0);(void)ops->poll(&backend,&o);}
  assert(o.flags&NEON_ISP_OBS_DRAINED);ops->release(&backend,&backend);
 }
 assert(!rejected_mask_writes && mask_writes==8u);
 puts("PASS MAS stopped setup: OUTPUT_ENABLE=6 in SETUP_REST before TUNE_MODE/ISP_EN; CH1 configuration before enable; FREE before DMA; late mask writes rejected");
 puts("PASS CH1 NV12 FullRes: CH0 off, CH2 RGB888 640x640, crop/resizer bypass/stride/4 addresses, unsettled/busy/error/wrong W/H arm gates, DONE->FREE on all slots and stop drain");
 puts("PASS native live MMIO: startup + 3 updates, NR/BPC/4 EE LUT readbacks, bank 1/recycling, LSC validation-before-select; LSC_ERROR/TUNE_ERROR/EE error clear (host model only)");
 return 0;
}
