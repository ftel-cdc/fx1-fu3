.section .rodata.native_bins,"a"
.balign 8
.global native_sensor,native_sensor_end,native_tuning,native_tuning_end
native_sensor:
.incbin "native_sdk/out/imx274-fx1-softfloat/bins/fpt.sensormodule.sony_imx274.bin"
native_sensor_end:
.balign 8
native_tuning:
.incbin "native_sdk/out/imx274-fx1-softfloat/bins/fpt.tuned.sony_imx274.bin"
native_tuning_end:
.section .note.GNU-stack,"",@progbits
