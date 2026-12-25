#!/usr/bin/env python3
"""Audit the non-FPU, non-atomic ABI and executable/data placement for a VP1902 ELF."""
import argparse
from pathlib import Path
import re
import subprocess
import sys


def run(tool, *args):
    return subprocess.run([tool, *map(str, args)], check=True, capture_output=True, text=True).stdout


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--bin", required=True, type=Path)
    parser.add_argument("--profile", required=True, choices=("BRAM_200K", "ISRAM_48K"))
    parser.add_argument("--work-base", default="0xD1500000")
    parser.add_argument("--readelf", required=True)
    parser.add_argument("--objdump", required=True)
    args = parser.parse_args()
    work_base = int(args.work_base, 0)

    exec_base, exec_size = ((0xC0000000, 200 * 1024) if args.profile == "BRAM_200K"
                            else (0x00014000, 48 * 1024))
    data_base, data_size = ((0xC0040000, 256 * 1024) if args.profile == "BRAM_200K"
                            else (0x01004000, 32 * 1024))
    header = run(args.readelf, "-h", "-A", args.elf)
    if "ELF32" not in header or "RISC-V" not in header:
        raise SystemExit("ELF machine is not RISC-V")
    entry = re.search(r"Entry point address:\s*(0x[0-9a-fA-F]+)", header)
    if not entry or int(entry.group(1), 16) != exec_base:
        raise SystemExit(f"entry point must be 0x{exec_base:08x}")
    flags = next((line for line in header.splitlines() if "Flags:" in line), "")
    if "soft-float ABI" not in flags or "single-float ABI" in flags or "double-float ABI" in flags:
        raise SystemExit(f"ELF ABI flags are not RV32 soft-float: {flags}")

    disassembly = run(args.objdump, "-d", args.elf)
    forbidden = re.compile(
        r"^(?:c\.(?:flw|fsw|fld|fsd)|"
        r"f(?:lw|sw|ld|sd|add|sub|mul|div|sqrt|madd|msub|nmadd|nmsub|class|compare|cvt|mv|sgnj|min|max|le|lt|eq)(?:\.[a-z0-9]+)+|"
        r"lr\.[wd]|sc\.[wd]|amo[a-z0-9_]*\.[wd])$"
    )
    bad = []
    for line in disassembly.splitlines():
        parts = line.strip().split()
        if len(parts) < 3 or not re.match(r"^[0-9a-fA-F]+:$", parts[0]):
            continue
        mnemonic = parts[2].lower()
        if forbidden.match(mnemonic):
            bad.append(line.strip())
        if mnemonic in {"csrr", "csrw", "csrs", "csrc", "csrrw", "csrrs", "csrrc",
                        "csrrwi", "csrrsi", "csrrci"} and len(parts) > 3 and parts[3].lower().rstrip(",") == "fcsr":
            bad.append(line.strip())
    if bad:
        raise SystemExit("forbidden FPU/RVA instructions found:\n" + "\n".join(bad[:12]))

    # Reject VP-only peripheral/DDR bases and the removed TDMA_ID register.
    # Resolve the LUI/ADDI sequences emitted for constant MMIO addresses.
    forbidden_addresses = {0x80000000, 0x10000000, 0x11000000,
                           0x13000000, 0x085300C4}
    registers = {}
    address_bad = []
    lines = disassembly.splitlines()
    for idx, line in enumerate(lines):
        stripped = line.strip()
        if stripped.endswith(">:"):
            registers.clear()
            continue
        parts = stripped.split()
        if len(parts) < 3 or not re.match(r"^[0-9a-fA-F]+:$", parts[0]):
            continue
        mnemonic = parts[2].lower()
        operands = " ".join(parts[3:]).split("#", 1)[0].strip() if len(parts) >= 4 else ""
        if mnemonic == "lui":
            m = re.match(r"([^,]+),\s*(-?(?:0x[0-9a-fA-F]+|[0-9]+))", operands)
            if m:
                reg = m.group(1)
                value = (int(m.group(2), 0) << 12) & 0xFFFFFFFF
                registers[reg] = value
                if value in forbidden_addresses:
                    # In RISC-V, positive constants in [0x7FFFF800..0x7FFFFFFF] (e.g. INT32_MAX)
                    # are materialized as `lui r, 0x80000` + `addi r, r, neg_imm`. Check next insn.
                    folded_safe = False
                    if value == 0x80000000 and idx + 1 < len(lines):
                        np = lines[idx + 1].strip().split()
                        if len(np) >= 4 and np[2].lower() == "addi":
                            nop = " ".join(np[3:]).split("#", 1)[0].strip()
                            nm = re.match(r"([^,]+),\s*([^,]+),\s*(-?(?:0x[0-9a-fA-F]+|[0-9]+))", nop)
                            if nm and nm.group(1) == reg and nm.group(2) == reg and int(nm.group(3), 0) < 0:
                                folded_safe = True
                    if not folded_safe:
                        address_bad.append(stripped)
        elif mnemonic == "addi":
            m = re.match(r"([^,]+),\s*([^,]+),\s*(-?(?:0x[0-9a-fA-F]+|[0-9]+))", operands)
            if m:
                rd, rs1 = m.group(1), m.group(2)
                if rs1 in registers:
                    value = (registers[rs1] + int(m.group(3), 0)) & 0xFFFFFFFF
                    registers[rd] = value
                    if value in forbidden_addresses:
                        address_bad.append(stripped)
                else:
                    registers.pop(rd, None)
        elif mnemonic in {"lw", "sw", "lb", "lbu", "lh", "lhu", "sb", "sh"}:
            m = re.search(r"(-?(?:0x[0-9a-fA-F]+|[0-9]+))\(([^)]+)\)", operands)
            if m and m.group(2) in registers:
                value = (registers[m.group(2)] + int(m.group(1), 0)) & 0xFFFFFFFF
                if value in forbidden_addresses:
                    address_bad.append(stripped)
            if mnemonic in {"lw", "lb", "lbu", "lh", "lhu"} and "," in operands:
                registers.pop(operands.split(",", 1)[0].strip(), None)
        elif mnemonic in {"jal", "jalr", "j", "jr", "ret", "call", "tail"}:
            registers.clear()
        elif "," in operands and not mnemonic.startswith(("b", "s")):
            registers.pop(operands.split(",", 1)[0].strip(), None)
        elif "," in operands and mnemonic in {"slli", "srli", "srai", "sll", "srl", "sra",
                                              "slti", "sltiu", "slt", "sltu", "sub", "seqz", "snez", "sltz", "sgtz"}:
            registers.pop(operands.split(",", 1)[0].strip(), None)
    if address_bad:
        raise SystemExit("forbidden VP/TDMA address references found:\n" +
                         "\n".join(address_bad[:12]))

    sections = run(args.objdump, "-h", args.elf)
    for line in sections.splitlines():
        match = re.match(r"\s*\d+\s+(\.\S+)\s+([0-9a-fA-F]+)\s+([0-9a-fA-F]+)\s+", line)
        if not match:
            continue
        name, size_hex, vma_hex = match.groups()
        size, vma = int(size_hex, 16), int(vma_hex, 16)
        if not size:
            continue
        if name in {".text", ".rodata", ".text.init"} and not (exec_base <= vma and vma + size <= exec_base + exec_size):
            raise SystemExit(f"{name} is outside executable profile region")
        if name in {".data", ".bss"} and not (data_base <= vma and vma + size <= data_base + data_size):
            raise SystemExit(f"{name} is outside data profile region")
        if name == ".workspace" and not (work_base <= vma and vma + size <= work_base + 0x100000):
            raise SystemExit(f".workspace [0x{vma:08x}..0x{vma+size:08x}) outside PL DDR4 WORK 0x{work_base:08x}..0x{work_base+0x100000:08x}")

    syms_out = run(args.readelf, "-s", "-W", args.elf)
    syms = {}
    for line in syms_out.splitlines():
        m = re.match(r"\s*\d+:\s+([0-9a-fA-F]+)\s+\d+\s+\S+\s+\S+\s+\S+\s+\S+\s+(\S+)", line)
        if m:
            syms[m.group(2)] = int(m.group(1), 16)
    if "__bss_end" in syms and "__stack_top" in syms:
        stack_headroom = syms["__stack_top"] - syms["__bss_end"]
        if stack_headroom < 8192:
            raise SystemExit(f"insufficient stack headroom: {stack_headroom} bytes (< 8192)")

    size = args.bin.stat().st_size
    xmodem_size = ((size + 127) // 128) * 128
    if size < 4 or xmodem_size > exec_size:
        raise SystemExit(f"binary size {size} (XMODEM padded {xmodem_size}) outside 4..{exec_size} bytes")
    print(f"PASS VP1902 audit: profile={args.profile} entry=0x{exec_base:08x} "
          f"bin={size} B (xmodem={xmodem_size} B / {exec_size} B); soft-float, no FPU/RVA")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except subprocess.CalledProcessError as exc:
        print(exc.stderr or exc, file=sys.stderr)
        sys.exit(1)
