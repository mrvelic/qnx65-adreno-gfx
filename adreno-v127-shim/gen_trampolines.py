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

def write_if_changed(path, content):
    if os.path.exists(path):
        with open(path, "r") as f:
            if f.read() == content:
                return
    with open(path, "w") as f:
        f.write(content)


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
    lines = [
        "/* Auto-generated PIC-safe ARM32 tail-call trampolines for Android V@127.0 */\n",
        "    .syntax unified\n",
        "    .arch armv7-a\n",
        "    .arm\n\n",
        "    .data\n",
        "    .align 2\n",
        "    .global g_adreno_tramp_ptrs\n",
        "g_adreno_tramp_ptrs:\n",
        f"    .space {len(all_syms) * 4}\n\n",
        "    .text\n",
    ]
    for idx, (sym, is_gles) in enumerate(all_syms):
        exp = sym if is_gles else f"qnx_adreno_{sym}"
        lines.append("    .align 2\n")
        lines.append(f"    .global {exp}\n")
        lines.append(f"    .type {exp}, %function\n")
        if not is_gles:
            lines.append(f"    .weak {sym}\n")
            lines.append(f"    .set {sym}, {exp}\n")
        lines.append(f"{exp}:\n")
        lines.append("    ldr     ip, 1f\n")
        lines.append("2:  add     ip, pc, ip\n")
        lines.append("    ldr     ip, [ip]\n")
        lines.append("    bx      ip\n")
        lines.append(f"1:  .word   (g_adreno_tramp_ptrs + {idx * 4}) - (2b + 8)\n")
        lines.append(f"    .size {exp}, .-{exp}\n")
    write_if_changed(os.path.join(out_dir, "adreno_trampolines.S"), "".join(lines))

    # 2. adreno_trampolines_table.h
    lines = [
        "/* Auto-generated symbol table for adreno_wrapper.c */\n",
        "typedef struct { const char *name; int is_gles; } adreno_tramp_desc_t;\n",
        f"#define ADRENO_TRAMP_COUNT {len(all_syms)}\n",
        "static const adreno_tramp_desc_t g_adreno_tramp_descs[ADRENO_TRAMP_COUNT] = {\n",
    ]
    for sym, is_gles in all_syms:
        lines.append(f'   {{ "{sym}", {is_gles} }},\n')
    lines.append("};\n")
    write_if_changed(os.path.join(out_dir, "adreno_trampolines_table.h"), "".join(lines))

    # 3. libegl_stub.S (linked into libEGL.so.1 -> forwards every egl* to libGLESv2.so.1)
    lines = [
        "/* Auto-generated thin libEGL.so.1 forwarding all egl* to libGLESv2.so.1 */\n",
        "    .syntax unified\n",
        "    .arch armv7-a\n",
        "    .arm\n",
        "    .text\n",
    ]
    for sym in egl_syms:
        lines.append("    .align 2\n")
        lines.append(f"    .global {sym}\n")
        lines.append(f"    .type {sym}, %function\n")
        lines.append(f"{sym}:\n")
        lines.append(f"    b       qnx_adreno_{sym}(PLT)\n")
        lines.append(f"    .size {sym}, .-{sym}\n")
    write_if_changed(os.path.join(out_dir, "libegl_stub.S"), "".join(lines))

    print(f"Generated {len(egl_syms)} egl* + {len(gl_syms)} gl* = {len(all_syms)} trampolines in {out_dir}")

if __name__ == "__main__":
    main()
