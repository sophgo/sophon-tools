#!/bin/bash
# get_info.sh 的 TPU 使用率路径探测回归测试（CV84X6 新旧驱动兼容）
#
# 背景：CV84X6 新版统一 bm-sophon 驱动（5.10.4-5b54a0e23 起）把 TPU 使用率节点
# 从 /sys/class/bm-tpu/bm-tpu0/device/npu_usage 迁到了
# /sys/class/bm-sophon/bm-sophon0/device/npu_usage，/proc/bmtpu 也改为
# /proc/bmsophon/card{i}/bmsophon{k}/。旧版驱动与 BM1684X/BM1688/CV186AH 仍在
# 旧路径。本测试守住三条不变量：
#   1. 探测顺序：优先 bm-sophon，不存在时回退 bm-tpu（向下兼容，零回归）；
#   2. CV84X6 5 行多核输出解析为 "usage core0 core1 core2 core3"（空格分隔，
#      不含换行，首行取 usage 丢弃 avusage）；
#   3. npu_usage 门控（输出 "Please, set [Usage enable] to 1" 或空）时写同目录
#      npu_usage_enable=1 并重读；已使能（内容含 usage:）时不再写。
#
# 用法：
#   bash source/pget_info/tests/check_npu_usage_path.sh
# 无需 root、无需开发板：把被测函数里的绝对路径重定向到夹具目录。
set -u

SCRIPT_DIR=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
SRC_SH="${GET_INFO_SRC:-$(cd "$SCRIPT_DIR/.." && pwd)/get_info.sh}"
if [ ! -f "$SRC_SH" ]; then
    echo "ERROR: 找不到 get_info.sh（$SRC_SH），可用 GET_INFO_SRC 指定" >&2
    exit 2
fi

PASS=0
FAIL=0
function ok()  { PASS=$((PASS + 1)); echo "  PASS  $1"; }
function bad() { FAIL=$((FAIL + 1)); echo "  FAIL  $1"; [ -n "${2:-}" ] && echo "        $2"; }

# [名称] [期望] [实际]
function expect_eq() {
    if [ "$2" = "$3" ]; then
        ok "$1 = $3"
    else
        bad "$1 期望 [$2] 实际 [$3]"
    fi
}

# ---------------------------------------------------------------- 加载被测函数
# get_info.sh 自顶向下执行，不能整体 source；只抽被测函数及其依赖。
FUNCS=$(mktemp) || exit 2
trap 'rm -f "$FUNCS"' EXIT
for fn in write_to_file get_npu_usage_path read_npu_usage parse_npu_usage \
          get_bmtpu_proc_dir; do
    sed -n "/^function ${fn}()/,/^}\$/p" "$SRC_SH" >> "$FUNCS"
done
if [ ! -s "$FUNCS" ]; then
    echo "ERROR: 未能从 $SRC_SH 抽取被测函数（函数名/格式变了？）" >&2
    exit 2
fi

WORK=$(mktemp -d) || exit 2
trap 'rm -f "$FUNCS"; rm -rf "$WORK"' EXIT

# 把被测函数里的绝对路径重定向到夹具目录，其余逻辑原样保留。
# 这样测的是仓库里的真实实现，而不是测试里另抄一份的副本。
SANDBOX="$WORK/funcs.sh"
sed -e "s#/sys/class/#${WORK}/sys/class/#g" \
    -e "s#/proc/bmsophon/#${WORK}/proc/bmsophon/#g" \
    -e "s#/proc/bmtpu#${WORK}/proc/bmtpu#g" \
    "$FUNCS" > "$SANDBOX"
if ! grep -q "${WORK}/sys/class/" "$SANDBOX"; then
    echo "ERROR: 路径重定向失败——get_info.sh 里的 sysfs 路径可能已变更，请同步本测试" >&2
    exit 2
fi
# shellcheck disable=SC1090
. "$SANDBOX"

NEW_DIR="$WORK/sys/class/bm-sophon/bm-sophon0/device"
OLD_DIR="$WORK/sys/class/bm-tpu/bm-tpu0/device"
PCIe_NEW_DIR="$WORK/sys/class/bm-sophon/bm-sophon1/device"

CV84X6_5LINES='usage:12 avusage:2
core0 npu usage : 10        average: 2
core1 npu usage : 12        average: 2
core2 npu usage : 14        average: 2
core3 npu usage : 12        average: 2
'

function reset_fixtures() {
    rm -rf "$WORK/sys" "$WORK/proc"
    mkdir -p "$WORK/sys/class" "$WORK/proc"
}

echo "--- 1. 新路径优先：仅 bm-sophon 存在（新版统一驱动） ---"
reset_fixtures
mkdir -p "$NEW_DIR"
printf '%s' "$CV84X6_5LINES" > "$NEW_DIR/npu_usage"
expect_eq "get_npu_usage_path 0 → bm-sophon0" \
    "$NEW_DIR/npu_usage" "$(get_npu_usage_path 0)"
expect_eq "CV84X6 5 行 → 空格分隔 5 个数" \
    "12 10 12 14 12" "$(parse_npu_usage "$(get_npu_usage_path 0)")"

echo "--- 2. 回退旧路径：仅 bm-tpu 存在（旧 CV84X6 / bm1684x / bm1688） ---"
reset_fixtures
mkdir -p "$OLD_DIR"
printf 'usage:0 avusage:0\n' > "$OLD_DIR/npu_usage"
expect_eq "get_npu_usage_path 0 → 回退 bm-tpu0" \
    "$OLD_DIR/npu_usage" "$(get_npu_usage_path 0)"
