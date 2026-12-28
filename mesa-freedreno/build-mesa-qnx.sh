#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
MESA_COMMIT="479773c7e4264506f2d9ec4bf15c6bf677f0d67a"
BUILDER_IMAGE="${QFD_MESA_BUILDER_IMAGE:-qnx65-mesa-builder:gcc15}"
MESA_SRC="${QFD_MESA_SRC:-$ROOT/build/mesa-freedreno-src}"
MESA_BUILD="${QFD_MESA_BUILD:-$ROOT/build/mesa-qnx-a3xx}"
ARTIFACTS="${QFD_MESA_ARTIFACTS:-$ROOT/dist/mesa-freedreno}"
JOBS="${QFD_JOBS:-4}"

die() {
   echo "error: $*" >&2
   exit 1
}

container_path() {
   local path="$1"
   case "$path" in
      "$ROOT"/*) printf '/src/%s' "${path#"$ROOT"/}" ;;
      *) die "path must stay inside workspace: $path" ;;
   esac
}

install_overlay() {
   local source="$1"
   local target="$2"
   mkdir -p "$(dirname "$target")"
   if [[ -e "$target" ]] && cmp -s "$source" "$target"; then
      return
   fi
   cp "$source" "$target"
}

command -v docker >/dev/null || die "docker is required"
docker image inspect "$BUILDER_IMAGE" >/dev/null 2>&1 ||
   die "missing builder image $BUILDER_IMAGE (build it from mesa-builder.Dockerfile)"

if [[ ! -e "$MESA_SRC/.git" ]]; then
   mkdir -p "$(dirname "$MESA_SRC")"
   git clone --filter=blob:none https://gitlab.freedesktop.org/mesa/mesa.git "$MESA_SRC"
   git -C "$MESA_SRC" checkout --detach "$MESA_COMMIT"
fi

actual_commit="$(git -C "$MESA_SRC" rev-parse HEAD)"
[[ "$actual_commit" == "$MESA_COMMIT" ]] ||
   die "Mesa commit mismatch: expected $MESA_COMMIT, got $actual_commit"

# Numbered patch series under patches/, applied in sorted order.  Idempotent:
# simulate HEAD + full series in a temporary git index (supports stacked patches
# touching the same file), then compare against the working tree without
# disturbing mtimes.
mapfile -t qnx_patches < <(find "$HERE/patches" -maxdepth 1 -name '[0-9][0-9]-*.patch' | sort)
[[ ${#qnx_patches[@]} -gt 0 ]] || die "no numbered patches found in $HERE/patches"

tmp_idx="$(mktemp)"
rm -f "$tmp_idx"
trap 'rm -f "$tmp_idx"' EXIT
GIT_INDEX_FILE="$tmp_idx" git -C "$MESA_SRC" read-tree HEAD
for p in "${qnx_patches[@]}"; do
   GIT_INDEX_FILE="$tmp_idx" git -C "$MESA_SRC" apply --cached "$p" ||
      die "patch failed to apply cleanly in series: $p"
done

if GIT_INDEX_FILE="$tmp_idx" git -C "$MESA_SRC" diff --quiet; then
   echo ">> Mesa QNX patch series already applied (${#qnx_patches[@]} patches)"
elif git -C "$MESA_SRC" diff --quiet; then
   for p in "${qnx_patches[@]}"; do
      git -C "$MESA_SRC" apply "$p"
   done
   echo ">> applied Mesa QNX patch series (${#qnx_patches[@]} patches)"
else
   die "Mesa tree is neither pristine nor exactly patched; inspect $MESA_SRC"
fi
rm -f "$tmp_idx"
trap - EXIT

for file in qnx_bo.c qnx_device.c qnx_pipe.c qnx_priv.h qnx_ringbuffer_sp.c; do
   install_overlay "$HERE/mesa-overlay/qnx/$file" \
      "$MESA_SRC/src/freedreno/drm/qnx/$file"
done
install_overlay "$HERE/qfd_winsys.c" \
   "$MESA_SRC/src/freedreno/drm/qnx/qfd_winsys.c"
install_overlay "$HERE/qfd_winsys.h" \
   "$MESA_SRC/src/freedreno/drm/qnx/qfd_winsys.h"
install_overlay "$ROOT/gsl-abi/qnx_gsl_abi.h" \
   "$MESA_SRC/src/freedreno/drm/qnx/qnx_gsl_abi.h"
for file in qnx_compat.c qnx_compat.h; do
   install_overlay "$HERE/mesa-overlay/util/$file" "$MESA_SRC/src/util/$file"
done
install_overlay "$HERE/mesa-overlay/glapi/qnx_glapi.c" \
   "$MESA_SRC/src/mesa/glapi/shared-glapi/qnx_glapi.c"
for file in qnx_screen_probe.c qnx_gles2_bench.c qnx_egl.c qnx_egl_internal.h \
   qnx_egl_screen.c qnx_egl_surface.c qnx_egl_swap.c qnx_egl_context.c \
   qnx_egl_stub.c; do
   install_overlay "$HERE/mesa-overlay/gallium/$file" \
      "$MESA_SRC/src/gallium/drivers/freedreno/$file"
done
for file in fd3_fast_clear.c fd3_fast_clear.h fd3_tile_neon.c fd3_tile_neon.h; do
   install_overlay "$HERE/mesa-overlay/gallium/a3xx/$file" \
      "$MESA_SRC/src/gallium/drivers/freedreno/a3xx/$file"
done
install_overlay "$ROOT/neon-mem/qnx_neon_mem.S" \
   "$MESA_SRC/src/gallium/drivers/freedreno/qnx_neon_mem.S"
install_overlay "$HERE/mesa-overlay/gallium/qnx_mesa_mem.S" \
   "$MESA_SRC/src/gallium/drivers/freedreno/qnx_mesa_mem.S"
install_overlay "$HERE/mesa-overlay/gallium/qnx/meson.build" \
   "$MESA_SRC/src/gallium/drivers/freedreno/qnx/meson.build"
install_overlay "$HERE/mesa-overlay/gallium/qnx/qnx_glesv2.map" \
   "$MESA_SRC/src/gallium/drivers/freedreno/qnx/qnx_glesv2.map"

mesa_src_container="$(container_path "$MESA_SRC")"
mesa_build_container="$(container_path "$MESA_BUILD")"
cross_file_container="$(container_path "$HERE/mesa-qnx-armv7.ini")"

meson_options=(
   -Dbuildtype=release
   -Db_ndebug=true
   -Dgallium-drivers=freedreno
   -Dvulkan-drivers=[]
   -Dplatforms=[]
   -Degl=disabled
   -Dglx=disabled
   -Dgbm=disabled
   -Dgles1=disabled
   -Dgles2=enabled
   -Dopengl=true
   -Dllvm=disabled
   -Dshared-glapi=disabled
   -Dshader-cache=enabled
   -Dshader-cache-max-size=64M
   -Dbuild-tests=false
   -Dtools=[]
   -Dvideo-codecs=[]
   -Dlibunwind=disabled
   -Dvalgrind=disabled
   -Dzstd=disabled
)

DOCKER_USER_ARGS=(--user "$(id -u):$(id -g)" -e HOME=/tmp)

if [[ -f "$MESA_BUILD/build.ninja" ]]; then
   docker run --rm --platform=linux/amd64 "${DOCKER_USER_ARGS[@]}" \
      -v "$ROOT:/src" -w /src "$BUILDER_IMAGE" \
      meson configure "$mesa_build_container" "${meson_options[@]}"
else
   [[ ! -e "$MESA_BUILD" || -d "$MESA_BUILD" ]] ||
      die "build path exists and is not a directory: $MESA_BUILD"
   docker run --rm --platform=linux/amd64 "${DOCKER_USER_ARGS[@]}" \
      -v "$ROOT:/src" -w /src "$BUILDER_IMAGE" \
      meson setup "$mesa_build_container" "$mesa_src_container" \
      --cross-file="$cross_file_container" "${meson_options[@]}"
fi

targets=(
   src/freedreno/drm/libfreedreno_drm.a
   src/freedreno/ir3/libfreedreno_ir3.a
   src/gallium/winsys/freedreno/drm/libfreedrenowinsys.a
   src/gallium/drivers/freedreno/libfreedreno.a
   src/gallium/drivers/freedreno/qnx/qnx-freedreno-screen-probe
   src/gallium/drivers/freedreno/qnx/qnx-freedreno-gles2-bench
   src/gallium/drivers/freedreno/qnx/libGLESv2.so.1
   src/gallium/drivers/freedreno/qnx/libEGL.so.1
)

docker run --rm --platform=linux/amd64 "${DOCKER_USER_ARGS[@]}" \
   -v "$ROOT:/src" -w /src "$BUILDER_IMAGE" \
   ninja -C "$mesa_build_container" -j"$JOBS" "${targets[@]}"

mkdir -p "$ARTIFACTS"
# Meson >= 1.7 + GNU binutils 2.47 builds uninstalled static libraries as thin
# archives (`!<thin>`) with build-dir-relative paths. Materialize standalone
# archives in $ARTIFACTS so copied .a files are self-contained and `nm` works.
docker run --rm --platform=linux/amd64 "${DOCKER_USER_ARGS[@]}" \
   -v "$ROOT:/src" -w "$mesa_build_container" "$BUILDER_IMAGE" \
   bash -euo pipefail -c '
   AR=/opt/qnx650/host/linux/x86/usr/bin/arm-unknown-nto-qnx6.5.0eabi-ar
   copy_ar() {
      local src="$1" dst="$2"
      rm -f "$dst"
      if head -c 8 "$src" | grep -q "^!<thin>"; then
         printf "CREATE %s\nADDLIB %s\nSAVE\nEND\n" "$dst" "$src" | "$AR" -M
      else
         cp "$src" "$dst"
      fi
   }
   copy_ar src/freedreno/drm/libfreedreno_drm.a "'"$(container_path "$ARTIFACTS/libfreedreno_qnx_drm.a")"'"
   copy_ar src/freedreno/ir3/libfreedreno_ir3.a "'"$(container_path "$ARTIFACTS/libfreedreno_ir3.a")"'"
   copy_ar src/gallium/winsys/freedreno/drm/libfreedrenowinsys.a "'"$(container_path "$ARTIFACTS/libfreedreno_qnx_winsys.a")"'"
   copy_ar src/gallium/drivers/freedreno/libfreedreno.a "'"$(container_path "$ARTIFACTS/libfreedreno_a3xx_gallium.a")"'"
'
cp "$MESA_BUILD/src/gallium/drivers/freedreno/qnx/qnx-freedreno-screen-probe" \
   "$ARTIFACTS/qnx-freedreno-screen-probe.debug"
cp "$ARTIFACTS/qnx-freedreno-screen-probe.debug" \
   "$ARTIFACTS/qnx-freedreno-screen-probe"
cp "$MESA_BUILD/src/gallium/drivers/freedreno/qnx/qnx-freedreno-gles2-bench" \
   "$ARTIFACTS/qnx-freedreno-gles2-bench.debug"
cp "$ARTIFACTS/qnx-freedreno-gles2-bench.debug" \
   "$ARTIFACTS/qnx-freedreno-gles2-bench"
cp "$MESA_BUILD/src/gallium/drivers/freedreno/qnx/libGLESv2.so.1" \
   "$ARTIFACTS/libGLESv2.so.1.debug"
cp "$ARTIFACTS/libGLESv2.so.1.debug" \
   "$ARTIFACTS/libGLESv2.so.1"
cp "$MESA_BUILD/src/gallium/drivers/freedreno/qnx/libEGL.so.1" \
   "$ARTIFACTS/libEGL.so.1.debug"
cp "$ARTIFACTS/libEGL.so.1.debug" \
   "$ARTIFACTS/libEGL.so.1"
ln -sf libGLESv2.so.1 "$ARTIFACTS/libGLESv2.so"
ln -sf libEGL.so.1 "$ARTIFACTS/libEGL.so"

# Keep unstripped copies for off-target profiling: ra_prof_report.py keys
# symbols by the basename of the on-target path, so the symbols dir must hold
# the pre-strip ELFs under exactly those names (alongside the .debug copies
# in ARTIFACTS).  The strip step below only touches the deployable ARTIFACTS
# copies; the MESA_BUILD originals and .debug/symbols copies stay symbolised.
SYMBOLS="${QFD_MESA_SYMBOLS:-$ROOT/dist/symbols}"
mkdir -p "$SYMBOLS"
cp "$ARTIFACTS/libGLESv2.so.1.debug" "$SYMBOLS/libGLESv2.so.1"
cp "$ARTIFACTS/libEGL.so.1.debug" "$SYMBOLS/libEGL.so.1"

docker run --rm --platform=linux/amd64 "${DOCKER_USER_ARGS[@]}" \
   -v "$ROOT:/src" -w /src "$BUILDER_IMAGE" \
   /opt/qnx650/host/linux/x86/usr/bin/arm-unknown-nto-qnx6.5.0eabi-strip \
   "$(container_path "$ARTIFACTS/qnx-freedreno-screen-probe")" \
   "$(container_path "$ARTIFACTS/qnx-freedreno-gles2-bench")" \
   "$(container_path "$ARTIFACTS/libGLESv2.so.1")" \
   "$(container_path "$ARTIFACTS/libEGL.so.1")"

shasum -a 256 "$ARTIFACTS"/*.a \
   "$ARTIFACTS/qnx-freedreno-screen-probe" \
   "$ARTIFACTS/qnx-freedreno-screen-probe.debug" \
   "$ARTIFACTS/qnx-freedreno-gles2-bench" \
   "$ARTIFACTS/qnx-freedreno-gles2-bench.debug" \
   "$ARTIFACTS/libGLESv2.so.1" \
   "$ARTIFACTS/libGLESv2.so.1.debug" \
   "$ARTIFACTS/libEGL.so.1" \
   "$ARTIFACTS/libEGL.so.1.debug" \
   > "$ARTIFACTS/SHA256SUMS"
printf '%s\n' "$MESA_COMMIT" > "$ARTIFACTS/MESA_COMMIT"

nm_output="$(docker run --rm --platform=linux/amd64 "${DOCKER_USER_ARGS[@]}" \
   -v "$ROOT:/src" -w /src "$BUILDER_IMAGE" \
   /opt/qnx650/host/linux/x86/usr/bin/arm-unknown-nto-qnx6.5.0eabi-nm \
   "$(container_path "$ARTIFACTS/libfreedreno_qnx_drm.a")")"
grep -q ' T qnx_device_new$' <<<"$nm_output" || die "qnx_device_new missing"
grep -q ' T qnx_pipe_new$' <<<"$nm_output" || die "qnx_pipe_new missing"
grep -q ' T qfd_pipe_submit$' <<<"$nm_output" || die "qfd_pipe_submit missing"

echo ">> QNX/ARM A3xx static driver + screen probe build PASS"
file "$ARTIFACTS"/*.a "$ARTIFACTS"/qnx-freedreno-screen-probe
cat "$ARTIFACTS/SHA256SUMS"
