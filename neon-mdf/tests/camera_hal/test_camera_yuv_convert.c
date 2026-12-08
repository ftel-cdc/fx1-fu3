/* CPU memory tests, without ISP/encoder emulation or fabricated DONE events. */
#include "neon_camera_yuv_convert.h"
#include "test_common.h"
#include <inttypes.h>
#include <errno.h>
#include <stdlib.h>

typedef struct { bool shared_seen, planar_seen; } log_state_t;
static void print_log(void *user, const char *key, uint64_t value)
{
    log_state_t *s = user;
    printf("%s=0x%" PRIx64 "\n", key, value);
    if (!strcmp(key, "Y_SHARED")) s->shared_seen = value == 1u;
    if (!strcmp(key, "PLANAR_CHECK_OK")) s->planar_seen = value == 1u;
}

/* Print the first row's first 16 Y/UV bytes and the corresponding 8 U/V samples. */
static void print_decimal_samples(const char *label, const uint8_t *samples, size_t count)
{
    printf("%s", label);
    for (size_t i = 0; i < count; ++i) printf(" %u", (unsigned)samples[i]);
    putchar('\n');
}

static void print_before_convert(const neon_camera_yuv_convert_config_t *c)
{
    printf("HOST_CPU_CONVERT_SAMPLES: %" PRIu32 "x%" PRIu32 " (first row)\n", c->width, c->height);
    puts("YUV_SAMPLE_BASE=10");
    print_decimal_samples("NV12_BEFORE_Y", c->frame, 16);
    print_decimal_samples("NV12_BEFORE_UV", c->uv, 16);
}

static void print_after_convert(const neon_camera_i420_layout_t *l)
{
    print_decimal_samples("I420_AFTER_Y", l->y, 16);
    print_decimal_samples("I420_AFTER_U", l->u, 8);
    print_decimal_samples("I420_AFTER_V", l->v, 8);
}

static void test_known_chroma(void)
{
    uint8_t memory[416], source[192], before[256];
    static const uint8_t uv[16] = {0x11,0x81,0x22,0x82,0x33,0x83,0x44,0x84,
        0x55,0x85,0x66,0x86,0x77,0x87,0x88,0x88};
    static const uint8_t u[8] = {0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88};
    static const uint8_t v[8] = {0x81,0x82,0x83,0x84,0x85,0x86,0x87,0x88};
    memset(memory, 0xa5, sizeof memory); memset(source, 0xee, sizeof source);
    for (size_t i = 0; i < sizeof before; ++i) memory[16+i] = (uint8_t)i;
    memcpy(before, memory+16, sizeof before);
    for (size_t row = 0; row < 8; ++row) memcpy(source+row*24, uv, 16);
    neon_camera_yuv_convert_config_t c = {.frame=memory+16,.frame_bytes=384,
        .uv=source,.uv_bytes=184,.width=16,.height=16,.y_stride=16,.uv_stride=24};
    neon_camera_i420_layout_t l;
    neon_camera_yuv_convert_report_t r;
    print_before_convert(&c);
    neon_camera_yuv_convert_result_t result = neon_camera_nv12_to_i420(&c,&l,&r);
    CHECK_EQ(result,NEON_CAMERA_YUV_CONVERT_OK);
    if (result != NEON_CAMERA_YUV_CONVERT_OK) return;
    print_after_convert(&l);
    CHECK(l.y==c.frame && l.u==c.frame+256 && l.v==c.frame+320);
    CHECK_EQ(memcmp(before,c.frame,sizeof before),0);
    for (size_t row=0; row<8; ++row) {
        CHECK_EQ(memcmp(l.u+row*8,u,8),0); CHECK_EQ(memcmp(l.v+row*8,v,8),0);
        CHECK_EQ(memcmp(source+row*24,uv,16),0);
        for (size_t x=16; x<24; ++x) CHECK_EQ(source[row*24+x],0xee);
    }
    for (size_t i=0; i<16; ++i) {
        CHECK_EQ(memory[i],0xa5); CHECK_EQ(memory[400+i],0xa5);
    }
    CHECK(r.y_shared && r.y_hash_before==r.y_hash_after);
    CHECK_EQ(r.uv_mismatches,0); CHECK_EQ(r.padding_mismatches,0);
}

