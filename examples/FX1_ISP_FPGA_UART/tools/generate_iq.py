"""Export explicit demonstration IQ tables; no sensor or native-package decoder."""
import argparse
from pathlib import Path
import hashlib
p=argparse.ArgumentParser()
p.add_argument("source",type=Path)
p.add_argument("output",type=Path)
a=p.parse_args()
v={}
for line in a.source.read_text().splitlines():
    f=line.split("#",1)[0].split()
    if f:
        if len(f)!=2: raise ValueError("Malformed IQ source")
        v.setdefault(f[0],[]).append(int(f[1],0))
def one(n): return v[n][-1]
def array(n,count):
    values=v[n]
    if len(values)!=count: raise ValueError(n+": unexpected table length")
    return ",".join(str(x)+"u" for x in values)
mesh=one("LSC_MESH_NODES");nx=mesh&255;ny=mesh>>8
allowed=set("COMMON_INPUT_FORMAT COMMON_BAYER BLC_CTRL BLC_GAIN_SEL BLC_OFS_G0_DFT BLC_SCALE_G0_R BLC_SCALE_G0_GR BLC_SCALE_G0_GB BLC_SCALE_G0_B WB_CTRL WB_GAIN_R WB_GAIN_G WB_GAIN_B LSC_MESH_NODES LSC_LOAD_CTRL LSC_PROFILE_SEL LSC_STRENGTH LSC_CTRL BPC_MODE BPC_THRESH BPC_CTRL DG_CTRL DG_GAIN CCM_CRR CCM_CRG CCM_CRB CCM_CGR CCM_CGG CCM_CGB CCM_CBR CCM_CBG CCM_CBB CCM_CTRL GAMMA_LUT_ADDR GAMMA_LUT_DATA GAMMA_CTRL CSC_CTRL GTM_KEY GTM_LWHITE GTM_ROI_LOG2 GTM_CTRL NR_2D_CTRL EE_LUT_CTRL EE_LUT_ADDR EE_LUT_WDATA EE_ALPHA EE_BETA EE_CLAMP EE_CTRL CNF_GF_EPS CNF_CTRL RESIZER_CTRL AEC_ZONE_CFG AEC_ZONE_SIZE AEC_SAMPLE_CLIP AEC_THRESH AEC_CTRL AWB_UNDEREXPOSED_LIMIT AWB_SATURATION_LIMIT AWB_CTRL AF_CTRL AEC_CONTEXT_ID AWB_CONTEXT_ID AF_CONTEXT_ID LSC_COEF_DATA".split())
if set(v)!=allowed: raise ValueError("Unknown/missing registers: "+str(set(v)^allowed))
for name,mask in {"CCM_CTRL":5,"CNF_CTRL":5,"EE_CTRL":1,"BPC_MODE":0,"LSC_CTRL":1,"NR_2D_CTRL":1,"WB_CTRL":1,"DG_CTRL":1}.items():
    if one(name)&~mask: raise ValueError("Unsupported bits: "+name)
if v["LSC_LOAD_CTRL"] != [0x100|one("LSC_PROFILE_SEL"),0x200|one("LSC_PROFILE_SEL")]: raise ValueError("LSC load sequence")
if v["GAMMA_CTRL"] != [0x100,one("GAMMA_CTRL")&1]: raise ValueError("Gamma confirm sequence")
if v["EE_LUT_CTRL"] != [0,2,4,6,0x100] or v["EE_LUT_ADDR"] != [0,0,0,0]: raise ValueError("EE bank sequence")
sha=hashlib.sha256(a.source.read_bytes()).hexdigest()
out='/* Source SHA256: '+sha+' */\n#define IQ_SOURCE_SHA "'+sha+'"\n'
for name,values in v.items():
    if name not in ("LSC_COEF_DATA","GAMMA_LUT_DATA","EE_LUT_WDATA"):
        out+=f"#define IQ_{name} {values[-1]}u\n"
for name,key,count,ctype in [("lsc_table","LSC_COEF_DATA",nx*ny*4,"uint32_t"),("gamma_table","GAMMA_LUT_DATA",256,"uint16_t"),("ee_table","EE_LUT_WDATA",192,"uint16_t")]:
    out+=f"static const {ctype} {name}[{count}]={{"+array(key,count)+"};\n"
ccm=[]
for n in ["CRR","CRG","CRB","CGR","CGG","CGB","CBR","CBG","CBB"]:
    x=one("CCM_"+n)&4095;ccm.append(str(x-4096 if x&2048 else x))
out+="static const int16_t ccm_table[9]={"+",".join(ccm)+"};\n"
out+=f"#define IQ_LSC_NX {nx}u\n#define IQ_LSC_NY {ny}u\n"
a.output.write_text(out)
