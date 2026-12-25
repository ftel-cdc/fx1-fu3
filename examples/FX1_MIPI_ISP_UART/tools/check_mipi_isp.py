"""Audit every archive member and the linked output; no FPGA execution claim."""
import hashlib,json,pathlib,re,struct,subprocess,sys
b=pathlib.Path(sys.argv[1]).resolve();prefix=sys.argv[2]
app=pathlib.Path(__file__).resolve().parents[1]
component=app.parents[1]/'neon-mdf/components/neon_camera_runtime'
libdir=component/'algorithms/isp_3a/lib/fx1'
packages=component/'tuning/imx274'

def run(tool,*args):
    return subprocess.check_output([prefix+tool,*map(str,args)],text=True)

def audit(path):
    headers=run('readelf','-h',path)
    assert 'ELF64' not in headers and 'ELF32' in headers, (path,'ELF class')
    assert all(m.strip()=='RISC-V' for m in re.findall(r'Machine:\s+([^\n]+)',headers)), (path,'machine')
    flags=re.findall(r'Flags:\s+(0x[0-9a-f]+)',headers)
    assert flags and all((int(f,16)&6)==0 for f in flags), (path,'hard float ABI')
    arch=re.findall(r'Tag_RISCV_arch:\s*"([^"]+)"',run('readelf','-A',path))
    assert len(arch)==len(flags), (path,'missing member ISA attributes')
    for a in arch:
        assert a.startswith('rv32i') and not re.search(r'_(?:a|f|d|q|zfinx|zdinx|za\w*)\d',a), (path,a)
    dis=run('objdump','-d','--no-show-raw-insn',path)
    ops=re.findall(r'^\s*[0-9a-f]+:\s+(\S+)',dis,re.M)
    assert ops and not any(re.match(r'(?:c\.)?(?:f(?:l[wdq]|s[wdq]|add|sub|mul|div|sqrt|sgnj|min|max|cvt|mv|eq|lt|le|class)|amo|lr\.|sc\.)',op) for op in ops), (path,'FPU/atomic instruction')
    return {'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),'members':len(flags),'isa':sorted(set(arch)),'instructions':len(ops)}

manifest=json.loads((component/'SOURCES.json').read_text())
for r in manifest:
    copied=component/r['copy']
    assert not copied.is_symlink() and copied.stat().st_nlink==1, (copied,'physical copy required')
    assert hashlib.sha256(copied.read_bytes()).hexdigest()==r['sha256'], r
elf=b/'fx1_mipi_isp_uart.elf';binary=b/'fx1_mipi_isp_uart.bin'
archives=[libdir/name for name in ('libisp_sdk.a','libisp_3a.a','libisp_iq.a')]
link_inputs=re.findall(r'^LOAD (.+)$',(b/'fx1_mipi_isp_uart.map').read_text(),re.M)
for archive in archives:
    assert str(archive) in link_inputs, (archive,'component archive not linked')
allowed=(str(component),str(component.parent/'driver'),str(b))
assert all(p.startswith(allowed) or p.endswith('/libgcc.a') for p in link_inputs), 'unexpected link input'
report={str(p):audit(p) for p in [*archives,elf]}
report['link_inputs']=link_inputs
h=run('readelf','-h',elf)
assert re.search(r'Entry point address:\s+0xc0000000\b',h), 'entry'
assert not run('nm','-u',elf).strip(), 'undefined symbols'
syms=run('nm',elf)
for name in ('isp_ae_update_for_mode_stateful','isp_awb_update_for_lux_stateful_debug','isp_iq_frame_setting_with_triggers','isp_package_decode','sensor_apply','sensor_quantize','sensor_write_register','sensor_read_register','imx274_warm_continuous','neon_csi_configure','neon_csi_start','neon_csi_confirm_link','neon_phy_configure','imx274_prepare','imx274_stream_on','imx274_stream_off'):
    assert re.search(r'\bT '+name+r'$',syms,re.M),name
for name in ('neon_csi_recover','sensor_start_stream','reset_sensor','sensor_read'):
    assert not re.search(r'\b'+name+r'$',syms,re.M),name
size=binary.stat().st_size
assert 0<size<=((size+127)//128*128)<=200*1024, '200 KiB image'
# Symbol bounds prove workspace / stack layout without interpreting decimal size.
addr={m[1]:int(m[0],16) for m in re.findall(r'^([0-9a-f]+)\s+\w\s+(\S+)$',syms,re.M)}
image=binary.read_bytes()
for label,filename in (('sensor','fpt.sensormodule.sony_imx274.bin'),('tuning','fpt.tuned.sony_imx274.bin')):
    start=addr['native_'+label]-0xC0000000
    end=addr['native_'+label+'_end']-0xC0000000
    assert image[start:end]==(packages/filename).read_bytes(), (label,'embedded package differs')
assert 'thumbnail_offset' not in syms
assert not re.search(r'i420|nv12_to|nv12.*planar',syms,re.I), 'native output converter linked'
assert addr['__bss_end']<=addr['__stack_top']-8192
assert 0xD1000000<=addr['__work_start']<=addr['__work_end']<=0xD1100000
report['binary']={'bytes':size,'sha256':hashlib.sha256(binary.read_bytes()).hexdigest(),'entry':'0xc0000000'}
report['memory']={n:hex(addr[n]) for n in ('__bss_end','__stack_top','__work_start','__work_end')}
report['memory']['workspace_bytes']=addr['__work_end']-addr['__work_start']
report['embedded_packages_match']=True
mode=int((b/'sensor_config').read_text().strip().split('=')[1])
assert mode in (0,1)
mipi_config=(b/'mipi_config').read_text().splitlines()
mipi_base=int(mipi_config[0].rstrip('uUlL'),0)
keep_resident=int(mipi_config[1]);assert keep_resident in (0,1)
assert 0<mipi_base<=0xfffff000 and mipi_base%4096==0, 'CSI base alignment/range'
# Verify the address loads emitted for application MMIO and the CSI driver.
def check_base(symbol,expected):
    dis=run('objdump','-d','--disassemble='+symbol,elf)
    bases={int(v,16)<<12 for v in re.findall(r'\blui\s+\w+,0x([0-9a-f]+)',dis)}
    assert expected in bases, (symbol,hex(expected),'MMIO base differs')

check_base('rd',0x08210000)
check_base('mipi_version',mipi_base)
check_base('neon_csi_init',mipi_base)
report['isp']={'base':'0x08210000'}
report['mipi']={'keep_resident':bool(keep_resident),'live_dphy_reset':False,'base':hex(mipi_base),'version':'0x00010200','output':'Stream','lanes':4,'rate_bps':1440000000,'raw_bits':10,'packing':'unpacked16'}
report['sensor_control']={'iic_base':'0x08101000','address_7bit':'0x1a','timing_mode':mode,
 'hmax':1080 if mode==0 else 260,'vmax':2220 if mode==0 else 9231,'svr':0,
 'timing_clock_hz':72000000,'delay_frames':2,'timeout_ms':5,'readback_confirmed':False}

(b/'audit.json').write_text(json.dumps(report,indent=2)+'\n')
print('PASS MIPI ISP/component archive ABI+ISA+instruction audit, source hashes, link symbols, 200 KiB image, workspace/stack')
print(json.dumps(report['binary']))
subprocess.run([prefix+'size',str(elf)],check=True)
