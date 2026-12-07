/* Snapshot-only AWB collection. No UART or numerical worker in this path. */
#define CAPTURE_ZONES 256u
#define CAPTURE_HISTORY 4u
typedef struct {
 neon_isp_stats_identity_t identity;
 uint32_t columns,rows;
 neon_isp_awb_zone_t global,zones[CAPTURE_ZONES];
} capture_awb_t;
static struct {
 neon_isp_stats_sample_t scratch;
 capture_awb_t recent[CAPTURE_HISTORY],archive;
 uint32_t head;
 bool collecting,matched;
} capture_meta __attribute__((section(".workspace")));
static uint32_t archive_context,archive_identity_valid;
static uint32_t crc_byte(uint32_t c,uint8_t b);
static bool capture_select(void *u,unsigned e,uint32_t frame,uint32_t profile,uint32_t context)
{
 (void)u;(void)e;
 return capture_meta.collecting && !capture_meta.matched &&
  (!snapshot_found || (frame==archive_frame && profile==archive_profile && context==archive_context));
}
static bool capture_identity_matches(const neon_isp_stats_identity_t *id)
{
 /* Output CSRs export frame/profile, not statistics context. Compare leased
  * stats context to the profile configuration frozen when snap began. Native
  * live profiles preserve this context (candidate starts as work.profile). */
 const uint32_t required=NEON_ISP_ID_FRAME|NEON_ISP_ID_PROFILE;
 return snapshot_found && (archive_identity_valid&required)==required && id->valid && !id->overflow &&
  id->frame==archive_frame && id->profile==archive_profile && id->context==archive_context &&
  id->width==WIDTH && id->height==HEIGHT;
}
static void capture_match(void)
{
 if(!capture_meta.collecting || capture_meta.matched)return;
 for(unsigned i=0;i<CAPTURE_HISTORY;++i)
  if(capture_identity_matches(&capture_meta.recent[i].identity)) {
   capture_meta.archive=capture_meta.recent[i];capture_meta.matched=true;return;
  }
}
static void capture_drain(void)
{
 if(!(work.config.stats_capture_mask&2u))return;
 for(unsigned i=0;i<2;++i) {
  neon_camera_result_t r=fx1_isp_backend_read_stats_selected(&work.backend,1,&capture_meta.scratch,capture_select,0);
  if(r!=NEON_CAMERA_OK) {
   if(r!=NEON_CAMERA_NO_DATA && r!=NEON_CAMERA_BUSY && r!=NEON_CAMERA_CANCELLED && r!=NEON_CAMERA_INVALID)
    fault=0xFC00u+(uint32_t)r;
   continue;
  }
  const neon_isp_awb_snapshot_t *s=&capture_meta.scratch.data.awb;
  if(!s->identity.valid || s->identity.overflow || !s->columns || !s->rows || s->columns*s->rows>CAPTURE_ZONES)continue;
  capture_awb_t *dst=&capture_meta.recent[capture_meta.head++%CAPTURE_HISTORY];
  dst->identity=s->identity;dst->columns=s->columns;dst->rows=s->rows;dst->global=s->global;
  memcpy(dst->zones,s->zones,s->columns*s->rows*sizeof(s->zones[0]));
  capture_match();
 }
}
/* Versioned ASCII side channel; CRC covers all AWBMETA/AWBZONE bytes including CRLF. */
static uint32_t meta_crc;
static void meta_text(const char *s)
{ while(*s) {uint8_t c=(uint8_t)*s++;meta_crc=crc_byte(meta_crc,c);uart_put(c);} }
static void meta_word(uint32_t v)
{
 const char *digits="0123456789abcdef";char out[10];out[0]=' ';
 for(unsigned i=0;i<8;++i)out[i+1]=digits[(v>>(28u-4u*i))&15u];
 out[9]=0;meta_text(out);
}
static void meta_zone(uint32_t i,const neon_isp_awb_zone_t *z)
{
 meta_text("AWBZONE");meta_word(i);
 meta_word((uint32_t)(z->red>>32));meta_word((uint32_t)z->red);
 meta_word((uint32_t)(z->green>>32));meta_word((uint32_t)z->green);
 meta_word((uint32_t)(z->blue>>32));meta_word((uint32_t)z->blue);meta_word(z->cells);meta_text("\r\n");
}
static void dump_metadata(void)
{
 if(!archive_valid || fault) {text("META FAIL no valid app archive; use snap\r\n");return;}
 const capture_awb_t *s=&capture_meta.archive;
 meta_crc=0xffffffffu;
 meta_text("AWBMETA");meta_word(1);meta_word(archive_frame);meta_word(archive_profile);meta_word(archive_context);
 meta_word(WIDTH);meta_word(HEIGHT);meta_word(archive_stream_errors);meta_word(capture_meta.matched);
 meta_word(capture_meta.matched?s->columns:0);meta_word(capture_meta.matched?s->rows:0);
 meta_word(archive_identity_valid);meta_word(capture_meta.matched?s->identity.drops:0);meta_word((work.config.stats_capture_mask>>1)&1u);meta_text("\r\n");
 if(capture_meta.matched) {
  meta_zone(0xffffffffu,&s->global);
  for(unsigned i=0;i<s->columns*s->rows;++i)meta_zone(i,&s->zones[i]);
 }
 uint32_t checksum=~meta_crc;
 text("AWBMETA CRC32 0x");hex(checksum);text("\r\n");
}
