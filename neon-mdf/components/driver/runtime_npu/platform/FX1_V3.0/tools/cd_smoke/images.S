    .section .img, "aw"
    .globl img_start
img_start:
    .incbin "dram_init.bin"
    .globl img_end
img_end:
    .section .gold, "a"
    .globl gold_start
gold_start:
    .incbin "dram_golden.bin"
