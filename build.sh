#!/usr/bin/env bash
# Unified build, test, and packaging entry point for qnx-adreno-gfx
# (QNX 6.5 ARMv7 / Adreno 320 userspace graphics drivers).
#
# Usage:
#   ./build.sh mesa         # Build Mesa Freedreno A3xx (libEGL.so.1 + libGLESv2.so.1 + probes)
#   ./build.sh fetch-blobs  # Download & SHA-256 verify Android V@127.0 blobs into build/adreno-v127-blobs/
#   ./build.sh adreno-shim  # Build Android V@127.0 shim (uses build/adreno-v127-blobs/ or QFD_ANDROID_V127_DIR)
#   ./build.sh neon-mem     # Build standalone libqnx_neon_mem.so + tests
#   ./build.sh probes       # Build GSL ABI probe + QFD winsys transport probes
#   ./build.sh fetch-deqp   # Fetch & verify VK-GL-CTS 3.2.14.0 source into build/deqp-qnx/cts
#   ./build.sh deqp         # Opt-in: fetch CTS & cross-build/package dEQP-GLES2 / dEQP-GLES3
#   ./build.sh swap-bench   # Cross-build qnx_swap_bench
#   ./build.sh test         # Run host regression suites (+ QEMU smoke if available)
#   ./build.sh package      # Create dist/qnx-adreno-gfx-mesa-<rev>.tar.gz consumer tarball
#   ./build.sh all [--with-deqp] # Build core stack (+ adreno-shim if blobs present; dEQP opt-in)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

usage() {
   sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'
   exit 2
}

cmd_mesa() {
   bash "$ROOT/mesa-freedreno/build-mesa-qnx.sh"
}

cmd_fetch_blobs() {
   bash "$ROOT/adreno-v127-shim/fetch-blobs.sh" "$@"
}

cmd_adreno_shim() {
   bash "$ROOT/adreno-v127-shim/build.sh" "$@"
}

cmd_neon_mem() {
   bash "$ROOT/neon-mem/build.sh"
}

cmd_probes() {
   bash "$ROOT/gsl-abi/build-probe.sh"
   bash "$ROOT/mesa-freedreno/build-qnx.sh"
}

cmd_fetch_deqp() {
   bash "$ROOT/deqp/fetch-cts.sh" "$@"
}

cmd_deqp() {
   bash "$ROOT/deqp/build-deqp-qnx.sh"
}

cmd_swap_bench() {
   make -C "$ROOT/benchmarks/swap-bench"
}

cmd_test() {
   echo "=== [1/3] Mesa QFD winsys host tests ==="
   bash "$ROOT/mesa-freedreno/test-host.sh"

   echo "=== [2/3] Android V@127.0 shim ABI & ASan+UBSan host tests ==="
   if [[ -f "$ROOT/dist/adreno-v127-shim/libGLESv2.so.1" ]]; then
      bash "$ROOT/adreno-v127-shim/run_tests.sh"
   else
      echo ">> dist/adreno-v127-shim/libGLESv2.so.1 not built; running ASan+UBSan C unit tests only"
      mkdir -p "$ROOT/build/adreno-v127-shim"
      gcc -O2 -g -Wall -Wextra -Wno-unused-function -Wno-int-to-pointer-cast -Wno-pointer-to-int-cast \
         -pthread -fsanitize=address,undefined -fno-sanitize-recover=all \
         -I"$ROOT/adreno-v127-shim" \
         -o "$ROOT/build/adreno-v127-shim/test_host_logic" \
         "$ROOT/adreno-v127-shim/test_host_logic.c" -ldl
      "$ROOT/build/adreno-v127-shim/test_host_logic"
   fi

   echo "=== [3/3] NEON memcpy/memset verification ==="
   if [[ -f "$ROOT/dist/neon-mem/libqnx_neon_mem.so" ]]; then
      if python3 -c "import unicorn" >/dev/null 2>&1; then
         python3 "$ROOT/neon-mem/verify_unicorn.py" "$ROOT/dist/neon-mem/libqnx_neon_mem.so"
      elif command -v uv >/dev/null 2>&1; then
         uv run --with unicorn python3 "$ROOT/neon-mem/verify_unicorn.py" "$ROOT/dist/neon-mem/libqnx_neon_mem.so"
      else
         echo ">> skipping Unicorn check (unicorn / uv unavailable)"
      fi
   else
      echo ">> dist/neon-mem/libqnx_neon_mem.so not built yet (run ./build.sh neon-mem)"
   fi
}