static void run_geometry(uint32_t w,uint32_t h,uint32_t stride,bool combined,bool diagnostic)
{
    uint32_t hc=(h+15u)&~UINT32_C(15);
    size_t y=(size_t)w*hc, plane=y/4u, bytes=y+2u*plane;
    size_t uv_bytes=(size_t)stride*(h/2u), uv_offset=(bytes+63u)&~(size_t)63u;
    size_t capacity=combined ? uv_offset+uv_bytes : bytes;
    uint8_t *memory=malloc(capacity+32u), *separate=combined ? NULL : malloc(uv_bytes);
    uint8_t *saved=malloc((size_t)w*h);
    CHECK(memory && (combined || separate) && saved);
    if (!memory || (!combined && !separate) || !saved) {
        free(memory); free(separate); free(saved); return;
    }
    memset(memory,0xa5,capacity+32u);
    uint8_t *frame=memory+16, *uv=combined ? frame+uv_offset : separate;
    memset(uv,0xed,uv_bytes);
    for (size_t i=0; i<(size_t)w*h; ++i) frame[i]=(uint8_t)(i*3u+7u);
    memcpy(saved,frame,(size_t)w*h);
    for (uint32_t row=0; row<h/2u; ++row)
        for (uint32_t x=0; x<w/2u; ++x) {
            uv[(size_t)row*stride+2u*x]=(uint8_t)(row+x);
            uv[(size_t)row*stride+2u*x+1u]=(uint8_t)(row+x+97u);
        }
    neon_camera_yuv_convert_config_t c={.frame=frame,.frame_bytes=capacity,
        .uv=uv,.uv_bytes=uv_bytes,.width=w,.height=h,.y_stride=w,.uv_stride=stride};
    neon_camera_i420_layout_t l;
    neon_camera_yuv_convert_report_t r;
    print_before_convert(&c);
    neon_camera_yuv_convert_result_t result = neon_camera_nv12_to_i420(&c,&l,diagnostic ? &r : NULL);
    CHECK_EQ(result,NEON_CAMERA_YUV_CONVERT_OK);
    if (result != NEON_CAMERA_YUV_CONVERT_OK) {
        free(saved); free(separate); free(memory); return;
    }
    print_after_convert(&l);
    CHECK_EQ(l.coded_height,hc); CHECK_EQ(l.frame_bytes,bytes);
    CHECK_EQ(memcmp(saved,frame,(size_t)w*h),0);
    bool correct=true;
    for (uint32_t row=0; row<hc/2u; ++row) {
        uint32_t expected_row=row<h/2u ? row : h/2u-1u;
        for (uint32_t x=0; x<w/2u; ++x) {
            correct &= l.u[(size_t)row*(w/2u)+x]==(uint8_t)(expected_row+x);
            correct &= l.v[(size_t)row*(w/2u)+x]==(uint8_t)(expected_row+x+97u);
        }
    }
    for (uint32_t row=h; row<hc; ++row)
        correct &= memcmp(frame+(size_t)row*w,saved+(size_t)(h-1u)*w,w)==0;
    for (uint32_t row=0; row<h/2u; ++row)
        for (uint32_t x=0; x<stride; ++x) {
            uint8_t expected=x<w ? (uint8_t)(row+x/2u+((x&1u) ? 97u : 0u)) : 0xed;
            correct &= uv[(size_t)row*stride+x]==expected;
        }
    CHECK(correct);
    for (size_t i=0; i<16; ++i) {
        CHECK_EQ(memory[i],0xa5); CHECK_EQ(memory[16+capacity+i],0xa5);
    }
    if (combined) for (size_t i=bytes; i<uv_offset; ++i) CHECK_EQ(frame[i],0xa5);
    if (diagnostic) {
        CHECK(r.y_shared && r.y_hash_before==r.y_hash_after);
        CHECK_EQ(r.uv_mismatches,0); CHECK_EQ(r.padding_mismatches,0);
        if (w==1920 && h==1080) {
            CHECK_EQ(l.y_bytes,2088960); CHECK_EQ(l.chroma_bytes,522240);
            CHECK_EQ(l.frame_bytes,3133440);
            log_state_t log={0};
            puts("HOST_CPU_CONVERT_CHECK: 1920x1080 stored as 1920x1088");
            neon_camera_yuv_convert_log(&r,print_log,&log);
            CHECK(log.shared_seen && log.planar_seen);
        }
    }
    free(saved); free(separate); free(memory);
}

static void test_strides_padding_and_sizes(void)
{
    run_geometry(16,2,16,false,true);
    run_geometry(16,18,24,false,true);
    run_geometry(176,144,192,true,true);
    run_geometry(1280,720,1344,true,false);
    run_geometry(1920,1080,2048,true,true);
    run_geometry(1920,1088,1920,false,false);
}

