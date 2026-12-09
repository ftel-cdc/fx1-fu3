# DDR replay result

Completed 8 frames, active 2686x1518, stride 2688.
Polled peak unretired contexts = 0.
Timestamp values are VP ISP counter ticks.
Profile enables WB/DG, demosaic, CSC and NV12 output. IQ table consumers and 3A are disabled.
Per-block pixel handshake and FPGA timing remain unmeasured.

|Frame|Slot|SOF|EOF|Duration|Gap from previous EOF|
|---|---|---|---|---|---|
|1|0|358966406|367059854|8093448|-|
|2|1|367071296|375157504|8086208|11442|
|3|2|375168444|383255546|8087102|10940|
|4|3|383267117|391349288|8082171|11571|
|5|0|395789991|403870721|8080730|4440703|
|6|1|407998873|416074525|8075652|4128152|
|7|2|420447356|428522420|8075064|4372831|
|8|3|432885136|440961285|8076149|4362716|

ISP_IDMA reads=72960 read_bytes=65372160 read_done=72960 read_errors=0 read_lo=0x81000000 read_hi=0x82fcafff writes=0 write_bytes=0 write_done=0 write_errors=0 outstanding=0
ISP_ODMA reads=0 read_bytes=0 read_done=0 read_errors=0 writes=61480 write_bytes=48928176 write_done=61480 write_errors=0 write_lo=0x88000000 write_hi=0x89df217d outstanding=0

ELF SHA256 b95c2bbe63e76230c8be781fa93b9b9a6058f925dfbaddc1ffeb334a7c9024c3
RAW SHA256 4eb01957681981c57bef6527c4db192198b19699c074610485676b2f4c78903a
