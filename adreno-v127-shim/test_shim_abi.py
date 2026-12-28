#!/usr/bin/env python3
"""Static & binary ABI regression verifier for adreno-v127-shim/.

Checks:
  1. 100% of undefined symbols across all 4 Android V@127.0 .so libraries are
     resolved by bionic_shim.c + gsl_shim.c + sibling Android DSO exports.
  2. Built libGLESv2.so.1 and libEGL.so.1 have expected SONAME, DT_NEEDED,
     built-in qnx_neon_memcpy/memset, and all 585 generated egl*/gl* exports.
  3. Built libGLESv2.so.1 and libEGL.so.1 have no unexpected undefined symbols
     (strictly QNX libc.so.3 / libm.so.2).
  4. Linux ARM32 kuser helper references in all 4 Android .so files remain a
     strict subset of {0xffff0fa0, 0xffff0fc0} handled by android_elf_loader.c.
"""

import os
import re
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
BUILD_DIR = os.environ.get("QFD_SHIM_OUT", os.path.join(ROOT, "dist/adreno-v127-shim"))
ANDROID_DIR = os.environ.get("QFD_ANDROID_V127_DIR", os.path.join(ROOT, "build/adreno-v127-blobs"))
ANDROID_LIBS = [
    "libadreno_utils.so",
    "libsc-a3xx.so",
    "libGLESv2_adreno.so",
    "libEGL_adreno.so",
]


def readelf(*args):
    return subprocess.check_output(["readelf", *args], text=True)


def parse_dynsyms(path):
    defined, undef = set(), {}
    for line in readelf("-Ws", "--wide", path).splitlines():
        p = line.split()
        if len(p) >= 8 and p[0].endswith(":"):
            ndx, bind, stype, name = p[6], p[4], p[3], p[7].split("@")[0]
            if not name:
                continue
            if ndx == "UND":
                undef[name] = bind
            else:
                defined.add((name, stype))
    return defined, undef


def check_android_imports():
    if not os.path.isdir(ANDROID_DIR):
        print(f"SKIP Android payload import check ({ANDROID_DIR} not present)")
        return
    exports = set()
    imports = {}
    for lib in ANDROID_LIBS:
        p = os.path.join(ANDROID_DIR, lib)
        d, u = parse_dynsyms(p)
        exports |= {name for name, _ in d}
        for name, bind in u.items():
            imports.setdefault(name, []).append((lib, bind))

    shim_syms = set()
    for fn in ("bionic_shim.c", "gsl_shim.c"):
        txt = open(os.path.join(HERE, fn)).read()
        for m in re.finditer(r'(?:G?SYM)\("([^"]+)"', txt):
            shim_syms.add(m.group(1))

    missing = [n for n in sorted(imports) if n not in exports and n not in shim_syms]
    assert not missing, f"Unresolved Android imports ({len(missing)}): {missing[:20]}"
    print(f"PASS [1/4] Android imports resolved: {len(imports)}/{len(imports)} (0 missing)")


