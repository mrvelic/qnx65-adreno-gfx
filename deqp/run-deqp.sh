#!/bin/sh
# On-target QNX 6.5 (MIB2Q / Adreno 320) runner for dEQP-GLES2 / dEQP-GLES3.
# Runs one branch per process to stay within the HU's ~116 MB free RAM budget.
#
# Usage:
#   ./run-deqp.sh smoke                       # quick GLES2 info.* sanity check
#   ./run-deqp.sh gles2                       # recommended Adreno 320 GLES2 functional branches
#   ./run-deqp.sh gles3                       # recommended Adreno 320 GLES3 functional branches
#   ./run-deqp.sh gles2 'dEQP-GLES2.functional.fbo.*'
#   ./run-deqp.sh gles3 'dEQP-GLES3.functional.fbo.*'
set -eu

DEQP_DIR="$(cd "${0%/*}" && pwd)"
QFD_GL_LIB_DIR="${QFD_GL_LIB_DIR:-$DEQP_DIR/lib}"
LOG_DIR="${LOG_DIR:-/ramdisk/deqp-logs}"

export LD_LIBRARY_PATH="$QFD_GL_LIB_DIR:$DEQP_DIR/lib:/proc/boot:/lib:/usr/lib:/lib/dll:/mnt/app/armle/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

mkdir -p "$LOG_DIR"

run_branch() {
   mod="$1"
   name="$2"
   pattern="$3"
   bin="$DEQP_DIR/bin/deqp-$mod"
   log="$LOG_DIR/${mod}-${name}.qpa"

   if [ ! -x "$bin" ]; then
      echo "ERROR: missing binary $bin" >&2
      return 1
   fi

   echo "=== [$mod] $name ($pattern) ==="
   rc=0
   (
      cd "$DEQP_DIR/bin"
      "$bin" --deqp-surface-type=pbuffer --deqp-surface-width=256 --deqp-surface-height=256 --deqp-gl-config-name=rgba8888d24s8 --deqp-log-filename="$log" "--deqp-case=$pattern"
   ) || rc=$?
   echo "--- [$mod] $name rc=$rc log=$log ---"
   return "$rc"
}

mode="${1:-smoke}"
case "$mode" in
   smoke)
      run_branch gles2 info 'dEQP-GLES2.info.*'
      ;;
   gles2)
      if [ $# -ge 2 ]; then
         run_branch gles2 custom "$2"
      else
         # Excludes performance.* and texture.max_texture_size.* (4096^2 OOM risk)
         for branch in \
            info \
            functional.prerequisite \
            functional.implementation_limits \
            functional.state_query \
            functional.negative_api \
            functional.vertex_arrays \
            functional.rasterization \
            functional.fragment_ops \
            functional.shaders \
            functional.texture.format \
            functional.texture.size \
            functional.texture.wrap \
            functional.texture.filtering \
            functional.texture.mipmap \
            functional.texture.units \
            functional.fbo \
            functional.draw \
            functional.buffer \
            functional.clipping \
            functional.polygon_offset \
            functional.depth_stencil_clear \
            functional.flush_finish \
            functional.lifetime
         do
            tag="$(echo "$branch" | tr '.' '_')"
            run_branch gles2 "$tag" "dEQP-GLES2.${branch}.*" || true
         done
      fi
      ;;
   gles3)
      if [ $# -ge 2 ]; then
         run_branch gles3 custom "$2"
      else
         # Excludes performance.* and shaders.graphicsfuzz.* (data not shipped)
         for branch in \
            info \
            functional.prerequisite \
            functional.implementation_limits \
            functional.state_query \
            functional.negative_api \
            functional.vertex_arrays \
            functional.rasterization \
            functional.fragment_ops \
            functional.fbo \
            functional.draw \
            functional.buffer \
            functional.texture.format \
            functional.texture.wrap \
            functional.texture.filtering \
            functional.texture.mipmap \
            functional.texture.units \
            functional.uniform_api \
            functional.ubo \
            functional.lifetime
         do
            tag="$(echo "$branch" | tr '.' '_')"
            run_branch gles3 "$tag" "dEQP-GLES3.${branch}.*" || true
         done
      fi
      ;;
   *)
      echo "Usage: $0 {smoke|gles2 [pattern]|gles3 [pattern]}" >&2
      exit 2
      ;;
esac
