#!/usr/bin/env bash
# Real engine lifecycle and table decoders against the host-only fake SDK.
set -euo pipefail
cd "$(dirname "$0")/../.."
inc=${1:-/opt/sophon/libsophon-current/include}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
export ASAN_OPTIONS=detect_leaks=1:halt_on_error=1:quarantine_size_mb=64
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
flags=(-std=c++17 -Wall -Wextra -O2 -g1 -fno-omit-frame-pointer
       -fsanitize=address,undefined,leak -I"$inc" -Inative/include -Itests/native)
compiler=${CXX:-clang++}
"$compiler" "${flags[@]}" -c tests/native/fake_bm.cpp -o "$out/fake.o"
for engine in qwen35 qwen38 qwen36_moe minicpmv47 qwen4; do
  name=${engine}_fast_engine
  "$compiler" "${flags[@]}" "native/src/$name.cpp" "tests/native/test_$name.cpp" \
    "$out/fake.o" -lpthread -o "$out/$name"
  "$out/$name"
done
