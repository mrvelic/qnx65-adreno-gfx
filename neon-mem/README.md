# `libqnx_neon_mem.so` — Opt-In ARMv7 NEON `memcpy`/`memset`/`memmove` for QNX 6.5

Standalone, self-contained `LD_PRELOAD` shared library providing ARMv7-A NEON `memcpy`, `memset`, and `memmove` for Qualcomm Krait (Audi MHI2Q / QNX 6.5 softfp EABI5), replacing the scalar `memcpy`/`memset`/`memmove` in shipped MHI2Q `libc.so.3` (`BuildID: cc5d5af494623f643f644fc10150bb9f`).

## Design & Safety Invariants

- **Zero runtime dependencies:** Linked with `-nostdlib -shared` (`SONAME=libqnx_neon_mem.so`), exporting only `memcpy`, `memset`, and `memmove` with no `.init`/`.fini` constructors or `DT_NEEDED` cycles.
- **AAPCS softfp ABI compliant:** Preserves `r0` (original `dst`), never touches callee-saved NEON registers `q4-q7` (`d8-d15`), and only pushes/pops `r4-r9` (8-byte stack aligned) on the byte-misaligned `memcpy` `src` path or `r4-r7` (8-byte stack aligned) on the 4B-aligned backward `memmove` path.
- **Strongly-Ordered / Device memory safe (`PROT_NOCACHE` GPU BOs):** Per ARMv7 Architecture Reference Manual A3.2.1, every `vld1.8`/`vst1.8` `{q...}` is strictly 16-byte aligned (`:128`), every `{d...}` is 8-byte aligned (`:64`), every `ldr`/`str`/`ldmia`/`stmia` is 4-byte aligned, and misaligned `src` paths use aligned `vld1.8`+`vext.8` (for 4/8/12-byte phases) or aligned `ldmia`+shift+`stmia` (for 1/2/3-byte phases). No bytes are read or written outside `[src, src+n)` / `[dst, dst+n)`.

## Build & Verify

```bash
./neon-mem/build.sh
```

Produces:
- `dist/neon-mem/libqnx_neon_mem.so`
- `dist/neon-mem/test_neon_mem` (QNX ARMv7 test binary; host build also runs exhaustive verification under `qemu-arm` or Unicorn ARMv7-A NEON).

## Opt-In Usage on Head Unit

```sh
LD_PRELOAD=/path/to/libqnx_neon_mem.so <program>
```
