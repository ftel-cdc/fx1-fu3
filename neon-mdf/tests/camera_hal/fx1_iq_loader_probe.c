/* Real RV32 package -> native table loader -> two DDR frames/two banks.
 * This is a hardware-loader diagnostic, not sensor feedback or 3A convergence. */
#include "neon_camera_freertos.h"
#include "neon_freertos_fx1.h"
#include "fx1_fw.h"
#include "fx1_isp/fx1_isp_csr.h"
#include <stdalign.h>
#ifndef FX1_IQ_PROBE_FRAMES
#define FX1_IQ_PROBE_FRAMES 2u
#endif
extern const unsigned char camera_sensor_bin[],camera_sensor_bin_end[],camera_tuning_bin[],camera_tuning_bin_end[];
static alignas(16) unsigned char workspace[128u*1024u];
static fx1_isp_profile_t profile;
static neon_camera_freertos_t camera;
#ifdef FX1_IQ_PROBE_FIRST_RESIDENT
static void (*real_write)(void *,uint32_t,uint32_t);
static bool resident_forced;
/* Diagnostic only. This callback executes in the existing owner, never in the
 * client task. Change the chosen destination, not hardware readback or locks. */
static void resident_probe_write(void *user,uint32_t offset,uint32_t value)
{
    fx1_isp_backend_t *b=&camera.backend;
    if(offset==FX1_ISP_LSC_PROFILE_SEL_OFFSET && !resident_forced) {
        b->resident=FX1_IQ_PROBE_FIRST_RESIDENT;
        value=FX1_IQ_PROBE_FIRST_RESIDENT;resident_forced=true;
        fx1_log_hex("PROBE_FORCED_RESIDENT",value);
    }
    uint32_t before=b->port.io.read(user,FX1_ISP_LSC_ERROR_OFFSET);
    real_write(user,offset,value);
    b->port.io.barrier(user);
    uint32_t after=b->port.io.read(user,FX1_ISP_LSC_ERROR_OFFSET);
    if(before!=after || offset==FX1_ISP_LSC_LOAD_CTRL_OFFSET || offset==FX1_ISP_LSC_PROFILE_SEL_OFFSET) {
        fx1_log_hex("PROBE_WRITE_OFFSET",offset);fx1_log_hex("PROBE_WRITE_VALUE",value);
        fx1_log_hex("PROBE_LSC_ERROR_BEFORE",before);fx1_log_hex("PROBE_LSC_ERROR_AFTER",after);
        fx1_log_hex("PROBE_TUNE_MODE",b->port.io.read(user,FX1_ISP_TUNE_MODE_OFFSET));
        fx1_log_hex("PROBE_LSC_STATUS",b->port.io.read(user,FX1_ISP_LSC_PROFILE_STATUS_OFFSET));
    }
}
#endif
static neon_camera_reply_t command(neon_camera_command_t c)
{
    neon_camera_ticket_t ticket;neon_camera_reply_t reply;
    configASSERT(neon_camera_freertos_enqueue(&camera,&c,&ticket)==NEON_CAMERA_OK);
    while(neon_camera_freertos_collect(&camera,ticket,&reply)==NEON_CAMERA_NO_DATA) vTaskDelay(1);
    if(reply.status.last_error!=NEON_CAMERA_OK) {
        fx1_log_hex("NATIVE_TUNE_ERROR",reply.status.hardware.tune_error);
        fx1_log_hex("NATIVE_LSC_ERROR",reply.status.hardware.lsc_error);
        fx1_log_hex("NATIVE_EE_STATUS",reply.status.hardware.ee_status);
        fx1_log_hex("NATIVE_LSC_PROFILE",reply.status.hardware.lsc_profile_status);
        fx1_log_hex("NATIVE_LSC_LOAD",reply.status.hardware.lsc_load_status);
        fx1_log_hex("NATIVE_LOAD_STAGE",reply.status.hardware.profile_load_stage);
        fx1_log_hex("NATIVE_TUNE_STATUS",reply.status.hardware.tune_status);
        fx1_log_hex("NATIVE_TUNE_MODE",reply.status.hardware.tune_mode);fx1_fail(0xce01);
    }
    return reply;
}
static void application(void *unused)
{
    (void)unused;
    neon_camera_reply_t r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_START});
    configASSERT(r.result==NEON_CAMERA_PENDING);uint64_t generation=r.status.generation;
    for(unsigned i=0;i<FX1_IQ_PROBE_FRAMES;++i) {
        do {
            r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_SUBMIT,.generation=generation,.input={.slot=i,.tag=100+i}});
            if(r.result==NEON_CAMERA_BUSY) vTaskDelay(1);
        } while(r.result==NEON_CAMERA_BUSY);
        configASSERT(r.result==NEON_CAMERA_OK);
        do {
            r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_ACQUIRE,.generation=generation});
            if(r.result==NEON_CAMERA_NO_DATA) vTaskDelay(1);
        } while(r.result==NEON_CAMERA_NO_DATA);
        configASSERT(r.result==NEON_CAMERA_OK && r.frame.identity.profile_id==7+i && r.frame.identity.ingress_frame==1+i);
        fx1_log_hex("NATIVE_FRAME",r.frame.identity.ingress_frame);fx1_log_hex("NATIVE_PROFILE",r.frame.identity.profile_id);
        fx1_log_hex("NATIVE_LSC_ON_FRAME",r.status.hardware.lsc_profile_status);
        neon_camera_frame_t frame=r.frame;
        r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_RETURN,.generation=generation,.frame=frame});configASSERT(r.result==NEON_CAMERA_OK);
        r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_COLLECT_REQUEST,.generation=generation});configASSERT(r.result==NEON_CAMERA_OK);
        if(i+1u<FX1_IQ_PROBE_FRAMES) {
            r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_APPLY,.generation=generation,
                .transaction={.profile={&profile,sizeof(profile),8+i},.mode=NEON_ISP_APPLY_NEXT}});
            configASSERT(r.result==NEON_CAMERA_PENDING);
            /* DDR must supply the activating SOF after hardware acceptance.
             * APPLIED cannot occur until that SOF; API PENDING may still load. */
            TickType_t queued=xTaskGetTickCount();
            do {
                vTaskDelay(1);
                r=command((neon_camera_command_t){.kind=NEON_CAMERA_CMD_STATUS,.generation=generation});
                configASSERT(xTaskGetTickCount()-queued<pdMS_TO_TICKS(10000));
            } while(r.status.profile_progress!=NEON_CAMERA_PROFILE_ARMED);
            configASSERT(r.status.profile_id==8+i);
        }
    }
    configASSERT(neon_camera_freertos_stop(&camera,generation)==NEON_CAMERA_PENDING);
    neon_camera_status_t s;
    do {vTaskDelay(1);neon_camera_freertos_status(&camera,&s);configASSERT(s.last_error==NEON_CAMERA_OK);} while(s.claimed);
    fx1_log_hex("NATIVE_FRAME_COUNT",FX1_IQ_PROBE_FRAMES);
    fx1_puts("[PASS] NATIVE_IQ_LOADER: authored BLC/LSC/WB/CCM/gamma/EE; no sensor/3A acceptance\n");fx1_pass();
}
int main(void)
{
    NEON_FX1_FreeRTOS_Init();
    size_t sn=(size_t)(camera_sensor_bin_end-camera_sensor_bin),tn=(size_t)(camera_tuning_bin_end-camera_tuning_bin);
    fpt_3a_info_t info;fpt_3a_config_t ac={FPT_3A_ABI_VERSION,2592,1944,10,0,0};
    configASSERT(fpt_3a_context_size()<=sizeof(workspace));
    configASSERT(fpt_3a_init(workspace,sizeof(workspace),&ac,camera_sensor_bin,sn,camera_tuning_bin,tn,&info)==FPT_3A_OK);
    fpt_3a_reset(workspace);
    fpt_iq_config_t ic={FPT_IQ_ABI_VERSION,2592,1944,10,0};neon_fpt_iq_adapter_t adapter={0};
    configASSERT(neon_fpt_iq_init(&adapter,workspace,sizeof(workspace),&ic,camera_sensor_bin,sn,camera_tuning_bin,tn)==FPT_IQ_OK);
    profile.abi=FX1_ISP_PROFILE_ABI;configASSERT(neon_fpt_iq_startup(&adapter,&info,&profile.iq)==FPT_IQ_OK);
    neon_camera_freertos_config_t c={.irq_priority=2,.worker_priority=3,.stack_words=4096,.storm_budget=32,.poll_ticks=1,.timeout_ticks=pdMS_TO_TICKS(10000),
        .session={.baseline={&profile,sizeof(profile),7},.stream={.width=2592,.height=1944,.raw_stride=5184,.y_stride=2592,.uv_stride=2592,
            .raw_depth=10,.bayer_pattern=0,.source=NEON_ISP_SOURCE_DDR,.input_policy=NEON_ISP_INPUT_CROP,.dma_alignment=16}}};
    for(unsigned i=0;i<4;++i) {
        c.session.stream.inputs[i]=(neon_isp_session_span_t){0x81000000u+i*0x1000000u,2592u*1944u*2u};
        c.session.stream.outputs[i]=(neon_isp_session_buffer_t){{0x88000000u+i*0x1000000u,2592u*1944u},
            {0x88800000u+i*0x1000000u,2592u*1944u/2u}};
    }
    configASSERT(neon_camera_freertos_create(&camera,&c)==NEON_CAMERA_OK);
#ifdef FX1_IQ_PROBE_FIRST_RESIDENT
    real_write=camera.backend.port.io.write;
    camera.backend.port.io.write=resident_probe_write;
#endif
    configASSERT(xTaskCreate(application,"IQ loader probe",4096,NULL,1,NULL)==pdPASS);
    vTaskStartScheduler();fx1_fail(0xceff);
}