cmd_package() {
   local mesa_dist="${QFD_MESA_ARTIFACTS:-$ROOT/dist/mesa-freedreno}"
   local mesa_inc="${QFD_MESA_SRC:-$ROOT/build/mesa-freedreno-src}/include"
   [[ -f "$mesa_dist/libEGL.so.1" && -f "$mesa_dist/libGLESv2.so.1" ]] || {
      echo "error: missing Mesa artifacts in $mesa_dist (run ./build.sh mesa first)" >&2
      exit 1
   }
   local rev
   rev="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"
   local out_tar="$ROOT/dist/qnx-adreno-gfx-mesa-${rev}.tar.gz"
   local stage
   stage="$(mktemp -d)"
   trap 'rm -rf "'"$stage"'"' EXIT

   local pkg="$stage/qnx-adreno-gfx-mesa-${rev}"
   mkdir -p "$pkg/lib" "$pkg/symbols" "$pkg/bin"
   cp "$mesa_dist/libEGL.so.1" "$mesa_dist/libGLESv2.so.1" "$pkg/lib/"
   ln -sf libEGL.so.1 "$pkg/lib/libEGL.so"
   ln -sf libGLESv2.so.1 "$pkg/lib/libGLESv2.so"
   cp "$mesa_dist/libEGL.so.1.debug" "$mesa_dist/libGLESv2.so.1.debug" "$pkg/symbols/"
   if [[ -f "$mesa_dist/qnx-freedreno-gles2-bench" ]]; then
      cp "$mesa_dist/qnx-freedreno-gles2-bench" "$pkg/bin/"
   fi
   if [[ -d "$mesa_inc/EGL" ]]; then
      mkdir -p "$pkg/include"
      for d in EGL GLES2 GLES3 KHR; do
         [[ -d "$mesa_inc/$d" ]] && cp -R "$mesa_inc/$d" "$pkg/include/"
      done
   fi
   cp "$mesa_dist/MESA_COMMIT" "$mesa_dist/SHA256SUMS" "$pkg/"
   tar -C "$stage" -czf "$out_tar" "qnx-adreno-gfx-mesa-${rev}"
   echo ">> packaged $out_tar ($(du -h "$out_tar" | awk '{print $1}'))"
}

cmd_all() {
   local with_deqp="${QFD_BUILD_DEQP:-0}"
   while [[ $# -gt 0 ]]; do
      case "$1" in
         --with-deqp)
            with_deqp=1
            shift
            ;;
         *)
            echo "error: unknown option for 'all': '$1'" >&2
            usage
            ;;
      esac
   done
   cmd_mesa
   cmd_neon_mem
   cmd_probes
   cmd_swap_bench
   local blobs_dir="${QFD_ANDROID_V127_DIR:-$ROOT/build/adreno-v127-blobs}"
   if [[ -f "$blobs_dir/libGLESv2_adreno.so" ]]; then
      cmd_adreno_shim "$blobs_dir"
   else
      echo ">> skipping adreno-shim (run ./build.sh fetch-blobs or set QFD_ANDROID_V127_DIR)"
   fi
   if [[ "$with_deqp" == "1" ]]; then
      cmd_deqp
   else
      echo ">> skipping dEQP (opt-in: run ./build.sh deqp, ./build.sh all --with-deqp, or set QFD_BUILD_DEQP=1)"
   fi
}

cmd="${1:-all}"
shift || true
case "$cmd" in
   mesa)        cmd_mesa "$@" ;;
   fetch-blobs) cmd_fetch_blobs "$@" ;;
   adreno-shim) cmd_adreno_shim "$@" ;;
   neon-mem)    cmd_neon_mem "$@" ;;
   probes)      cmd_probes "$@" ;;
   fetch-deqp)  cmd_fetch_deqp "$@" ;;
   deqp)        cmd_deqp "$@" ;;
   swap-bench)  cmd_swap_bench "$@" ;;
   test)        cmd_test "$@" ;;
   package)     cmd_package "$@" ;;
   all)         cmd_all "$@" ;;
   -h|--help|help) usage ;;
   *)           echo "error: unknown command '$cmd'" >&2; usage ;;
esac