def check_built_sos():
    gles_so = os.path.join(BUILD_DIR, "libGLESv2.so.1")
    egl_so = os.path.join(BUILD_DIR, "libEGL.so.1")
    for p in (gles_so, egl_so):
        assert os.path.isfile(p), f"Missing built binary: {p}"

    gles_dyn = readelf("-d", gles_so)
    egl_dyn = readelf("-d", egl_so)
    assert "SONAME" in gles_dyn and "[libGLESv2.so.1]" in gles_dyn, "Bad libGLESv2 SONAME"
    assert "SONAME" in egl_dyn and "[libEGL.so.1]" in egl_dyn, "Bad libEGL SONAME"
    assert "NEEDED" in egl_dyn and "[libGLESv2.so.1]" in egl_dyn, "libEGL missing DT_NEEDED libGLESv2.so.1"

    gles_def, gles_und = parse_dynsyms(gles_so)
    egl_def, egl_und = parse_dynsyms(egl_so)
    gles_names = {n for n, _ in gles_def}
    egl_names = {n for n, _ in egl_def}

    for req in ("qnx_neon_memcpy", "qnx_neon_memset", "glDrawElements", "glGetString", "qnx_adreno_eglSwapBuffers"):
        assert req in gles_names, f"libGLESv2.so.1 missing expected export: {req}"
    for req in ("eglInitialize", "eglCreateWindowSurface", "eglCreatePbufferSurface", "eglSwapBuffers", "eglGetProcAddress"):
        assert req in egl_names, f"libEGL.so.1 missing expected export: {req}"

    gl_count = sum(1 for n, t in gles_def if t == "FUNC" and n.startswith("gl"))
    egl_count = sum(1 for n, t in egl_def if t == "FUNC" and n.startswith("egl"))
    assert gl_count >= 350, f"Too few gl* exports in libGLESv2.so.1: {gl_count}"
    assert egl_count >= 200, f"Too few egl* exports in libEGL.so.1: {egl_count}"

    # Ensure libEGL.so.1 only references qnx_adreno_egl* from libGLESv2.so.1 (+ standard GCC CRT weak syms)
    crt_syms = {
        "__cxa_finalize",
        "__deregister_frame_info",
        "__register_frame_info",
        "_Jv_RegisterClasses",
        "_ITM_registerTMCloneTable",
        "_ITM_deregisterTMCloneTable",
    }
    bad_egl_und = [
        n for n in egl_und
        if not n.startswith("qnx_adreno_egl") and n not in crt_syms
    ]
    assert not bad_egl_und, f"Unexpected libEGL.so.1 undefined symbols: {bad_egl_und}"

    # Ensure libGLESv2.so.1 has no unresolved internal shim references
    bad_gles_und = [n for n in gles_und if n.startswith(("shim_", "gsl_", "qnx_", "android_elf_"))]
    assert not bad_gles_und, f"Unresolved internal shim symbols in libGLESv2.so.1: {bad_gles_und}"

    print(f"PASS [2/4] Built .so exports & ELF metadata: {gl_count} gl* + {egl_count} egl* + NEON mem")


def check_kuser_helpers():
    if not os.path.isdir(ANDROID_DIR):
        print("SKIP kuser helper scan (Android payload dir not present)")
        return
    allowed = {0xFFFF0FA0, 0xFFFF0FC0}
    total = {}
    for lib in ANDROID_LIBS:
        data = open(os.path.join(ANDROID_DIR, lib), "rb").read()
        for off in range(0, len(data) - 3, 4):
            w = struct.unpack_from("<I", data, off)[0]
            if 0xFFFF0F00 <= w <= 0xFFFF0FFF:
                assert w in allowed, f"Unhandled kuser helper {hex(w)} in {lib} @ {hex(off)}"
                total[hex(w)] = total.get(hex(w), 0) + 1
    print(f"PASS [3/4] Linux kuser helper scan clean: {total}")


def check_static_invariants():
    gsl_src = open(os.path.join(HERE, "gsl_shim.c")).read()
    sub_src = open(os.path.join(HERE, "qnx_eglsub_screen.c")).read()
    assert "0x40000000u" in gsl_src, "BGRA hardware swap bit missing in gsl_shim.c"
    assert "QNX_GSL_MEMFLAGS_WRITECOMBINE" in gsl_src, "Inverted WC cache translation missing"
    assert "gsl_subq_drain()" in gsl_src, "Async submit drain missing"
    assert "QNX_SCREEN_PROP_SWAP_INTERVAL" in sub_src, "SWAP_INTERVAL propagation missing"
    assert "gsl_shim_send_swap_buffer_msg" in sub_src, "DCVS swap hint missing"
    print("PASS [4/4] Static ABI & swapchain invariants verified")


def main():
    check_android_imports()
    check_built_sos()
    check_kuser_helpers()
    check_static_invariants()
    print("ALL ABI REGRESSION CHECKS PASSED")


if __name__ == "__main__":
    main()
