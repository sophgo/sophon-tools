#!/usr/bin/env bash
# Build the offline v1.0.0 release tree/tarball for CV84X6 (aarch64, Python 3.10).
#
#   scripts/package.sh --gguf-jit-deb <cv84x6-gguf-jit_<ver>_arm64.deb> [--out dist/]
#   scripts/package.sh --runtime-dir <extracted /opt/sophon/cv84x6-gguf-jit> [--stage <dir>]
#   CV84X6_GGUF_JIT_DEB=<path/to/cv84x6-gguf-jit_<ver>_arm64.deb> scripts/package.sh [--out dist/]
#
# Bundles zero-modification upstream llama-server, whisper-cli, whisper-server,
# and dual-ABI libggml-cv84x6.so from cv84x6-gguf-jit alongside the Python API,
# vendored aarch64/cp310 wheels, and built Web console (web/dist). Pure GGUF
# runtime with zero legacy static-engine residue.
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$(pwd)

GGUF_JIT_DEB="${CV84X6_GGUF_JIT_DEB:-}"
RUNTIME_DIR="${CV84X6_RUNTIME_DIR:-}"
OUT="$ROOT/dist"
STAGE_OUT=""
while [ $# -gt 0 ]; do
  case "$1" in
    --gguf-jit-deb) GGUF_JIT_DEB=$2; shift 2 ;;
    --runtime-dir) RUNTIME_DIR=$2; shift 2 ;;
    --out) OUT=$2; shift 2 ;;
    --stage) STAGE_OUT=$2; shift 2 ;;
    *) echo "unknown argument: $1" >&2; exit 2 ;;
  esac
done

if [ -z "$GGUF_JIT_DEB" ] && [ -z "$RUNTIME_DIR" ]; then
  if [ -d "$ROOT/build/inputs/cv84x6-gguf-jit" ]; then
    RUNTIME_DIR="$ROOT/build/inputs/cv84x6-gguf-jit"
  fi
fi

[ -n "$GGUF_JIT_DEB" ] || [ -n "$RUNTIME_DIR" ] || {
  echo "Usage: scripts/package.sh --gguf-jit-deb <cv84x6-gguf-jit_<ver>_arm64.deb> [--out <dir>]" >&2
  echo "   or: CV84X6_GGUF_JIT_DEB=<path> scripts/package.sh [--out <dir>]" >&2
  echo "   or: scripts/package.sh --runtime-dir <dir> [--stage <dir>]" >&2
  exit 2
}
[ -f web/dist/index.html ] || { echo "web/dist missing: run scripts/build_web.sh" >&2; exit 2; }

VERSION=$(python3 -c 'import re;print(re.search(r"__version__ = \"([^\"]+)\"", open("app/__init__.py").read()).group(1))')
NAME="cv84x6-llm-server-${VERSION}-aarch64"
STAGE=$(mktemp -d "${TMPDIR:-/tmp}/cv84x6-pkg.XXXXXX")
trap 'rm -rf "$STAGE"' EXIT
D="$STAGE/$NAME"
mkdir -p "$D"

# -- extract or reuse cv84x6-gguf-jit runtime ------------------------------
DOC_SRC=""
GGUF_JIT_VERSION=""
if [ -n "$GGUF_JIT_DEB" ]; then
  [ -f "$GGUF_JIT_DEB" ] || { echo "missing --gguf-jit-deb: $GGUF_JIT_DEB" >&2; exit 2; }
  GGUF_JIT_VERSION=$(dpkg-deb -f "$GGUF_JIT_DEB" Version 2>/dev/null | tr -d '[:space:]' || true)
  dpkg-deb -x "$GGUF_JIT_DEB" "$STAGE/gguf-jit"
  RUNTIME_DIR="$STAGE/gguf-jit/opt/sophon/cv84x6-gguf-jit"
  DOC_SRC="$STAGE/gguf-jit/usr/share/doc/cv84x6-gguf-jit"
elif [ -f "$RUNTIME_DIR/VERSION" ]; then
  GGUF_JIT_VERSION=$(tr -d '[:space:]' < "$RUNTIME_DIR/VERSION" || true)
fi
[ -x "$RUNTIME_DIR/libexec/llama/bin/llama-server" ] || {
  echo "llama-server missing under $RUNTIME_DIR/libexec/llama/bin/" >&2; exit 2;
}
[ -f "$RUNTIME_DIR/libexec/llama/lib/libggml-cv84x6.so" ] || {
  echo "libggml-cv84x6.so missing under $RUNTIME_DIR/libexec/llama/lib/" >&2; exit 2;
}
file "$RUNTIME_DIR/libexec/llama/bin/llama-server" | grep -q "aarch64" || {
  echo "llama-server is not an aarch64 binary" >&2; exit 2;
}

if command -v rsync >/dev/null 2>&1; then
  _tree_copy() { local ex=(); while [ "$1" = "--exclude" ]; do ex+=(--exclude "$2"); shift 2; done; rsync -a "${ex[@]}" "$@"; }
