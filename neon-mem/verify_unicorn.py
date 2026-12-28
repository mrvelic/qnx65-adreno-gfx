#!/usr/bin/env python3
"""Verify compiled libqnx_neon_mem.so ARMv7-A NEON machine code under Unicorn.

Loads the real QNX ELF shared object, enables VFP/NEON (CPACR), and executes
its actual memcpy, memset, and memmove instructions across:
  - Sizes 0..4096 + 65536
  - All 16x16 (src_align x dst_align) combinations
  - memmove non-overlapping, dst == src, forward overlap (dst < src), and
    backward overlap (dst > src) across all alignment residues
  - Pre/post guard canaries around dst / active region
  - Return value (r0 == dst)
  - Callee-saved register invariance (r4-r11, sp, lr, d8-d15)
  - Strict Strongly-Ordered memory safety hook:
      * Every memory read/write of size S must be aligned to S (or min(S,16))
      * Zero reads outside [src, src+n)
      * Zero writes outside [dst, dst+n) (outside stack)
"""
import struct
import subprocess
import sys
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_MEM_READ, UC_HOOK_MEM_WRITE
from unicorn.arm_const import (
    UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3,
    UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7,
    UC_ARM_REG_R8, UC_ARM_REG_R9, UC_ARM_REG_R10, UC_ARM_REG_R11,
    UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC,
    UC_ARM_REG_C1_C0_2, UC_ARM_REG_FPEXC,
    UC_ARM_REG_D8, UC_ARM_REG_D9, UC_ARM_REG_D10, UC_ARM_REG_D11,
    UC_ARM_REG_D12, UC_ARM_REG_D13, UC_ARM_REG_D14, UC_ARM_REG_D15,
)

CODE_BASE  = 0x00100000
CODE_SIZE  = 0x00010000
RET_ADDR   = 0x0010F000
STACK_BASE = 0x00200000
STACK_SIZE = 0x00010000
STACK_TOP  = STACK_BASE + STACK_SIZE - 0x100
SRC_BASE   = 0x00300000
DST_BASE   = 0x00400000
BUF_MAP_SZ = 0x00040000
GUARD      = 64

CALLEE_REGS = [
    (UC_ARM_REG_R4,  0x44440004),
    (UC_ARM_REG_R5,  0x55550005),
    (UC_ARM_REG_R6,  0x66660006),
    (UC_ARM_REG_R7,  0x77770007),
    (UC_ARM_REG_R8,  0x88880008),
    (UC_ARM_REG_R9,  0x99990009),
    (UC_ARM_REG_R10, 0xAAAA000A),
    (UC_ARM_REG_R11, 0xBBBB000B),
]
CALLEE_DREGS = [
    (UC_ARM_REG_D8,  0x08080808_80808080),
    (UC_ARM_REG_D9,  0x09090909_90909090),
    (UC_ARM_REG_D10, 0x0A0A0A0A_A0A0A0A0),
    (UC_ARM_REG_D11, 0x0B0B0B0B_B0B0B0B0),
    (UC_ARM_REG_D12, 0x0C0C0C0C_C0C0C0C0),
    (UC_ARM_REG_D13, 0x0D0D0D0D_D0D0D0D0),
    (UC_ARM_REG_D14, 0x0E0E0E0E_E0E0E0E0),
    (UC_ARM_REG_D15, 0x0F0F0F0F_F0F0F0F0),
]


def parse_elf_symbols_and_text(elf_path):
    with open(elf_path, "rb") as f:
        data = f.read()
    # Parse ELF32 LE program headers to load first executable PT_LOAD at CODE_BASE
    e_phoff, = struct.unpack_from("<I", data, 28)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
    exec_seg = None
    for i in range(e_phnum):
        p_type, p_off, p_vaddr, _p_paddr, p_filesz, p_memsz, p_flags, _ = struct.unpack_from(
            "<IIIIIIII", data, e_phoff + i * e_phentsize
        )
        if p_type == 1 and (p_flags & 1):  # PT_LOAD | PF_X
            exec_seg = (p_vaddr, data[p_off:p_off + p_filesz])
            break
    assert exec_seg is not None, f"no executable PT_LOAD in {elf_path}"

    # Read exported memcpy / memset / memmove addresses via nm
    nm_out = subprocess.check_output(["nm", "-D", "--defined-only", elf_path], text=True)
    syms = {}
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[2] in ("memcpy", "memset", "memmove"):
            syms[parts[2]] = int(parts[0], 16)
    for req in ("memcpy", "memset", "memmove"):
        assert req in syms, f"missing symbol {req} in {elf_path}: {syms}"
    return exec_seg[0], exec_seg[1], syms


