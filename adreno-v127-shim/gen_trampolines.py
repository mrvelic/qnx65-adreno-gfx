#!/usr/bin/env python3
"""Generate PIC-safe ARM32 tail-call trampolines for every egl* and gl* function
exported by Android V@127.0 libEGL_adreno.so & libGLESv2_adreno.so."""

import os
import subprocess
import sys

def get_exports(so_path, prefix):
    out = subprocess.check_output(["readelf", "-W", "--dyn-syms", so_path], text=True)
    syms = set()
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 8 and parts[6] != "UND" and parts[3] == "FUNC":
            name = parts[7].split("@")[0]
            if name.startswith(prefix):
                syms.add(name)
    return sorted(syms)

def main():
    if len(sys.argv) != 3:
        print("usage: gen_trampolines.py <android_v127_dir> <out_dir>", file=sys.stderr)
        sys.exit(1)
    src_dir, out_dir = sys.argv[1], sys.argv[2]
    os.makedirs(out_dir, exist_ok=True)

    egl_syms = get_exports(os.path.join(src_dir, "libEGL_adreno.so"), "egl")
    gl_syms  = get_exports(os.path.join(src_dir, "libGLESv2_adreno.so"), "gl")

    egl_set = set(egl_syms)
    gl_syms = [s for s in gl_syms if s not in egl_set]
    all_syms = [(s, 0) for s in egl_syms] + [(s, 1) for s in gl_syms]

    # 1. adreno_trampolines.S (linked into libGLESv2.so.1)
    #    gl* exported directly; egl* exported as qnx_adreno_<sym> (and egl* weak alias)
    asm_path = os.path.join(out_dir, "adreno_trampolines.S")
    with open(asm_path, "w") as f:
        f.write("/* Auto-generated PIC-safe ARM32 tail-call trampolines for Android V@127.0 */\n")
        f.write("    .syntax unified\n")
        f.write("    .arch armv7-a\n")
        f.write("    .arm\n\n")
        f.write("    .data\n")
        f.write("    .align 2\n")
        f.write("    .global g_adreno_tramp_ptrs\n")
        f.write("g_adreno_tramp_ptrs:\n")
        f.write(f"    .space {len(all_syms) * 4}\n\n")
        f.write("    .text\n")
        for idx, (sym, is_gles) in enumerate(all_syms):
            exp = sym if is_gles else f"qnx_adreno_{sym}"
            f.write("    .align 2\n")
            f.write(f"    .global {exp}\n")
            f.write(f"    .type {exp}, %function\n")
            if not is_gles:
                f.write(f"    .weak {sym}\n")
                f.write(f"    .set {sym}, {exp}\n")
            f.write(f"{exp}:\n")
            f.write("    ldr     ip, 1f\n")
            f.write("2:  add     ip, pc, ip\n")
            f.write("    ldr     ip, [ip]\n")
            f.write("    bx      ip\n")
            f.write(f"1:  .word   (g_adreno_tramp_ptrs + {idx * 4}) - (2b + 8)\n")
            f.write(f"    .size {exp}, .-{exp}\n")

    # 2. adreno_trampolines_table.h
    hdr_path = os.path.join(out_dir, "adreno_trampolines_table.h")
    with open(hdr_path, "w") as f:
        f.write("/* Auto-generated symbol table for adreno_wrapper.c */\n")
        f.write("typedef struct { const char *name; int is_gles; } adreno_tramp_desc_t;\n")
        f.write(f"#define ADRENO_TRAMP_COUNT {len(all_syms)}\n")
        f.write("static const adreno_tramp_desc_t g_adreno_tramp_descs[ADRENO_TRAMP_COUNT] = {\n")
        for sym, is_gles in all_syms:
            f.write(f'   {{ "{sym}", {is_gles} }},\n')
        f.write("};\n")

    # 3. libegl_stub.S (linked into libEGL.so.1 -> forwards every egl* to libGLESv2.so.1)
    egl_asm = os.path.join(out_dir, "libegl_stub.S")
    with open(egl_asm, "w") as f:
        f.write("/* Auto-generated thin libEGL.so.1 forwarding all egl* to libGLESv2.so.1 */\n")
        f.write("    .syntax unified\n")
        f.write("    .arch armv7-a\n")
        f.write("    .arm\n")
        f.write("    .text\n")
        for sym in egl_syms:
            f.write("    .align 2\n")
            f.write(f"    .global {sym}\n")
            f.write(f"    .type {sym}, %function\n")
            f.write(f"{sym}:\n")
            f.write(f"    b       qnx_adreno_{sym}(PLT)\n")
            f.write(f"    .size {sym}, .-{sym}\n")

    print(f"Generated {len(egl_syms)} egl* + {len(gl_syms)} gl* = {len(all_syms)} trampolines in {out_dir}")

if __name__ == "__main__":
    main()
