"""Audit every archive member and the linked output; no FPGA execution claim."""
import hashlib,json,pathlib,re,struct,subprocess,sys
b=pathlib.Path(sys.argv[1]);prefix=sys.argv[2]
app=pathlib.Path(__file__).resolve().parent

def run(tool,*args):
    return subprocess.check_output([prefix+tool,*map(str,args)],text=True)

def audit(path):
    headers=run('readelf','-h',path)
    flags=re.findall(r'Flags:\s+(0x[0-9a-f]+)',headers)
    assert flags and all((int(f,16)&6)==0 for f in flags), (path,'hard float ABI')
    arch=re.findall(r'Tag_RISCV_arch:\s*"([^"]+)"',run('readelf','-A',path))
    assert len(arch)==len(flags), (path,'missing member ISA attributes')
    for a in arch:
        assert a.startswith('rv32i') and not re.search(r'_(?:f|d|q|zfinx|zdinx)\d',a), (path,a)
    dis=run('objdump','-d','--no-show-raw-insn',path)
    ops=re.findall(r'^\s*[0-9a-f]+:\s+(\S+)',dis,re.M)
    assert ops and not any(re.match(r'(?:c\.)?(?:f(?:l[wdq]|s[wdq]|add|sub|mul|div|sqrt|sgnj|min|max|cvt|mv|eq|lt|le|class)|amo|lr\.|sc\.)',op) for op in ops), (path,'FPU/atomic instruction')
    return {'sha256':hashlib.sha256(path.read_bytes()).hexdigest(),'members':len(flags),'isa':sorted(set(arch)),'instructions':len(ops)}

manifest=json.loads((app/'native_sdk/SOURCES.json').read_text())
for r in manifest:
    assert hashlib.sha256((app/'native_sdk'/r['copy']).read_bytes()).hexdigest()==r['sha256'], r
for name in ('libisp_sdk.a','libisp_3a.a','libisp_iq.a'):
    receiver=app/'native_sdk/out/imx274-fx1-softfloat'/name
    assert not receiver.is_symlink() and not (b/name).is_symlink(), 'archive must be a physical copy'
    assert (b/name).read_bytes()==receiver.read_bytes(), (name,'linked archive differs from copied producer output')
elf=b/'fx1_isp_fpga_uart_native.elf';binary=b/'fx1_isp_fpga_uart_native.bin'
report={str(p.relative_to(app)):audit(p) for p in [*sorted(b.glob('libisp_*.a')),*sorted((app/'native_sdk/out/imx274-fx1-softfloat').glob('*.a')),elf]}
h=run('readelf','-h',elf)
assert re.search(r'Entry point address:\s+0xc0000000\b',h), 'entry'
assert not run('nm','-u',elf).strip(), 'undefined symbols'
syms=run('nm',elf)
for name in ('isp_ae_update_for_mode_stateful','isp_awb_update_for_lux_stateful_debug','isp_iq_frame_setting_with_triggers','isp_package_decode'):
    assert re.search(r'\bT '+name+r'$',syms,re.M),name
for name in ('neon_csi','neon_phy','sensor_start','i2c'):
    assert name not in syms,name
size=binary.stat().st_size
assert 0<size<=((size+127)//128*128)<=200*1024, '200 KiB image'
# Symbol bounds prove workspace / stack layout without interpreting decimal size.
addr={m[1]:int(m[0],16) for m in re.findall(r'^([0-9a-f]+)\s+\w\s+(\S+)$',syms,re.M)}
assert addr['__bss_end']<=addr['__stack_top']-8192
assert 0xD1000000<=addr['__work_start']<=addr['__work_end']<=0xD1100000
report['binary']={'bytes':size,'sha256':hashlib.sha256(binary.read_bytes()).hexdigest(),'entry':'0xc0000000'}
report['memory']={n:hex(addr[n]) for n in ('__bss_end','__stack_top','__work_start','__work_end')}
(b/'audit.json').write_text(json.dumps(report,indent=2)+'\n')
print('PASS native/copy archive ABI+ISA+instruction audit, source hashes, link symbols, 200 KiB image, workspace/stack')
print(json.dumps(report['binary']))
subprocess.run([prefix+'size',str(elf)],check=True)
