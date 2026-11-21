#!/usr/bin/env bash
set -euo pipefail

INPUT="disk.img"
OUTPUT=""
FORMAT=""

usage() {
  cat <<'EOF'
Usage:
  bash tools/package_disk_image.sh [--input <disk.img>] [--output <file>] [--format <gzip|xz|zstd>]

Packages a raw LampVM disk image without changing it. The output is a
compressed archive that must be decompressed back to disk.img before running
the VM.

Defaults:
  --input   disk.img
  --output  <input>.gz
  --format  inferred from the output suffix, otherwise gzip
EOF
}

file_size() {
  local path="$1"
  local size

  if size="$(stat -c '%s' "$path" 2>/dev/null)"; then
    printf '%s\n' "$size"
  else
    stat -f '%z' "$path"
  fi
}

while [[ $# -gt 0 ]]; do
  case "$1" in
    --input)
      INPUT="$2"
      shift 2
      ;;
    --output)
      OUTPUT="$2"
      shift 2
      ;;
    --format)
      FORMAT="$2"
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "error: unknown argument: $1" >&2
      usage >&2
      exit 1
      ;;
  esac
done

if [[ ! -f "$INPUT" ]]; then
  echo "error: input image not found: $INPUT" >&2
  exit 1
fi

if [[ -z "$OUTPUT" ]]; then
  OUTPUT="${INPUT}.gz"
fi

if [[ -z "$FORMAT" ]]; then
  case "$OUTPUT" in
    *.xz) FORMAT="xz" ;;
    *.zst|*.zstd) FORMAT="zstd" ;;
    *) FORMAT="gzip" ;;
  esac
fi

case "$FORMAT" in
  gzip)
    command -v gzip >/dev/null 2>&1 || {
      echo "error: gzip is required" >&2
      exit 1
    }
    ;;
  xz)
    command -v xz >/dev/null 2>&1 || {
      echo "error: xz is required for --format xz" >&2
      exit 1
    }
    ;;
  zstd)
    command -v zstd >/dev/null 2>&1 || {
      echo "error: zstd is required for --format zstd" >&2
      exit 1
    }
    ;;
  *)
    echo "error: unsupported format: $FORMAT" >&2
    exit 1
    ;;
esac

if [[ -e "$OUTPUT" && "$INPUT" -ef "$OUTPUT" ]]; then
  echo "error: output must be different from input" >&2
  exit 1
fi

OUTPUT_DIR="$(dirname "$OUTPUT")"
mkdir -p "$OUTPUT_DIR"
TEMP_OUTPUT="$(mktemp "$OUTPUT_DIR/.disk-image-package.XXXXXX")"
cleanup() {
  if [[ -n "$TEMP_OUTPUT" ]]; then
    rm -f "$TEMP_OUTPUT"
  fi
}
trap cleanup EXIT

case "$FORMAT" in
  gzip)
    gzip -9 -n -c "$INPUT" > "$TEMP_OUTPUT"
    ;;
  xz)
    xz -9 -c "$INPUT" > "$TEMP_OUTPUT"
    ;;
  zstd)
    zstd -19 -q -c "$INPUT" > "$TEMP_OUTPUT"
    ;;
esac

case "$FORMAT" in
  gzip)
    gzip -t "$TEMP_OUTPUT"
    gzip -cd "$TEMP_OUTPUT" | cmp -s - "$INPUT"
    ;;
  xz)
    xz -t "$TEMP_OUTPUT"
    xz -cd "$TEMP_OUTPUT" | cmp -s - "$INPUT"
    ;;
  zstd)
    zstd -q -t "$TEMP_OUTPUT"
    zstd -q -d -c "$TEMP_OUTPUT" | cmp -s - "$INPUT"
    ;;
esac

mv "$TEMP_OUTPUT" "$OUTPUT"
TEMP_OUTPUT=""
chmod 0644 "$OUTPUT"

INPUT_BYTES="$(file_size "$INPUT")"
OUTPUT_BYTES="$(file_size "$OUTPUT")"
if [[ "$INPUT_BYTES" -gt 0 ]]; then
  OUTPUT_PERCENT_HUNDREDTHS=$((OUTPUT_BYTES * 10000 / INPUT_BYTES))
else
  OUTPUT_PERCENT_HUNDREDTHS=0
fi

printf 'packaged %s -> %s (%s -> %s, %s.%02d%% of original)\n' \
  "$INPUT" "$OUTPUT" "$INPUT_BYTES bytes" "$OUTPUT_BYTES bytes" \
  "$((OUTPUT_PERCENT_HUNDREDTHS / 100))" "$((OUTPUT_PERCENT_HUNDREDTHS % 100))"
