#!/usr/bin/env bash
# Fetch the 4 unmodified Android ARMv7 Adreno 320 V@127.0 userspace blobs
# required by adreno-v127-shim/ from Google's official AOSP driver archive
# for Nexus 7 2013 (flo, Android 6.0.1 MOB30X) and verify all SHA-256 hashes.
#
# Official driver index:
#   https://developers.google.com/android/drivers#flomob30x
#
# Usage:
#   ./adreno-v127-shim/fetch-blobs.sh [--accept-license] [output_dir]
#
# Default output_dir: ${QFD_ANDROID_V127_DIR:-$ROOT/build/adreno-v127-blobs}
# (under gitignored build/; proprietary Qualcomm binaries are never committed).
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"

ACCEPT_LICENSE="${QFD_ACCEPT_QCOM_LICENSE:-0}"
OUT_DIR=""

while [[ $# -gt 0 ]]; do
   case "$1" in
      --accept-license)
         ACCEPT_LICENSE=1
         shift
         ;;
      -h|--help)
         sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'
         exit 0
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

OUT_DIR="${OUT_DIR:-${QFD_ANDROID_V127_DIR:-$ROOT/build/adreno-v127-blobs}}"

ARCHIVE_URL="https://dl.google.com/dl/android/aosp/qcom-flo-mob30x-43963492.tgz"
ARCHIVE_SHA256="1ccc740a461be8ea84369b1c13fc89cb3f26f8bc1400fedec8b3dd1f630a7994"

# name | path inside embedded tarball | expected_sha256
BLOBS=(
   "libadreno_utils.so|vendor/qcom/flo/proprietary/libadreno_utils.so|db589544be9252948644990ebe418b02859a116dfcd3458bde1f6bb831a3c450"
   "libsc-a3xx.so|vendor/qcom/flo/proprietary/libsc-a3xx.so|490b69fb4bc0518b5cf7a7908e54aee091b5bcf0f76da20999517ebb2c698695"
   "libGLESv2_adreno.so|vendor/qcom/flo/proprietary/libGLESv2_adreno.so|e5d612794559355fd6d85c11c4ba22e0d360b9b46d6e0bbed6ab18678bad20d6"
   "libEGL_adreno.so|vendor/qcom/flo/proprietary/libEGL_adreno.so|562d5a974c1049b67a261333ef5438f749948ee04dd2044b93912e1259742f41"
)

sha256_file() {
   if command -v sha256sum >/dev/null 2>&1; then
      sha256sum "$1" | awk '{print $1}'
   elif command -v shasum >/dev/null 2>&1; then
      shasum -a 256 "$1" | awk '{print $1}'
   else
      echo "ERROR: sha256sum or shasum is required" >&2
      exit 1
   fi
}

download_url() {
   local url="$1"
   local dst="$2"
   if command -v curl >/dev/null 2>&1; then
      curl -fsSL --retry 3 --retry-delay 2 "$url" -o "$dst"
   elif command -v wget >/dev/null 2>&1; then
      wget -q -O "$dst" "$url"
   else
      echo "ERROR: curl or wget is required" >&2
      exit 1
   fi
}

# Fast path: skip download if all 4 blobs + license already match expected SHA-256
all_cached=1
for entry in "${BLOBS[@]}"; do
   IFS='|' read -r name _ expected <<<"$entry"
   if [[ ! -f "$OUT_DIR/$name" ]] || [[ "$(sha256_file "$OUT_DIR/$name")" != "$expected" ]]; then
      all_cached=0
      break
   fi
done
if [[ "$all_cached" -eq 1 && -s "$OUT_DIR/LICENSE-QUALCOMM.txt" ]]; then
   echo ">> All 4 Android Adreno 320 V@127.0 blobs already verified in $OUT_DIR"
   exit 0
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo ">> downloading official Google AOSP Qualcomm driver package (flo MOB30X)..."
echo "   $ARCHIVE_URL"
download_url "$ARCHIVE_URL" "$WORK/qcom-flo-mob30x.tgz"

