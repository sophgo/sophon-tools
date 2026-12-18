#!/bin/sh
# Build and run the host-side engine tests (no NPU, no libsophon install).
#
# Links the real native/src/llm_engine.cpp against tests/native/fake_bm.cpp,
# which supplies the bmrt/bmlib symbols. The assertions then observe the engine
# binary's actual launch/sync/copy behaviour instead of grepping its source.
#
#   tests/native/run_tests.sh [path-to-libsophon-headers]
#
# Default headers: /opt/sophon/libsophon-current/include (the board layout).
set -e
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
inc=${1:-/opt/sophon/libsophon-current/include}

if [ ! -f "$inc/bmruntime_interface.h" ]; then
  echo "no libsophon headers at $inc (pass the include dir as \$1)" >&2
  exit 2
fi

out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

# The SDK image ships libjpeg's runtime object but not the bare libjpeg.so
# linker symlink (same reason native/CMakeLists.txt resolves it by path), so
# `-ljpeg` fails on a board that can run the engine perfectly well. Resolve the
# versioned soname instead, and fail with a message that says so.
jpeg="-ljpeg"
if ! g++ -std=c++17 -x c++ - -o "$out/jpeg-probe" -ljpeg >/dev/null 2>&1 <<'EOF'
int main() { return 0; }
EOF
then
  jpeg=""
  for candidate in /lib/*/libjpeg.so.8 /usr/lib/*/libjpeg.so.8 \
                   /lib/*/libjpeg.so.62 /usr/lib/*/libjpeg.so.62; do
    if [ -e "$candidate" ]; then jpeg="$candidate"; break; fi
  done
  if [ -z "$jpeg" ]; then
    echo "no libjpeg (neither -ljpeg nor a versioned libjpeg.so.N)" >&2
    exit 2
  fi
  echo "run_tests: linking $jpeg (no libjpeg.so linker symlink)" >&2
fi

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$repo/native/src" -I"$here" \
  "$here/fake_bm.cpp" "$here/test_cv84x6_launch.cpp" \
  -o "$out/test_cv84x6_launch" -lpthread

"$out/test_cv84x6_launch"
g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$repo/native/include" -I"$repo/native/src" \
  "$here/test_cv84x6_routing.cpp" -o "$out/test_cv84x6_routing"

"$out/test_cv84x6_routing"

g++ -std=c++17 -O1 -g -Wall -Wextra -I"$repo/native/src" \
  "$here/test_cv84x6_waves.cpp" -o "$out/test_cv84x6_waves" -lpthread
"$out/test_cv84x6_waves"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/llm_engine.cpp" "$here/fake_bm.cpp" "$here/test_decode_submit.cpp" \
  -o "$out/test_decode_submit" -lpthread

"$out/test_decode_submit" /dev/null

# The C ABI under simulated memory exhaustion (MYS-3195). A separate binary for
# two reasons: it replaces the global operator new to count and fail allocations,
# which would leak into the other fixtures, and it must link c_api.cpp -- the
# entry point under test -- where the engine tests deliberately link only the
# engine. c_api.cpp pulls in the OCR/VL engines for its other exports, so the
# whole library is linked and --gc-sections drops what nothing calls; the JPEG
# and zlib symbols vision.cpp needs come along with it.
g++ -std=c++17 -O1 -g -Wall -Wextra -ffunction-sections -fdata-sections \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/llm_engine.cpp" "$repo/native/src/c_api.cpp" \
  "$repo/native/src/tokenizer.cpp" "$repo/native/src/vision.cpp" \
  "$repo/native/src/embed_engine.cpp" "$repo/native/src/rerank_engine.cpp" \
  "$repo/native/src/asr_engine.cpp" "$repo/native/src/firered_asr2_engine.cpp" \
  "$repo/native/src/net_engine.cpp" \
  "$repo/native/src/vl_engine.cpp" "$repo/native/src/vl_embed_engine.cpp" \
  "$repo/native/src/vl_embed_c_api.cpp" \
  "$here/fake_bm.cpp" "$here/test_mask_c_api.cpp" \
  -o "$out/test_mask_c_api" -lpthread "$jpeg" -lz -Wl,--gc-sections

"$out/test_mask_c_api" /dev/null

# The generic single-graph runner (OCR det/rec). Separate binary: it shares the
# fake bmrt but not the chat fixture, and one build failure must not hide the
# other's results.
g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/net_engine.cpp" "$here/fake_bm.cpp" "$here/test_net_engine.cpp" \
  -o "$out/test_net_engine" -lpthread

"$out/test_net_engine"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/vl_embed_engine.cpp" "$repo/native/src/vl_embed_c_api.cpp" "$repo/native/src/vision.cpp" \
  "$here/fake_bm.cpp" "$here/test_vl_embed_engine.cpp" \
  -o "$out/test_vl_embed_engine" -lpthread "$jpeg" -lz

"$out/test_vl_embed_engine"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$repo/native/src" -I"$here" \
  "$repo/native/src/clip_engine.cpp" "$repo/native/src/clip_c_api.cpp" "$repo/native/src/vision.cpp" \
  "$here/fake_bm.cpp" "$here/test_clip_engine.cpp" \
  -o "$out/test_clip_engine" -lpthread "$jpeg" -lz

"$out/test_clip_engine"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/rerank_engine.cpp" "$here/fake_bm.cpp" "$here/test_rerank_omni.cpp" \
  -o "$out/test_rerank_omni" -lpthread

"$out/test_rerank_omni"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/qwen4_fast_engine.cpp" "$here/fake_bm.cpp" "$here/test_qwen4_fast_engine.cpp" \
  -o "$out/test_qwen4_fast_engine" -lpthread

"$out/test_qwen4_fast_engine"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/asr_engine.cpp" "$here/fake_bm.cpp" "$here/test_asr_engine.cpp" \
  -o "$out/test_asr_engine" -lpthread

"$out/test_asr_engine"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/firered_asr2_engine.cpp" "$here/fake_bm.cpp" "$here/test_firered_asr2_engine.cpp" \
  -o "$out/test_firered_asr2_engine" -lpthread

"$out/test_firered_asr2_engine"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/qwen35_fast_engine.cpp" "$here/fake_bm.cpp" "$here/test_qwen35_fast_engine.cpp" \
  -o "$out/test_qwen35_fast_engine" -lpthread

"$out/test_qwen35_fast_engine"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/qwen38_fast_engine.cpp" "$here/fake_bm.cpp" "$here/test_qwen38_fast_engine.cpp" \
  -o "$out/test_qwen38_fast_engine" -lpthread

"$out/test_qwen38_fast_engine"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/minicpmv47_fast_engine.cpp" "$here/fake_bm.cpp" "$here/test_minicpmv47_fast_engine.cpp" \
  -o "$out/test_minicpmv47_fast_engine" -lpthread

"$out/test_minicpmv47_fast_engine"

g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/qwen36_moe_fast_engine.cpp" "$here/fake_bm.cpp" "$here/test_qwen36_moe_fast_engine.cpp" \
  -o "$out/test_qwen36_moe_fast_engine" -lpthread

"$out/test_qwen36_moe_fast_engine"

# OCR static-stage routing and KV boundaries.
g++ -std=c++17 -O1 -g -Wall -Wextra \
  -I"$inc" -I"$repo/native/include" -I"$here" \
  "$repo/native/src/vl_engine.cpp" "$here/fake_bm.cpp" "$here/test_ocr_vl.cpp" \
  -o "$out/test_ocr_vl" -lpthread

"$out/test_ocr_vl"