static void rejected(neon_camera_yuv_convert_config_t *c,neon_camera_yuv_convert_result_t expected)
{
    neon_camera_i420_layout_t l,old_l;
    neon_camera_yuv_convert_report_t r,old_r;
    memset(&l,0xa5,sizeof l); memcpy(&old_l,&l,sizeof l);
    memset(&r,0xa5,sizeof r); memcpy(&old_r,&r,sizeof r);
    CHECK_EQ(neon_camera_nv12_to_i420(c,&l,&r),expected);
    CHECK_EQ(memcmp(&l,&old_l,sizeof l),0); CHECK_EQ(memcmp(&r,&old_r,sizeof r),0);
}

static void test_preflight_does_not_write(void)
{
    uint8_t memory[1024],source[128],saved[1024];
    memset(memory,0x7c,sizeof memory); memset(source,0x39,sizeof source);
    memcpy(saved,memory,sizeof saved);
    neon_camera_yuv_convert_config_t good={.frame=memory,.frame_bytes=sizeof memory,
        .uv=source,.uv_bytes=sizeof source,.width=16,.height=16,.y_stride=16,.uv_stride=16},c;
    c=good; c.frame_bytes=383; rejected(&c,NEON_CAMERA_YUV_CONVERT_CAPACITY);
    c=good; c.uv_bytes=127; rejected(&c,NEON_CAMERA_YUV_CONVERT_CAPACITY);
    c=good; c.y_stride=32; rejected(&c,NEON_CAMERA_YUV_CONVERT_UNSUPPORTED);
    c=good; c.uv_stride=15; rejected(&c,NEON_CAMERA_YUV_CONVERT_INVALID);
    c=good; c.height=15; rejected(&c,NEON_CAMERA_YUV_CONVERT_INVALID);
    c=good; c.height=0; rejected(&c,NEON_CAMERA_YUV_CONVERT_INVALID);
    c=good; c.width=c.y_stride=c.uv_stride=18; rejected(&c,NEON_CAMERA_YUV_CONVERT_UNSUPPORTED);
    c=good; c.width=c.y_stride=c.uv_stride=2688; rejected(&c,NEON_CAMERA_YUV_CONVERT_UNSUPPORTED);
    c=good; c.height=1090; rejected(&c,NEON_CAMERA_YUV_CONVERT_UNSUPPORTED);
    c=good; c.uv=memory+256; rejected(&c,NEON_CAMERA_YUV_CONVERT_OVERLAP);
    c=good; c.uv=memory; rejected(&c,NEON_CAMERA_YUV_CONVERT_OVERLAP);
    c=good; c.frame=NULL; rejected(&c,NEON_CAMERA_YUV_CONVERT_INVALID);
    c=good; c.frame=(uint8_t *)(UINTPTR_MAX-31u); rejected(&c,NEON_CAMERA_YUV_CONVERT_OVERFLOW);
    c=good; c.uv=(const uint8_t *)(UINTPTR_MAX-31u); rejected(&c,NEON_CAMERA_YUV_CONVERT_OVERFLOW);
    rejected(NULL,NEON_CAMERA_YUV_CONVERT_INVALID);
    CHECK_EQ(memcmp(saved,memory,sizeof saved),0);
    for (size_t i=0; i<sizeof source; ++i) CHECK_EQ(source[i],0x39);
    CHECK_EQ(neon_camera_nv12_to_i420(&good,NULL,NULL),NEON_CAMERA_YUV_CONVERT_OK);
    neon_camera_yuv_convert_log(NULL,NULL,NULL);
}

