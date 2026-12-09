#!/usr/bin/env bash
# Package the optional CPU runtime next to the server. NumPy and Pillow are in
# the normal ARM64 release's vendor/ directory.
set -euo pipefail
cd "$(dirname "$0")/.."
wheelhouse=${1:?usage: package_qwen4_runtime.sh WHEELHOUSE OUT_DIR}
out=${2:?usage: package_qwen4_runtime.sh WHEELHOUSE OUT_DIR}
mkdir -p "$out"
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
python3 -m pip install --no-index --find-links "$wheelhouse" --no-compile \
  --target "$stage/qwen4-runtime" --platform manylinux_2_28_aarch64 \
  --platform manylinux2014_aarch64 --python-version 3.10 --implementation cp \
  --only-binary=:all: -r requirements-qwen4.txt
tar -C "$stage" -czf "$out/qwen4-runtime-cp310-aarch64.tar.gz" qwen4-runtime
