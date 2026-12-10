#!/usr/bin/env python3
"""mmio.txt (W / P / K lines) -> prog.h (uint32 records {op, a, b, c}: 1 W addr value, 2 P addr mask value, 3 K offset bytes)."""
import sys
src, out = sys.argv[1], sys.argv[2]
recs = []
for line in open(src):
    t = line.split()
    if not t or t[0].startswith("#"): continue
    if t[0] == "W": recs.append((1, int(t[1], 16), int(t[2], 16), 0))
    elif t[0] == "P": recs.append((2, int(t[1], 16), int(t[2], 16), int(t[3], 16)))
    elif t[0] == "K": recs.append((3, int(t[1], 16), int(t[2]), 0))
    else: raise SystemExit("unsupported line: " + line)
with open(out, "w") as f:
    f.write("#define PROG_N %du\nstatic const uint32_t PROG[%d][4] = {\n" % (len(recs), len(recs)))
    f.write(",\n".join("{%d,0x%x,0x%x,0x%x}" % r for r in recs))
    f.write("\n};\n")
print("%d records" % len(recs))
