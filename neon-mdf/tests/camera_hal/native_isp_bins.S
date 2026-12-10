/* Run make from camera_hal; these are the same receiver-local immutable bins
 * embedded by the STREAM application, with no producer dependency. */
.section .rodata
.balign 16
.global camera_sensor_bin, camera_sensor_bin_end
camera_sensor_bin:
.incbin "../../components/neon_camera_runtime/tuning/imx274/fpt.sensormodule.sony_imx274.bin"
camera_sensor_bin_end:
.balign 16
.global camera_tuning_bin, camera_tuning_bin_end
camera_tuning_bin:
.incbin "../../components/neon_camera_runtime/tuning/imx274/fpt.tuned.sony_imx274.bin"
camera_tuning_bin_end:
.section .note.GNU-stack,"",@progbits