else
  _tree_copy() { while [ "$1" = "--exclude" ]; do shift 2; done; cp -a "$@"; }
fi

_tree_copy --exclude '__pycache__' --exclude '*.pyc' app "$D/"
find "$D/app" -name '__pycache__' -type d -exec rm -rf {} + 2>/dev/null || true
find "$D/app" -name '*.pyc' -delete 2>/dev/null || true

mkdir -p "$D/web"
_tree_copy web/dist "$D/web/"

# -- bundled GGUF runtime (llama-server + whisper-server + whisper-cli + dual-ABI libggml-cv84x6.so) --
mkdir -p "$D/runtime/bin" "$D/runtime/libexec/llama/bin" "$D/runtime/libexec/llama/lib" \
         "$D/runtime/libexec/whisper/bin" "$D/runtime/libexec/whisper/lib" \
         "$D/runtime/libexec/sd/lib"

cp -a "$RUNTIME_DIR/libexec/llama/bin/llama-server" "$D/runtime/libexec/llama/bin/"
for f in libggml*.so* libllama.so* libllama-common.so* libllama-server-impl.so* libmtmd.so*; do
  for m in "$RUNTIME_DIR/libexec/llama/lib/"$f; do
    [ -e "$m" ] || [ -L "$m" ] || continue
    cp -a "$m" "$D/runtime/libexec/llama/lib/"
  done
done

if [ -x "$RUNTIME_DIR/libexec/whisper/bin/whisper-server" ]; then
  cp -a "$RUNTIME_DIR/libexec/whisper/bin/whisper-server" "$D/runtime/libexec/whisper/bin/"
fi
if [ -x "$RUNTIME_DIR/libexec/whisper/bin/whisper-cli" ]; then
  cp -a "$RUNTIME_DIR/libexec/whisper/bin/whisper-cli" "$D/runtime/libexec/whisper/bin/"
fi
if [ -d "$RUNTIME_DIR/libexec/whisper/lib" ]; then
  cp -a "$RUNTIME_DIR/libexec/whisper/lib/." "$D/runtime/libexec/whisper/lib/"
fi
# Relocatable libggml-cpu.so symlinks beside binaries so ggml_backend_load_all()
# always finds the CPU backend even when installed under /opt/sophgo/... instead
# of the build-time GGML_BACKEND_DIR (/opt/sophon/cv84x6-gguf-jit/...).
if [ -f "$D/runtime/libexec/llama/lib/libggml-cpu.so" ]; then
  ln -sf ../lib/libggml-cpu.so "$D/runtime/libexec/llama/bin/libggml-cpu.so"
fi
if [ -f "$D/runtime/libexec/whisper/lib/libggml-cpu.so" ]; then
  ln -sf ../lib/libggml-cpu.so "$D/runtime/libexec/whisper/bin/libggml-cpu.so"
fi
# Dual-ABI libggml-cv84x6.so (ABI v4 for future stable-diffusion.cpp plugin slot)
if [ -f "$RUNTIME_DIR/libexec/sd/lib/libggml-cv84x6.so" ]; then
  cp -a "$RUNTIME_DIR/libexec/sd/lib/libggml-cv84x6.so" "$D/runtime/libexec/sd/lib/"
fi
if [ -n "$GGUF_JIT_VERSION" ]; then
  printf '%s\n' "$GGUF_JIT_VERSION" > "$D/runtime/VERSION"
fi

# Relocatable wrappers under runtime/bin/
write_wrapper() {
  local name=$1 sub=$2
  cat > "$D/runtime/bin/$name" <<EOF
#!/bin/sh
SELF_DIR=\$(CDPATH= cd -- "\$(dirname -- "\$0")/.." && pwd)
if [ -z "\${GGML_BACKEND_PATH:-}" ]; then
  export GGML_BACKEND_PATH="\$SELF_DIR/libexec/llama/lib/libggml-cv84x6.so"
fi
export LD_LIBRARY_PATH="/opt/sophon/libsophon-current/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
exec "\$SELF_DIR/libexec/$sub/bin/$name" "\$@"
EOF
  chmod 0755 "$D/runtime/bin/$name"
}
write_wrapper llama-server llama
[ -x "$D/runtime/libexec/whisper/bin/whisper-server" ] && write_wrapper whisper-server whisper
[ -x "$D/runtime/libexec/whisper/bin/whisper-cli" ] && write_wrapper whisper-cli whisper

if [ -n "$DOC_SRC" ] && [ -d "$DOC_SRC" ]; then
  mkdir -p "$D/runtime/licenses"
  cp -a "$DOC_SRC/." "$D/runtime/licenses/"
fi