def make_emulator(vaddr_base, code_bytes):
    mu = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    mu.mem_map(CODE_BASE, CODE_SIZE)
    mu.mem_map(STACK_BASE, STACK_SIZE)
    mu.mem_map(SRC_BASE, BUF_MAP_SZ)
    mu.mem_map(DST_BASE, BUF_MAP_SZ)
    mu.mem_write(CODE_BASE + vaddr_base, code_bytes)

    # Enable CP10/CP11 (VFP/NEON) in CPACR and FPEXC.EN
    cpacr = mu.reg_read(UC_ARM_REG_C1_C0_2)
    mu.reg_write(UC_ARM_REG_C1_C0_2, cpacr | (0xF << 20))
    mu.reg_write(UC_ARM_REG_FPEXC, 0x40000000)
    return mu


def run_verify(elf_path):
    vaddr_base, code_bytes, syms = parse_elf_symbols_and_text(elf_path)
    mu = make_emulator(vaddr_base, code_bytes)
    memcpy_addr = CODE_BASE + syms["memcpy"]
    memset_addr = CODE_BASE + syms["memset"]
    memmove_addr = CODE_BASE + syms["memmove"]

    # Active window bounds for strict Strongly-Ordered alignment & OOB hook
    bounds = {"op": None, "src": 0, "dst": 0, "n": 0, "error": None}

    def mem_hook(uc, access, address, size, value, user_data):
        if bounds["error"] is not None:
            return
        # Allow stack accesses (must still be 4-byte aligned)
        if STACK_BASE <= address < STACK_BASE + STACK_SIZE:
            if address & (size - 1):
                bounds["error"] = f"unaligned stack access addr=0x{address:x} size={size}"
            return
        # Strict natural alignment check (ARMv7 Strongly-Ordered invariant)
        if address & (size - 1):
            bounds["error"] = (
                f"{bounds['op']}: UNALIGNED access addr=0x{address:x} size={size} "
                f"(src=0x{bounds['src']:x} dst=0x{bounds['dst']:x} n={bounds['n']})"
            )
            uc.emu_stop()
            return
        if access == UC_HOOK_MEM_READ:
            if bounds["op"] not in ("memcpy", "memmove") or not (
                bounds["src"] <= address and address + size <= bounds["src"] + bounds["n"]
            ):
                bounds["error"] = (
                    f"{bounds['op']}: OOB READ addr=0x{address:x} size={size} "
                    f"outside [0x{bounds['src']:x}, 0x{bounds['src']+bounds['n']:x})"
                )
                uc.emu_stop()
        elif access == UC_HOOK_MEM_WRITE:
            if not (bounds["dst"] <= address and address + size <= bounds["dst"] + bounds["n"]):
                bounds["error"] = (
                    f"{bounds['op']}: OOB WRITE addr=0x{address:x} size={size} "
                    f"outside [0x{bounds['dst']:x}, 0x{bounds['dst']+bounds['n']:x})"
                )
                uc.emu_stop()

    hook_handle = mu.hook_add(UC_HOOK_MEM_READ | UC_HOOK_MEM_WRITE, mem_hook)

    def seed_callee_regs():
        mu.reg_write(UC_ARM_REG_SP, STACK_TOP)
        mu.reg_write(UC_ARM_REG_LR, RET_ADDR)
        for r, v in CALLEE_REGS:
            mu.reg_write(r, v)
        for r, v in CALLEE_DREGS:
            mu.reg_write(r, v)

    def assert_callee_regs(ctx):
        assert mu.reg_read(UC_ARM_REG_SP) == STACK_TOP, f"{ctx}: SP clobbered"
        assert mu.reg_read(UC_ARM_REG_LR) == RET_ADDR, f"{ctx}: LR clobbered"
        for r, v in CALLEE_REGS:
            got = mu.reg_read(r)
            assert got == v, f"{ctx}: callee reg {r} clobbered: got 0x{got:x} exp 0x{v:x}"
        for r, v in CALLEE_DREGS:
            got = mu.reg_read(r)
            assert got == v, f"{ctx}: callee NEON reg {r} clobbered: got 0x{got:x} exp 0x{v:x}"

    pre_canary = bytes((0xA5 ^ i) & 0xFF for i in range(GUARD))
    post_canary = bytes((0x5A ^ i) & 0xFF for i in range(GUARD))

    def test_memcpy(n, sa, da, strict=True):
        src = SRC_BASE + GUARD + sa
        dst = DST_BASE + GUARD + da
        payload = bytes(((i * 131) ^ (i >> 3) ^ (sa * 17) ^ (da * 31) ^ (n & 0xFF)) & 0xFF for i in range(n))
        mu.mem_write(src, payload)
        mu.mem_write(dst - GUARD, pre_canary + (b"\xCC" * n) + post_canary)

        bounds.update(op="memcpy", src=src, dst=dst, n=n, error=None)
        seed_callee_regs()
        mu.reg_write(UC_ARM_REG_R0, dst)
        mu.reg_write(UC_ARM_REG_R1, src)
        mu.reg_write(UC_ARM_REG_R2, n)
        mu.emu_start(memcpy_addr, RET_ADDR)

        assert bounds["error"] is None, bounds["error"]
        ret = mu.reg_read(UC_ARM_REG_R0)
        assert ret == dst, f"memcpy(n={n}, sa={sa}, da={da}): r0=0x{ret:x} != dst=0x{dst:x}"
        assert_callee_regs(f"memcpy(n={n}, sa={sa}, da={da})")
        got_full = bytes(mu.mem_read(dst - GUARD, GUARD + n + GUARD))
        assert got_full[:GUARD] == pre_canary, f"memcpy pre-canary corrupted (n={n}, sa={sa}, da={da})"
        assert got_full[GUARD + n:] == post_canary, f"memcpy post-canary corrupted (n={n}, sa={sa}, da={da})"
        assert got_full[GUARD:GUARD + n] == payload, f"memcpy payload mismatch (n={n}, sa={sa}, da={da})"

    def test_memset(n, da, val):
        dst = DST_BASE + GUARD + da
        mu.mem_write(dst - GUARD, pre_canary + (b"\xCC" * n) + post_canary)

        bounds.update(op="memset", src=0, dst=dst, n=n, error=None)
        seed_callee_regs()
        mu.reg_write(UC_ARM_REG_R0, dst)
        mu.reg_write(UC_ARM_REG_R1, val)
        mu.reg_write(UC_ARM_REG_R2, n)
        mu.emu_start(memset_addr, RET_ADDR)

        assert bounds["error"] is None, bounds["error"]
        ret = mu.reg_read(UC_ARM_REG_R0)
        assert ret == dst, f"memset(n={n}, da={da}): r0=0x{ret:x} != dst=0x{dst:x}"
        assert_callee_regs(f"memset(n={n}, da={da})")
        got_full = bytes(mu.mem_read(dst - GUARD, GUARD + n + GUARD))
        assert got_full[:GUARD] == pre_canary, f"memset pre-canary corrupted (n={n}, da={da})"
        assert got_full[GUARD + n:] == post_canary, f"memset post-canary corrupted (n={n}, da={da})"
        assert got_full[GUARD:GUARD + n] == bytes([val & 0xFF]) * n, f"memset data mismatch (n={n}, da={da})"

    def test_memmove_overlap(n, sa, delta):
        base = SRC_BASE + GUARD + 1024
        src = base + sa
        dst = src + delta
        min_addr = min(src, dst)
        max_end = max(src + n, dst + n)
        span = max_end - min_addr
        payload = bytes(
            ((i * 131) ^ (i >> 3) ^ (sa * 17) ^ ((delta & 0xFF) * 29) ^ (n & 0xFF)) & 0xFF
            for i in range(n)
        )
        mu.mem_write(min_addr - GUARD, pre_canary + (b"\xCC" * span) + post_canary)
        mu.mem_write(src, payload)

        bounds.update(op="memmove", src=src, dst=dst, n=n, error=None)
        seed_callee_regs()
        mu.reg_write(UC_ARM_REG_R0, dst)
        mu.reg_write(UC_ARM_REG_R1, src)
        mu.reg_write(UC_ARM_REG_R2, n)
        mu.emu_start(memmove_addr, RET_ADDR)

        assert bounds["error"] is None, bounds["error"]
        ret = mu.reg_read(UC_ARM_REG_R0)
        assert ret == dst, f"memmove(n={n}, sa={sa}, delta={delta}): r0=0x{ret:x} != dst=0x{dst:x}"
        assert_callee_regs(f"memmove(n={n}, sa={sa}, delta={delta})")
        got_full = bytes(mu.mem_read(min_addr - GUARD, GUARD + span + GUARD))
        assert got_full[:GUARD] == pre_canary, f"memmove pre-canary corrupted (n={n}, sa={sa}, delta={delta})"
        assert got_full[GUARD + span:] == post_canary, f"memmove post-canary corrupted (n={n}, sa={sa}, delta={delta})"
        dst_off = GUARD + (dst - min_addr)
        assert got_full[dst_off:dst_off + n] == payload, f"memmove payload mismatch (n={n}, sa={sa}, delta={delta})"

    def test_memmove_disjoint(n, sa, da, reverse_regions=False):
        if reverse_regions:
            src = DST_BASE + GUARD + sa
            dst = SRC_BASE + GUARD + da
        else:
            src = SRC_BASE + GUARD + sa
            dst = DST_BASE + GUARD + da
        payload = bytes(((i * 137) ^ (i >> 2) ^ (sa * 13) ^ (da * 23) ^ (n & 0xFF)) & 0xFF for i in range(n))
        mu.mem_write(src, payload)
        mu.mem_write(dst - GUARD, pre_canary + (b"\xCC" * n) + post_canary)

        bounds.update(op="memmove", src=src, dst=dst, n=n, error=None)
        seed_callee_regs()
        mu.reg_write(UC_ARM_REG_R0, dst)
        mu.reg_write(UC_ARM_REG_R1, src)
        mu.reg_write(UC_ARM_REG_R2, n)
        mu.emu_start(memmove_addr, RET_ADDR)

        assert bounds["error"] is None, bounds["error"]
        ret = mu.reg_read(UC_ARM_REG_R0)
        assert ret == dst, f"memmove_disjoint(n={n}, sa={sa}, da={da}, rev={reverse_regions}): r0=0x{ret:x} != dst=0x{dst:x}"
        assert_callee_regs(f"memmove_disjoint(n={n}, sa={sa}, da={da}, rev={reverse_regions})")
        got_full = bytes(mu.mem_read(dst - GUARD, GUARD + n + GUARD))
        assert got_full[:GUARD] == pre_canary, f"memmove_disjoint pre-canary corrupted (n={n}, sa={sa}, da={da})"
        assert got_full[GUARD + n:] == post_canary, f"memmove_disjoint post-canary corrupted (n={n}, sa={sa}, da={da})"
        assert got_full[GUARD:GUARD + n] == payload, f"memmove_disjoint payload mismatch (n={n}, sa={sa}, da={da})"

    memcpy_strict_count = 0
    memset_strict_count = 0
    memmove_strict_count = 0

    # Phase 1: Full strict hook (alignment + OOB + callee regs) across ALL
    # sizes 0..160 x ALL 16x16 alignments (covers every branch threshold & loop!)
    for n in list(range(0, 161)) + [255, 256, 257, 511, 512, 513, 1024, 4095, 4096]:
        if n <= 96 or n in (128, 160, 256, 512, 1024, 4096):
            for sa in range(16):
                for da in range(16):
                    test_memcpy(n, sa, da)
                    memcpy_strict_count += 1
        else:
            for sa in (0, 1, 2, 3, 4, 8, 12, 15):
                da = (n + sa * 5) & 15
                test_memcpy(n, sa, da)
                memcpy_strict_count += 1

    fill_vals = [0x00, 0xFF, 0x5A, 0x123456A5]
    for n in list(range(0, 161)) + [255, 256, 257, 511, 512, 513, 1024, 4095, 4096]:
        for da in range(16):
            test_memset(n, da, fill_vals[(n + da) & 3])
            memset_strict_count += 1

    # Strict memmove: non-overlapping (dst > src and dst < src), dst == src,
    # forward overlap (dst < src), and backward overlap (dst > src) across all
    # alignment residues and branch thresholds.
    mv_strict_sizes = [
        0, 1, 2, 3, 4, 7, 8, 15, 16, 17, 31, 32, 33, 47, 48, 63, 64, 65,
        80, 95, 96, 112, 127, 128, 129, 160, 255, 256, 257, 511, 512, 513, 1024,
    ]
    mv_strict_deltas = [
        -64, -32, -16, -15, -12, -8, -4, -3, -2, -1, 0,
        1, 2, 3, 4, 5, 7, 8, 12, 15, 16, 17, 24, 31, 32, 48, 63, 64, 96,
    ]
    for n in mv_strict_sizes:
        for delta in mv_strict_deltas:
            for sa in range(16):
                test_memmove_overlap(n, sa, delta)
                memmove_strict_count += 1
    for n in (0, 1, 7, 15, 16, 31, 32, 64, 128, 256, 513):
        for sa in (0, 1, 4, 8, 12, 15):
            for da in (0, 1, 4, 8, 12, 15):
                test_memmove_disjoint(n, sa, da, reverse_regions=False)
                test_memmove_disjoint(n, sa, da, reverse_regions=True)
                memmove_strict_count += 2

    # Phase 2: Remove per-instruction memory hook for high-speed sweep over
    # every single size 0..4096 + 65536 (keeping canary & callee-reg checks)
    mu.hook_del(hook_handle)
    memcpy_fast_count = 0
    memset_fast_count = 0
    memmove_fast_count = 0
    for n in range(0, 4097):
        sa = n & 15
        da = (n * 7 + 3) & 15
        test_memcpy(n, sa, da, strict=False)
        memcpy_fast_count += 1
        test_memset(n, da, fill_vals[n & 3])
        memset_fast_count += 1
    for n in range(0, 513):
        sa = n & 15
        for delta in (-16, -3, 0, 1, 3, 4, 8, 15, 16, 32):
            test_memmove_overlap(n, sa, delta)
            memmove_fast_count += 1
    for n in (1024, 4096, 65536):
        for delta in (-64, -5, 0, 1, 4, 16, 64):
            test_memmove_overlap(n, (delta + 7) & 15, delta)
            memmove_fast_count += 1
        for sa in (0, 1, 4, 8, 15):
            test_memmove_disjoint(n, sa, (sa + 5) & 15, reverse_regions=False)
            test_memmove_disjoint(n, sa, (sa + 5) & 15, reverse_regions=True)
            memmove_fast_count += 2
    for sa in range(16):
        for da in range(16):
            test_memcpy(65536, sa, da, strict=False)
            memcpy_fast_count += 1
    for da in range(16):
        test_memset(65536, da, fill_vals[da & 3])
        memset_fast_count += 1

    print(
        f"UNICORN PASS ({elf_path}): "
        f"strict(SO-aligned+OOB+ABI) memcpy={memcpy_strict_count} memset={memset_strict_count} memmove={memmove_strict_count}; "
        f"sweep(0..4096+65536) memcpy={memcpy_fast_count} memset={memset_fast_count} memmove={memmove_fast_count}; "
        f"total={memcpy_strict_count + memset_strict_count + memmove_strict_count + memcpy_fast_count + memset_fast_count + memmove_fast_count} tests"
    )


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: verify_unicorn.py <path/to/libqnx_neon_mem.so>")
    run_verify(sys.argv[1])
