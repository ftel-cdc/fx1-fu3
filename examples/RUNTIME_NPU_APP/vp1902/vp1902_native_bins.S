.section .rodata.native_bins,"a"
.balign 8
.global native_sensor,native_sensor_end,native_tuning,native_tuning_end
native_sensor:
.incbin "fpt.sensormodule.sony_imx274.bin"
native_sensor_end:
.balign 8
native_tuning:
.incbin "fpt.tuned.sony_imx274.bin"
native_tuning_end:
.section .note.GNU-stack,"",@progbits
