#!/usr/bin/env bash
# Fetch and verify Khronos VK-GL-CTS (opengl-es-cts-3.2.14.0) source tree
# for opt-in QNX 6.5 dEQP-GLES2 / dEQP-GLES3 cross-builds.
#
# Usage:
#   ./deqp/fetch-cts.sh [output_dir]
#
# Default output_dir: ${DEQP_CTS_DIR:-${DEQP_WORK_DIR:-$ROOT/build/deqp-qnx}/cts}
# (under gitignored build/; never committed to git).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"

CTS_REPO="${DEQP_CTS_REPO:-https://github.com/KhronosGroup/VK-GL-CTS.git}"
CTS_TAG="opengl-es-cts-3.2.14.0"
CTS_COMMIT="ed5729a4e50de78f577cc043627aef93af8f16f6"

usage() {
   sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
   exit 0
}

OUT_DIR=""
while [[ $# -gt 0 ]]; do
   case "$1" in
      -h|--help)
         usage
         ;;
      -*)
         echo "ERROR: unknown option '$1'" >&2
         exit 2
         ;;
      *)
         [[ -z "$OUT_DIR" ]] || { echo "ERROR: unexpected argument '$1'" >&2; exit 2; }
         OUT_DIR="$1"
         shift
         ;;
   esac
done

WORK="${DEQP_WORK_DIR:-$ROOT/build/deqp-qnx}"
OUT_DIR="${OUT_DIR:-${DEQP_CTS_DIR:-$WORK/cts}}"

verify_commit() {
   local dir="$1"
   local actual
   actual="$(git -C "$dir" rev-parse HEAD 2>/dev/null || true)"
   if [[ "$actual" != "$CTS_COMMIT" ]]; then
      echo "ERROR: VK-GL-CTS commit mismatch in $dir" >&2
      echo "  expected: $CTS_COMMIT ($CTS_TAG)" >&2
      echo "  actual:   ${actual:-<not a git checkout>}" >&2
      exit 1
   fi
}

if [[ -e "$OUT_DIR/.git" ]]; then
   verify_commit "$OUT_DIR"
   echo ">> VK-GL-CTS $CTS_TAG already fetched & verified in $OUT_DIR ($CTS_COMMIT)"
   exit 0
fi

if [[ -e "$OUT_DIR" ]] && [[ -n "$(ls -A "$OUT_DIR" 2>/dev/null)" ]]; then
   echo "ERROR: $OUT_DIR exists and is not a VK-GL-CTS git checkout; remove it or pass another directory" >&2
   exit 1
fi

command -v git >/dev/null || { echo "ERROR: git is required" >&2; exit 1; }

mkdir -p "$(dirname "$OUT_DIR")"
TMP_DIR="${OUT_DIR}.tmp.$$"
trap 'rm -rf "$TMP_DIR"' EXIT

echo ">> fetching VK-GL-CTS $CTS_TAG (GLES-only shallow sparse clone) from $CTS_REPO..."
git clone --depth 1 --branch "$CTS_TAG" --single-branch --filter=blob:none --sparse "$CTS_REPO" "$TMP_DIR"
git -C "$TMP_DIR" sparse-checkout set \
   framework \
   modules \
   data \
   execserver \
   executor \
   targets \
   external/renderdoc
verify_commit "$TMP_DIR"

rm -rf "$OUT_DIR"
mv "$TMP_DIR" "$OUT_DIR"
trap - EXIT

echo ">> verified VK-GL-CTS $CTS_TAG ($CTS_COMMIT) in $OUT_DIR"
