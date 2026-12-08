#!/usr/bin/env python3
"""Run four-slot BGGR DDR replay and summarize the output frame cadence."""
import argparse
import array
import hashlib
import json
import shutil
from pathlib import Path
import re
import subprocess
import sys

def field(log, name):
    return [int(v, 16) for v in re.findall(r"\[h0\] " + name + r" (0x[0-9a-fA-F]+)", log)]

def write_png(y, uv, width, height, destination):
    from PIL import Image
    u = Image.frombytes("L", (width//2, height//2), uv[::2]).resize((width,height), Image.Resampling.NEAREST)
    v = Image.frombytes("L", (width//2, height//2), uv[1::2]).resize((width,height), Image.Resampling.NEAREST)
    rgb = bytearray(width*height*3)
    for i, (luma, cb, cr) in enumerate(zip(y, u.tobytes(), v.tobytes())):
        c, d, e = luma-16, cb-128, cr-128
        for channel, value in enumerate((298*c+409*e, 298*c-100*d-208*e, 298*c+516*d)):
            rgb[3*i+channel] = max(0,min(255,(value+128)>>8))
    Image.frombytes("RGB",(width,height),bytes(rgb)).save(destination)

def summarize(args):
    result = args.result
    log = (result / "vp.log").read_text(errors="replace")
    if "[fx1_soc] RESULT PASS" not in log:
        raise RuntimeError(f"VP failed, see {result / 'vp.log'}")
    statistics = None
    if field(log,"STATISTICS_CAPTURE_MASK") != [0]:
        from verify_statistics import verify
        statistics = verify(result,args.raw,args.width,args.height,args.input_format)
        if not statistics["passed"]:
            raise RuntimeError(f"Statistics verification failed; see {result / 'statistics.json'}")
    count = field(log, "FRAME_COUNT")[-1]
    width, height = field(log, "OUTPUT_WIDTH")[-1], field(log, "OUTPUT_HEIGHT")[-1]
    frames, slots = field(log, "RETIRED_FRAME"), field(log, "OUTPUT_SLOT")
    sof, eof = field(log, "OUTPUT_SOF"), field(log, "OUTPUT_EOF")
    if any(len(values) != count for values in (frames, slots, sof, eof)):
        raise RuntimeError("Incomplete frame trace")
    if any(((frames[i]-frames[i-1]) & 0xffffffff) != 1 for i in range(1, count)):
        raise RuntimeError("Missing ingress frames")
    if slots != [i % 4 for i in range(count)]:
        raise RuntimeError("Unexpected output rotation")
    records=[]
    if args.archive_first_frame:
        if count!=5 or field(log,"ARCHIVED_FIRST_FRAME")!=[frames[0]]:
            raise RuntimeError("Five-frame export requires frame-1 archival firmware and exactly five retired frames")
        if field(log,"ARCHIVE_Y_ADDRESS")!=[0x90000000] or field(log,"ARCHIVE_UV_ADDRESS")!=[0x90400000]:
            raise RuntimeError("Unexpected archive layout")
        sources=[("first_y.bin","first_uv.bin")]+[(f"{i%4}_y.bin",f"{i%4}_uv.bin") for i in range(1,count)]
    else:
        slot=(count-1)%4
        sources=[(f"{slot}_y.bin",f"{slot}_uv.bin")]
    for index,(yp,uvp) in enumerate(sources):
        y_span,uv_span=(result/yp).read_bytes(),(result/uvp).read_bytes()
        if len(y_span)!=args.width*args.height or len(uv_span)!=args.width*args.height//2:
            raise RuntimeError("Incomplete DDR plane dump")
        y=b"".join(y_span[r*args.width:r*args.width+width] for r in range(height))
        uv=b"".join(uv_span[r*args.width:r*args.width+width] for r in range(height//2))
        stem=f"frame_{index+1:02d}" if args.archive_first_frame else "output"
        (result/f"{stem}.nv12").write_bytes(y+uv)
        write_png(y,uv,width,height,result/f"{stem}.png")
        records.append({"frame":frames[index] if args.archive_first_frame else frames[-1],
            "slot":slots[index] if args.archive_first_frame else slots[-1],"source_y":yp,"source_uv":uvp,
            "nv12_sha256":hashlib.sha256(y+uv).hexdigest(),
            "png_sha256":hashlib.sha256((result/f"{stem}.png").read_bytes()).hexdigest(),"png":f"{stem}.png"})
    if args.archive_first_frame:
        shutil.copyfile(result/"frame_05.png",result/"output.png")
        shutil.copyfile(result/"frame_05.nv12",result/"output.nv12")
    (result/"frames.json").write_text(json.dumps(records,indent=2)+"\n")
    lines = ["# DDR replay result", "", f"Completed {count} frames, active {width}x{height}, stride {args.width}.",
             f"Polled peak unretired contexts = {field(log,'PIPELINE_PEAK_UNRETIRED')[-1]}.",
             "Timestamp values are VP ISP counter ticks.",
             "Profile enables WB/DG, demosaic, CSC and NV12 output. IQ table consumers and 3A dispatch are disabled.",
             "AEC/AWB statistics: " + ("enabled; RAW oracle verification PASS" if statistics else "disabled"),
             "Per-block pixel handshake and FPGA timing remain unmeasured.", "",
             "|Frame|Slot|SOF|EOF|Duration|Gap from previous EOF|", "|---|---|---|---|---|---|"]
    for i in range(count):
        gap = str((sof[i]-eof[i-1])&0xffffffff) if i else "-"
        lines.append(f"|{frames[i]}|{slots[i]}|{sof[i]}|{eof[i]}|{(eof[i]-sof[i])&0xffffffff}|{gap}|")
    lines += ["", (result/"traffic.txt").read_text(),
              "ELF SHA256 " + hashlib.sha256(args.elf.read_bytes()).hexdigest(),
              "RAW SHA256 " + hashlib.sha256(args.raw.read_bytes()).hexdigest()]
    (result/"report.md").write_text("\n".join(lines)+"\n")
    print(f"PASS {count} frames, {width}x{height}, {result}")

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("elf",type=Path)
    parser.add_argument("raw",type=Path)
    parser.add_argument("--width",type=int,default=2688)
    parser.add_argument("--height",type=int,default=1520)
    parser.add_argument("--input-format",choices=["raw12","raw10","raw10-left"],default="raw10-left")
    parser.add_argument("--result",type=Path,required=True)
    parser.add_argument("--archive-first-frame",action="store_true",help="Export all five retired frames; requires archival firmware")
    parser.add_argument("--summarize-only",action="store_true")
    parser.add_argument("--vp",type=Path,default=Path(__file__).resolve().parents[4]/"fx1/vp/bin/VP_FX1_V3.0/fx1_soc")
    args = parser.parse_args()
    if not args.summarize_only:
        if args.width<=0 or args.height<=0 or (args.width|args.height)&1:
            parser.error("External geometry must be positive and even")
        if args.width*args.height*2 > 0x800000 or args.width*args.height > 0x400000:
            parser.error("Frame exceeds the example RAW slot or Y/UV layout")
        samples = array.array("H")
        samples.frombytes(args.raw.read_bytes())
        if len(samples)!=args.width*args.height:
            parser.error("RAW byte count differs from external geometry")
        if sys.byteorder!="little":
            samples.byteswap()
        if args.input_format=="raw10-left":
            if any(v&63 for v in samples):
                parser.error("RAW10-left low bits must be zero")
            samples=array.array("H",(v>>4 for v in samples))
        elif args.input_format=="raw10":
            if any(v>1023 for v in samples):
                parser.error("RAW10 exceeds 1023")
            samples=array.array("H",(v<<2 for v in samples))
        elif any(v>4095 for v in samples):
            parser.error("RAW12 exceeds 4095")
        if sys.byteorder!="little":
            samples.byteswap()
        args.result.mkdir(parents=True,exist_ok=False)
        source=args.result/"input.isp16"
        source.write_bytes(samples.tobytes())
        command=[str(args.vp),"--fw",str(args.elf),"--timeout-ms","6000","--traffic-report",str(args.result/"traffic.txt")]
        for slot in range(4):
            output=0x88000000+slot*0x800000
            command+=["--load",f"0x{0x81000000+slot*0x800000:x}:{source}",
                      "--dump",f"0x{output:x}:{args.width*args.height}:{args.result/f'{slot}_y.bin'}",
                      "--dump",f"0x{output+0x400000:x}:{args.width*args.height//2}:{args.result/f'{slot}_uv.bin'}"]
        if args.archive_first_frame:
            command += ["--dump",f"0x90000000:{args.width*args.height}:{args.result/'first_y.bin'}",
                        "--dump",f"0x90400000:{args.width*args.height//2}:{args.result/'first_uv.bin'}"]
        with (args.result/"vp.log").open("w") as log:
            subprocess.run(command,stdout=log,stderr=subprocess.STDOUT,check=True)
    summarize(args)

if __name__=="__main__":
    main()
