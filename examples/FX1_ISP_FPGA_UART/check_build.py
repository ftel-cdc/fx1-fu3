import pathlib,subprocess,sys,re
b=pathlib.Path(sys.argv[1]);prefix=sys.argv[2]
image=b/'fx1_isp_fpga_uart.bin';elf=b/'fx1_isp_fpga_uart.elf'
n=image.stat().st_size;padded=(n+127)//128*128
if not 0<n<=padded<=49152: raise SystemExit("FAIL: loader image size")
h=subprocess.check_output([prefix+'readelf','-h',str(elf)],text=True)
if not re.search(r'Entry point address:\s+0x14000\b',h): raise SystemExit('FAIL: entry')
if 'ELF32' not in h or 'RISC-V' not in h: raise SystemExit('FAIL: architecture')
undefined=subprocess.check_output([prefix+'nm','-u',str(elf)],text=True)
if undefined.strip(): raise SystemExit('FAIL: undefined symbols: '+undefined)
syms=subprocess.check_output([prefix+'nm',str(elf)],text=True)
for name in ('neon_csi','neon_phy','isp_ae_update_for_mode_stateful','isp_awb_update_for_lux_stateful','sensor_start'):
    if name in syms: raise SystemExit('FAIL: unexpected source/native dependency: '+name)
print(f'PASS: entry=0x14000, binary={n}, XMODEM={padded}/49152 bytes; no unresolved symbols')
subprocess.run([prefix+'size',str(elf)],check=True)