actual_archive_sha="$(sha256_file "$WORK/qcom-flo-mob30x.tgz")"
if [[ "$actual_archive_sha" != "$ARCHIVE_SHA256" ]]; then
   echo "ERROR: archive SHA-256 mismatch!" >&2
   echo "  expected: $ARCHIVE_SHA256" >&2
   echo "  actual:   $actual_archive_sha" >&2
   exit 1
fi
echo ">> archive SHA-256 verified ($ARCHIVE_SHA256)"

tar -xzf "$WORK/qcom-flo-mob30x.tgz" -C "$WORK"
SH_FILE="$(find "$WORK" -maxdepth 1 -name 'extract-qcom-flo*.sh' | head -n 1)"
[[ -f "$SH_FILE" ]] || { echo "ERROR: extract-qcom-flo.sh not found in archive" >&2; exit 1; }

# Extract the embedded Qualcomm Developer Software License Agreement
sed -n '/^more << __EOF__$/,/^__EOF__$/p' "$SH_FILE" | sed '1d;$d' > "$WORK/LICENSE-QUALCOMM.txt"
[[ -s "$WORK/LICENSE-QUALCOMM.txt" ]] || {
   echo "ERROR: failed to extract Qualcomm license text from $SH_FILE" >&2
   exit 1
}

if [[ "$ACCEPT_LICENSE" != "1" ]]; then
   if [[ ! -t 0 ]]; then
      echo "ERROR: Qualcomm Developer Software License Agreement acceptance is required." >&2
      echo "       Review https://developers.google.com/android/drivers#flomob30x and re-run with --accept-license" >&2
      echo "       (or run interactively in a terminal to view and accept the license)." >&2
      exit 1
   fi
   echo
   echo "========================================================================"
   echo "Qualcomm Developer Software License Agreement (Nexus 7 flo MOB30X)"
   echo "========================================================================"
   cat "$WORK/LICENSE-QUALCOMM.txt"
   echo "========================================================================"
   printf 'Type "I ACCEPT" to accept the Qualcomm license and extract the blobs: '
   IFS= read -r reply
   if [[ "$reply" != "I ACCEPT" ]]; then
      echo "License not accepted; aborting." >&2
      exit 1
   fi
fi

TAIL_LINE="$(grep -aoE 'tail -n \+[0-9]+' "$SH_FILE" | head -n 1 | grep -oE '[0-9]+')"
[[ -n "$TAIL_LINE" ]] || { echo "ERROR: could not locate embedded tarball offset in $SH_FILE" >&2; exit 1; }

mkdir -p "$WORK/unpacked" "$OUT_DIR"
extract_paths=()
for entry in "${BLOBS[@]}"; do
   IFS='|' read -r _ subpath _ <<<"$entry"
   extract_paths+=("$subpath")
done
tail -n +"$TAIL_LINE" "$SH_FILE" | tar -xzf - -C "$WORK/unpacked" "${extract_paths[@]}"

for entry in "${BLOBS[@]}"; do
   IFS='|' read -r name subpath expected <<<"$entry"
   src="$WORK/unpacked/$subpath"
   [[ -f "$src" ]] || { echo "ERROR: missing $subpath in unpacked archive" >&2; exit 1; }
   actual="$(sha256_file "$src")"
   if [[ "$actual" != "$expected" ]]; then
      echo "ERROR: SHA-256 mismatch for $name" >&2
      echo "  expected: $expected" >&2
      echo "  actual:   $actual" >&2
      exit 1
   fi
   mv "$src" "$OUT_DIR/$name"
   chmod 644 "$OUT_DIR/$name"
done

mv "$WORK/LICENSE-QUALCOMM.txt" "$OUT_DIR/LICENSE-QUALCOMM.txt"
chmod 644 "$OUT_DIR/LICENSE-QUALCOMM.txt"

echo ">> Verified & extracted 4 Android Adreno 320 V@127.0 blobs + LICENSE-QUALCOMM.txt into $OUT_DIR"
ls -lh "$OUT_DIR"/libadreno_utils.so "$OUT_DIR"/libsc-a3xx.so \
   "$OUT_DIR"/libGLESv2_adreno.so "$OUT_DIR"/libEGL_adreno.so \
   "$OUT_DIR"/LICENSE-QUALCOMM.txt