cp -a deploy README.md "$D/"
mkdir -p "$D/bin" "$D/scripts" "$D/tools" "$D/docs"
cp -a bin/cv84x6-mcp-stdio "$D/bin/"
chmod 0755 "$D/bin/cv84x6-mcp-stdio"
cp scripts/install.sh scripts/uninstall.sh "$D/scripts/"
for t in tools/e2e_check.py tools/cache_e2e.py tools/stress_check.py; do
  [ -f "$t" ] && cp "$t" "$D/tools/"
done
[ -f docs/admin-api.md ] && cp docs/admin-api.md "$D/docs/"

# -- vendor wheels (cp310 / aarch64) ---------------------------------------
_vendor_pip_host=$(python3 -c 'import sys; print("cp%d%d" % sys.version_info[:2])')
_vendor_pip_flags=()
_vendor_pip_cmd=(python3 -m pip)
if [ "$_vendor_pip_host" != "cp310" ]; then
  _vendor_pip_ver=$(python3 -m pip --version | awk '{print $2}')
  _vendor_pip_major=${_vendor_pip_ver%%.*}
  if [ "${_vendor_pip_major:-0}" -lt 24 ]; then
    python3 -m pip install -q --disable-pip-version-check \
      --target "$STAGE/pip-host" "pip==24.0"
    PYTHONPATH="$STAGE/pip-host" _vendor_pip_cmd=(python3 -m pip)
  fi
  _vendor_pip_flags=(--abi cp310 --ignore-requires-python)
fi
_vendor_pip() {
  env PYTHONPATH="$STAGE/pip-host${PYTHONPATH:+:$PYTHONPATH}" \
    "${_vendor_pip_cmd[@]}" install -q --disable-pip-version-check \
    --target "$D/vendor" \
    --platform manylinux2014_aarch64 --python-version 3.10 --implementation cp \
    --only-binary=:all: "${_vendor_pip_flags[@]}" "$@"
}

grep -vE '^(numpy|pypdfium2|pillow)==' requirements-vendor-lock.txt > "$STAGE/vendor-lock-base.txt"
_vendor_pip -r "$STAGE/vendor-lock-base.txt"

NUMPY_SPEC="$(grep -oE '^numpy==[^#[:space:]]+' requirements-vendor-lock.txt)"
KB_PDFIUM_PKG="$(grep -oE '^pypdfium2==[^#[:space:]]+' requirements-vendor-lock.txt)"
KB_IMAGE_PKG="$(grep -oE '^pillow==[^#[:space:]]+' requirements-vendor-lock.txt)"
[ -n "$NUMPY_SPEC" ] && [ -n "$KB_PDFIUM_PKG" ] && [ -n "$KB_IMAGE_PKG" ] || {
  echo "requirements-vendor-lock.txt must pin numpy==, pypdfium2== and pillow==" >&2; exit 2;
}
_vendor_pip --no-deps "$NUMPY_SPEC"
_vendor_pip --no-deps "$KB_PDFIUM_PKG"
_vendor_pip --no-deps "$KB_IMAGE_PKG"

for required_pkg in fastapi uvicorn httpx pydantic numpy pypdfium2 PIL websockets; do
  compgen -G "$D/vendor/$required_pkg*" > /dev/null || {
    echo "release tree is missing vendor/$required_pkg" >&2; exit 2; }
done
rm -rf "$D/vendor/bin"
find "$D/vendor" -name '__pycache__' -prune -exec rm -rf {} +
python3 -m pip freeze --path "$D/vendor" > "$D/vendor/VENDORED.txt" 2>/dev/null || true

echo "$VERSION" > "$D/VERSION"
SOURCE_FILE="$ROOT/build/source-commit.txt"
if [ -f "$SOURCE_FILE" ]; then
  SRC_COMMIT="$(cut -d' ' -f1 "$SOURCE_FILE")"
  SRC_REPO="$(cut -d' ' -f2 "$SOURCE_FILE")"
  SRC_PATH="$(cut -d' ' -f3 "$SOURCE_FILE")"
  echo "$SRC_COMMIT" > "$D/COMMIT"
  {
    echo "service-repo: ${SRC_REPO:-unknown}"
    [ -n "${SRC_PATH:-}" ] && echo "service-path: $SRC_PATH"
  } > "$D/COMMIT.provenance"
else
  git rev-parse HEAD > "$D/COMMIT" 2>/dev/null || true
fi
(cd "$D" && find . -type f ! -name SHA256SUMS -print0 | sort -z | xargs -0 sha256sum > SHA256SUMS)

if [ -n "$STAGE_OUT" ]; then
  mkdir -p "$STAGE_OUT"
  rm -rf "$STAGE_OUT/$NAME"
  mv "$D" "$STAGE_OUT/$NAME"
  trap - EXIT
  echo "staged $STAGE_OUT/$NAME"
  exit 0
fi

mkdir -p "$OUT"
tar -C "$STAGE" -czf "$OUT/$NAME.tar.gz" "$NAME"
(cd "$OUT" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256")
echo "built $OUT/$NAME.tar.gz ($(du -h "$OUT/$NAME.tar.gz" | cut -f1))"