/* File mode: tightly packed NV12, read from disk; no generated image samples. */
static int convert_image_file(const char *path, uint32_t w, uint32_t h, const char *output)
{
    size_t visible_y = (size_t)w * h, uv_bytes = visible_y / 2u;
    uint32_t hc = (h + 15u) & ~UINT32_C(15);
    size_t planar_bytes = (size_t)w * hc * 3u / 2u;
    FILE *file = fopen(path, "rb");
    if (!file) { perror(path); return EXIT_FAILURE; }
    uint8_t *memory = malloc(planar_bytes + 32u), *input = malloc(visible_y + uv_bytes);
    CHECK(memory && input);
    if (!memory || !input) {
        fclose(file); free(memory); free(input); return TEST_REPORT();
    }
    memset(memory, 0xa5, planar_bytes + 32u);
    uint8_t *frame = memory + 16u;
    bool read_ok = fread(frame, 1, visible_y, file) == visible_y &&
        fread(input + visible_y, 1, uv_bytes, file) == uv_bytes;
    if (read_ok) read_ok = fgetc(file) == EOF && !ferror(file);
    CHECK(read_ok);
    CHECK_EQ(fclose(file), 0);
    if (!read_ok) {
        fprintf(stderr, "Input must contain exactly %zu packed NV12 bytes\n", visible_y + uv_bytes);
        goto cleanup;
    }
    /* Preserve visible Y only for byte-by-byte verification after conversion. */
    memcpy(input, frame, visible_y);
    printf("HOST_CPU_INPUT_FILE=%s\n", path);
    printf("HOST_CPU_INPUT_BYTES=%zu\n", visible_y + uv_bytes);
    neon_camera_yuv_convert_config_t c = {.frame=frame, .frame_bytes=planar_bytes,
        .uv=input + visible_y, .uv_bytes=uv_bytes, .width=w, .height=h,
        .y_stride=w, .uv_stride=w};
    neon_camera_i420_layout_t l;
    neon_camera_yuv_convert_report_t report;
    print_before_convert(&c);
    neon_camera_yuv_convert_result_t result = neon_camera_nv12_to_i420(&c, &l, &report);
    CHECK_EQ(result, NEON_CAMERA_YUV_CONVERT_OK);
    if (result != NEON_CAMERA_YUV_CONVERT_OK) goto cleanup;
    print_after_convert(&l);
    CHECK(l.y == frame && l.u == frame + (size_t)w * hc &&
        l.v == l.u + (size_t)w * hc / 4u);
    CHECK_EQ(memcmp(input, l.y, visible_y), 0);
    bool chroma_ok = true, padding_ok = true, guards_ok = true;
    for (uint32_t row = 0; row < hc / 2u; ++row) {
        uint32_t source_row = row < h / 2u ? row : h / 2u - 1u;
        const uint8_t *uv = input + visible_y + (size_t)source_row * w;
        for (uint32_t x = 0; x < w / 2u; ++x) {
            chroma_ok &= l.u[(size_t)row * (w / 2u) + x] == uv[2u * x];
            chroma_ok &= l.v[(size_t)row * (w / 2u) + x] == uv[2u * x + 1u];
        }
    }
    for (uint32_t row = h; row < hc; ++row)
        padding_ok &= memcmp(l.y + (size_t)row * w, input + (size_t)(h - 1u) * w, w) == 0;
    for (size_t i = 0; i < 16u; ++i)
        guards_ok &= memory[i] == 0xa5 && memory[16u + planar_bytes + i] == 0xa5;
    CHECK(chroma_ok); CHECK(padding_ok); CHECK(guards_ok);
    log_state_t log = {0};
    neon_camera_yuv_convert_log(&report, print_log, &log);
    CHECK(log.shared_seen && log.planar_seen);
    CHECK(report.y_hash_before == report.y_hash_after && !report.uv_mismatches && !report.padding_mismatches);
    if (g_failures) goto cleanup;
    file = fopen(output, "wb");
    CHECK(file != NULL);
    if (!file) { perror(output); goto cleanup; }
    bool written = fwrite(l.y, 1, l.frame_bytes, file) == l.frame_bytes;
    CHECK(written);
    CHECK_EQ(fclose(file), 0);
    printf("HOST_CPU_OUTPUT_FILE=%s\n", output);
    printf("HOST_CPU_CODED_GEOMETRY=%" PRIu32 "x%" PRIu32 "\n", w, hc);
    printf("HOST_CPU_FILE_RESULT=%s\n", g_failures ? "FAIL" : "PASS");
cleanup:
    free(input); free(memory);
    return TEST_REPORT();
}

static bool parse_dimension(const char *text, uint32_t limit, uint32_t *out)
{
    char *end;
    errno = 0;
    unsigned long value = strtoul(text, &end, 10);
    if (errno || !*text || *end || !value || value > limit) return false;
    *out = (uint32_t)value;
    return true;
}

int main(int argc, char **argv)
{
    if (argc != 1) {
        uint32_t w, h;
        if (argc != 5 || !parse_dimension(argv[2], 1920, &w) ||
            !parse_dimension(argv[3], 1088, &h) || (w & 15u) || (h & 1u)) {
            fprintf(stderr, "Usage: %s [input.nv12 width height output_coded.i420]\n", argv[0]);
            return 2;
        }
        return convert_image_file(argv[1], w, h, argv[4]);
    }
    RUN(test_known_chroma);
    RUN(test_strides_padding_and_sizes);
    RUN(test_preflight_does_not_write);
    return TEST_REPORT();
}
