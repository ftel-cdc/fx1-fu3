import pathlib,subprocess,sys,re
b=pathlib.Path(sys.argv[1]);prefix=sys.argv[2]
image=b/'fx1_isp_fpga_uart.bin';elf=b/'fx1_isp_fpga_uart.elf'
n=image.stat().st_size;padded=(n+127)//128*128
if not 0<n<=padded<=204800: raise SystemExit("FAIL: 200 KiB loader image size")
h=subprocess.check_output([prefix+'readelf','-h',str(elf)],text=True)
if not re.search(r'Entry point address:\s+0xc0000000\b',h): raise SystemExit('FAIL: entry')
if 'ELF32' not in h or 'RISC-V' not in h: raise SystemExit('FAIL: architecture')
undefined=subprocess.check_output([prefix+'nm','-u',str(elf)],text=True)
if undefined.strip(): raise SystemExit('FAIL: undefined symbols: '+undefined)
syms=subprocess.check_output([prefix+'nm',str(elf)],text=True)
addresses={name:int(value,16) for value,name in re.findall(r'^([0-9a-fA-F]+)\s+\w\s+(\S+)$',syms,re.M)}
if not (addresses['_start']==0xC0000000 and
        0xC0040000<=addresses['__data_start']<=addresses['__bss_end']<=0xC0080000-8192 and
        addresses['__stack_top']==0xC0080000 and
        0xD1000000<=addresses['__work_start']<=addresses['__work_end']<=0xD1100000):
    raise SystemExit('FAIL: shared SRAM data/stack/workspace layout')
for name in ('neon_csi','neon_phy','isp_ae_update_for_mode_stateful','isp_awb_update_for_lux_stateful','sensor_start'):
    if name in syms: raise SystemExit('FAIL: unexpected source/native dependency: '+name)
print(f'PASS: entry=0xc0000000, data=0xc0040000, stack=0xc0080000, binary={n}, XMODEM={padded}/204800 bytes; no unresolved symbols')
subprocess.run([prefix+'size',str(elf)],check=True)
