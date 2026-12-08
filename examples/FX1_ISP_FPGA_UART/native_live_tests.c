/* Real native mapping through the real backend/table loader, host MMIO model. */
#define main native_algorithm_tests_unused
#include "native_tests.c"
#undef main
#include "isp/neon_isp_claim.h"
#define CHECK(expr) assert(expr)
#include "host/isp_runtime_mmio.h"
static isp_mmio_t mmio;
static fx1_isp_backend_t backend;
static fx1_isp_profile_t baseline_profile;
static void clean_errors(void)
{
 assert(mmio.reg[R(LSC_ERROR)/4]==0);
 assert(!(mmio.reg[R(EE_STATUS)/4]&M(EE_STATUS_ERROR)));
 assert(mmio.reg[R(TUNE_ERROR)/4]==0);
}
static void arm_and_apply(const neon_isp_session_backend_t *ops,unsigned profile)
{
 neon_isp_session_observation_t o;
 for(unsigned i=0;i<512 && !(mmio.reg[R(TUNE_STATUS)/4]&M(TUNE_STATUS_PENDING));++i) {
  neon_camera_result_t r=ops->poll(&backend,&o);
  assert(r==NEON_CAMERA_OK || r==NEON_CAMERA_NO_DATA || r==NEON_CAMERA_PENDING);
  if(o.flags&NEON_ISP_OBS_FAULT)fprintf(stderr,"native live fault: profile=%u phase=%u table=%u index=%u\n",profile,backend.phase,backend.table_stage,backend.table_index);
  assert(!(o.flags&NEON_ISP_OBS_FAULT));clean_errors();
 }
 assert(mmio.reg[R(TUNE_STATUS)/4]&M(TUNE_STATUS_PENDING));
 mmio_admit(&mmio);
 assert(ops->poll(&backend,&o)==NEON_CAMERA_OK);
 assert((o.flags&NEON_ISP_OBS_APPLIED) && o.applied_id==profile);clean_errors();
 unsigned bank=mmio.reg[R(TUNE_STATUS)/4]&1u,resident=backend.bank_resident[bank];
 assert(mmio.nr[bank][16]==p.iq.noise.variance_curve[16]);
 assert(mmio.bpc[bank][1]==(p.iq.bpc.points[1].x|((uint32_t)p.iq.bpc.points[1].y<<16)));
 assert(mmio.ee[resident][0][63]==p.iq.ee.luma_q15[63]);
 assert(mmio.ee[resident][1][63]==p.iq.ee.activity_q15[63]);
 assert(mmio.ee[resident][2][31]==p.iq.ee.contrast_pos_q15[31]);
 assert(mmio.ee[resident][3][31]==p.iq.ee.contrast_neg_q15[31]);
}
int main(void)
{
 (void)mmio_retire; /* Output retirement is covered by the owner/session suites. */
 fpga_profile(&p);assert(test_native_init(&n,&p));install_gain_fixture(&n);
 assert(native_gain_iq(&n,256,&p));assert_gain_mapping(&n,256,&p);
 neon_isp_session_config_t config=test_geometry(&p);config.stream_drop=true;
 for(unsigned i=0;i<4;++i) {
  uint32_t base=0xd2000000u+i*0x400000u;
  config.outputs[i].y=(neon_isp_session_span_t){base,Y_DMA_BYTES};
  config.outputs[i].uv=(neon_isp_session_span_t){base+Y_DMA_BYTES,UV_DMA_BYTES};
 }
 mmio_init(&mmio);fx1_isp_backend_port_t port=mmio_port(&mmio);
 assert(fx1_isp_backend_init(&backend,&port)==NEON_CAMERA_OK);
 const neon_isp_session_backend_t *ops=fx1_isp_backend_ops();
 assert(ops->claim(&backend,&backend)==NEON_CAMERA_OK);mmio.owner=&backend;
 baseline_profile=p;
 neon_isp_session_profile_t baseline={&p,sizeof(p),1};
 assert(ops->begin(&backend,&config,&baseline)==NEON_CAMERA_PENDING);
 mmio_recovery_done(&mmio,0);arm_and_apply(ops,1);
 for(unsigned profile=2;profile<=4;++profile) {
  sample();a.identity.frame=w.identity.frame=profile*8;
  assert(native_process(&n,&a,&w,&p));assert_gain_mapping(&n,256,&p);
  /* Actual package disables LSC. Also retain the baseline csrw mesh to test
   * validated resident selection across recycling; mesh geometry is global
   * and cannot change from csrw 17x9 to SDK 17x13 in a live transaction. */
  if(profile>=3)p.iq.lsc=baseline_profile.iq.lsc;
  neon_isp_session_config_t geometry=test_geometry(&p);
  assert(fx1_isp_iq_valid(&p) && fx1_isp_iq_geometry(&p,&geometry));
  neon_isp_session_transaction_t tx={{&p,sizeof(p),profile},NEON_ISP_APPLY_NEXT,0};
  assert(ops->apply(&backend,&tx)==NEON_CAMERA_PENDING);arm_and_apply(ops,profile);
 }
 assert((mmio.reg[R(TUNE_STATUS)/4]&1u)==1u);
 assert(mmio.reg[R(LSC_PROFILE_SEL)/4]==backend.bank_resident[1]);
 assert(mmio.reg[R(LSC_PROFILE_STATUS)/4]&(1u<<backend.bank_resident[1]));
 assert(ops->stop(&backend)==NEON_CAMERA_PENDING);
 neon_isp_session_observation_t o;
 for(unsigned i=0;i<8;++i) {mmio_recovery_done(&mmio,0);(void)ops->poll(&backend,&o);}
 assert(o.flags&NEON_ISP_OBS_DRAINED);ops->release(&backend,&backend);
 puts("PASS native live MMIO: startup + 3 updates, NR/BPC/4 EE LUT readbacks, bank 1/recycling, LSC validation-before-select; LSC_ERROR/TUNE_ERROR/EE error clear (host model only)");
 return 0;
}