expect_eq "单行旧格式 → usage 值" "0" "$(parse_npu_usage "$(get_npu_usage_path 0)")"

echo "--- 3. 两代并存：必须优先 bm-sophon ---"
reset_fixtures
mkdir -p "$NEW_DIR" "$OLD_DIR"
printf '%s' "$CV84X6_5LINES" > "$NEW_DIR/npu_usage"
printf 'usage:42 avusage:40\n' > "$OLD_DIR/npu_usage"
expect_eq "并存时取 bm-sophon0" "$NEW_DIR/npu_usage" "$(get_npu_usage_path 0)"
expect_eq "并存时解析新路径值" "12 10 12 14 12" \
    "$(parse_npu_usage "$(get_npu_usage_path 0)")"

echo "--- 4. 两代均不存在：返回空串（不得报错/不得臆造 0） ---"
reset_fixtures
expect_eq "get_npu_usage_path 无节点 → 空" "" "$(get_npu_usage_path 0)"
expect_eq "parse_npu_usage 无节点 → 空" "" "$(parse_npu_usage "")"

echo "--- 5. 多芯序号：PCIe EP 走 bm-sophon{k} ---"
reset_fixtures
mkdir -p "$PCIe_NEW_DIR"
printf 'usage:33 avusage:30\n' > "$PCIe_NEW_DIR/npu_usage"
expect_eq "get_npu_usage_path 1 → bm-sophon1" \
    "$PCIe_NEW_DIR/npu_usage" "$(get_npu_usage_path 1)"
expect_eq "PCIe EP 解析值" "33" "$(parse_npu_usage "$(get_npu_usage_path 1)")"

echo "--- 6. 门控：输出提示句时写同目录 npu_usage_enable=1 并重读 ---"
reset_fixtures
mkdir -p "$NEW_DIR"
printf 'Please, set [Usage enable] to 1\n' > "$NEW_DIR/npu_usage"
printf '"enable": 0' > "$NEW_DIR/npu_usage_enable"
# 夹具里没有真实驱动：模拟写入 enable 后节点内容变为数字。
# 这里只验证函数确实写了 enable 文件（内容为 1）。
parse_npu_usage "$(get_npu_usage_path 0)" >/dev/null
expect_eq "门控时写入 npu_usage_enable=1" "1" "$(cat "$NEW_DIR/npu_usage_enable")"
expect_eq "门控提示句不得进入 TPU_USAGE" "" \
    "$(parse_npu_usage "$(get_npu_usage_path 0)")"

echo "--- 7. 已使能（内容含 usage:）时不得再写 npu_usage_enable ---"
reset_fixtures
mkdir -p "$NEW_DIR"
printf '%s' "$CV84X6_5LINES" > "$NEW_DIR/npu_usage"
printf '"enable": 0' > "$NEW_DIR/npu_usage_enable"
parse_npu_usage "$(get_npu_usage_path 0)" >/dev/null
expect_eq "已使能时不重写 enable" '"enable": 0' "$(cat "$NEW_DIR/npu_usage_enable")"

echo "--- 8. /proc 目录探测：新旧驱动兼容 ---"
reset_fixtures
mkdir -p "$WORK/proc/bmtpu"
: > "$WORK/proc/bmtpu/scaler_info"
expect_eq "仅 /proc/bmtpu → 旧目录" "$WORK/proc/bmtpu" "$(get_bmtpu_proc_dir)"

reset_fixtures
mkdir -p "$WORK/proc/bmsophon/card0/bmsophon0"
: > "$WORK/proc/bmsophon/card0/bmsophon0/scaler_info"
expect_eq "仅 /proc/bmsophon/card0/bmsophon0 → 新目录" \
    "$WORK/proc/bmsophon/card0/bmsophon0" "$(get_bmtpu_proc_dir)"

reset_fixtures
mkdir -p "$WORK/proc/bmsophon/card0/bmsophon0" "$WORK/proc/bmsophon/card0/bmsophon1"
: > "$WORK/proc/bmsophon/card0/bmsophon0/scaler_info"
: > "$WORK/proc/bmsophon/card0/bmsophon1/scaler_info"
expect_eq "双芯时优先 SoC 芯片 card0/bmsophon0" \
    "$WORK/proc/bmsophon/card0/bmsophon0" "$(get_bmtpu_proc_dir)"

reset_fixtures
expect_eq "两代 proc 均不存在 → 空" "" "$(get_bmtpu_proc_dir)"

echo "--- 9. 静态约束：SoC 分支不得再硬编码 bm-tpu0 路径 ---"
if grep -qE 'TPU_USAGE=.*/sys/class/bm-tpu/bm-tpu0' "$SRC_SH"; then
    bad "SoC TPU_USAGE 仍硬编码 /sys/class/bm-tpu/bm-tpu0"
else
    ok "SoC TPU_USAGE 已改为经 get_npu_usage_path 探测"
fi
if grep -q 'get_npu_usage_path' "$SRC_SH" && grep -q 'bm-sophon' "$SRC_SH"; then
    ok "已接入 bm-sophon 新路径探测"
else
    bad "未接入 bm-sophon 新路径探测"
fi
if grep -qE '/proc/bmtpu/bmdi_api_info' "$SRC_SH"; then
    bad "仍引用了禁止读取的 /proc/bmtpu/bmdi_api_info"
else
    ok "未引用禁止读取的 bmdi_api_info"
fi

echo
echo "----------------------------------------"
echo "PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ] || exit 1
