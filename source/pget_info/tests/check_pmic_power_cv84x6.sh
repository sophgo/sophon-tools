#!/bin/bash
# get_info.sh CV84X6 PMIC 功耗与电压计算回归测试（MP2985B / JWH63782 + AVP 负载线公式）
#
# 覆盖：
#   1. PMBus SLINEAR11 解码（正负指数、正负尾数、EVB 实测值与 JWH Wiki 实测值）
#   2. VOUT 解码（Direct 0x40 / VID 0x21 + 5mV/10mV + GRS 1.0/0.6/0.4 / ULINEAR16 0x16/0x17）
#   3. AVP 负载线公式 VOUT = VOUT@NO_LOAD - ILOAD * RLL, POUT = VOUT * ILOAD
#      - 典型负载线场景：V_noload=0.93V, R_LL=1.5mΩ, I=40A -> Vout=0.87V, P=34.80W
#      - 正常路径（不重复扣减压降）：MP2985B EVB 实测 937mV × 36.5625A = 34.26W
#      - READ_VOUT 缺失回退（Eq.2 正向计算）
#      - READ_IOUT 缺失回退（Eq.2 反向推导 ILOAD）
#      - 无电流无 DC 压降时保留电压、功耗留空（绝不填 0）
#      - 越界/异常值安全过滤
#   4. 端到端 mock i2cget/i2cset：验证 MP2985B(0x5303)、JWH63782(0x5702)、
#      非 root 回退 sysfs、无 PMIC 留空、且始终恢复 page0
#
# 用法：
#   bash source/pget_info/tests/check_pmic_power_cv84x6.sh
set -u

SCRIPT_DIR=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)
SRC_SH="${GET_INFO_SRC:-$(cd "$SCRIPT_DIR/.." && pwd)/get_info.sh}"
if [ ! -f "$SRC_SH" ]; then
    echo "ERROR: 找不到 get_info.sh（$SRC_SH）" >&2
    exit 2
fi

PASS=0
FAIL=0
function ok()  { PASS=$((PASS + 1)); echo "  PASS  $1"; }
function bad() { FAIL=$((FAIL + 1)); echo "  FAIL  $1"; [ -n "${2:-}" ] && echo "        $2"; }

function expect_eq() {
    if [ "$2" = "$3" ]; then
        ok "$1 = $3"
    else
        bad "$1 期望 [$2] 实际 [$3]"
    fi
}

WORK=$(mktemp -d) || exit 2
trap 'rm -rf "$WORK"' EXIT

FUNCS="$WORK/funcs.sh"
for fn in cmd_validate pmbus_decode_slinear11 pmbus_decode_vout_mv calc_cv84x6_avp_power collect_cv84x6_pmic_metrics; do
    sed -n "/^function ${fn}()/,/^}\$/p" "$SRC_SH" >> "$FUNCS"
    echo >> "$FUNCS"
done

# 重定向 sysfs/i2c-dev 路径以便离线夹具测试
SANDBOX="$WORK/sandbox.sh"
sed -e "s#/sys/devices/platform/cv84x2-dvfs#${WORK}/dvfs#g" \
    -e "s#/sys/class/i2c-dev/i2c-\*#${WORK}/i2c-dev/i2c-*#g" \
    "$FUNCS" > "$SANDBOX"

# shellcheck disable=SC1090
. "$SANDBOX"

echo "--- 1. SLINEAR11 解码 ---"
expect_eq "0xe249 (EVB ViT 36.5625A)" "36.562500" "$(pmbus_decode_slinear11 0xe249)"
expect_eq "0xc81a (EVB VOUT_DROOP 0.203125mOhm)" "0.203125" "$(pmbus_decode_slinear11 0xc81a)"
expect_eq "0xf018 (JWH63782 6.0A)" "6.000000" "$(pmbus_decode_slinear11 0xf018)"
expect_eq "0x0028 (40.0 exp=0)" "40.000000" "$(pmbus_decode_slinear11 0x0028)"
expect_eq "0xe7ff (负小噪声 -0.0625A)" "-0.062500" "$(pmbus_decode_slinear11 0xe7ff)"

echo "--- 2. VOUT 解码 (Direct / VID / ULINEAR16) ---"
expect_eq "MP2985B Direct 0x03a9 = 937mV" "937.000" "$(pmbus_decode_vout_mv 0x03a9 0x40 5 1.0)"
expect_eq "MP2985B VID 0x008b (5mV, GRS=1.0) = 940mV" "940.000" "$(pmbus_decode_vout_mv 0x008b 0x21 5 1.0)"
expect_eq "JWH63782 VID 0x001a (10mV, GRS=1.0) = 750mV" "750.000" "$(pmbus_decode_vout_mv 0x001a 0x21 10 1.0)"
expect_eq "JWH63782 VID 0x002c (10mV, GRS=1.0) = 930mV" "930.000" "$(pmbus_decode_vout_mv 0x002c 0x21 10 1.0)"
expect_eq "JWH63782 VID 0x0026 (10mV, GRS=1.0) = 870mV" "870.000" "$(pmbus_decode_vout_mv 0x0026 0x21 10 1.0)"
expect_eq "JWH63782 VID (5mV, GRS=0.6) VID=151 -> 600mV" "600.000" "$(pmbus_decode_vout_mv 151 0x21 5 0.6)"
expect_eq "ULINEAR16 N=-10 (0x16) 922 -> 900.391mV" "900.391" "$(pmbus_decode_vout_mv 922 0x16 10 1.0)"
expect_eq "ULINEAR16 N=-9 (0x17) 461 -> 900.391mV" "900.391" "$(pmbus_decode_vout_mv 461 0x17 10 1.0)"

echo "--- 3. AVP 负载线公式 (VOUT = VOUT@NO_LOAD - ILOAD * RLL) ---"
expect_eq "典型负载线 0.93V - 40A*1.5mΩ = 0.87V -> 34.80W" "870|34.80" "$(calc_cv84x6_avp_power 870 930 1.5 40)"
expect_eq "EVB MP2985B 实测 937mV × 36.5625A (不重复扣减)" "937|34.26" "$(calc_cv84x6_avp_power 937 940 0.203125 36.5625)"
expect_eq "READ_VOUT 缺失回退 Eq.(2): 930 - 40*1.5 -> 870|34.80" "870|34.80" "$(calc_cv84x6_avp_power NA 930 1.5 40)"
expect_eq "READ_IOUT 缺失反推 Eq.(2): (930-870)/1.5=40A -> 870|34.80" "870|34.80" "$(calc_cv84x6_avp_power 870 930 1.5 NA)"
expect_eq "微小负电流噪声 -0.0625A 钳位 0W" "940|0.00" "$(calc_cv84x6_avp_power 940 940 0.203125 -0.0625)"
expect_eq "仅有电压、无电流且无压降 -> 保留电压、功耗留空" "940|" "$(calc_cv84x6_avp_power 940 940 0 NA)"
expect_eq "异常电压 50mV 丢弃 -> 空串" "" "$(calc_cv84x6_avp_power 50 940 0.2 10)"
expect_eq "异常功率 500W 丢弃功耗 -> 940|" "940|" "$(calc_cv84x6_avp_power 940 940 0.2 532)"

echo "--- 4. 端到端 Mock I2C (MP2985B / JWH63782 / 非 root 回退) ---"
mkdir -p "$WORK/bin" "$WORK/i2c-dev/i2c-11" "$WORK/soc/5036000.i2c" "$WORK/dvfs"
ln -s "$WORK/soc/5036000.i2c" "$WORK/i2c-dev/i2c-11/device"

cat > "$WORK/bin/i2cset" <<'EOF'
#!/bin/bash
# 记录最后写入的 page
echo "${@: -2:1}" > "$MOCK_PAGE_FILE"
exit 0
EOF
cat > "$WORK/bin/i2cget" <<'EOF'
#!/bin/bash
# args: -a -f -y <bus> <addr> <reg> <mode>
bus="$4"; addr="$5"; reg="$6"
page=$(cat "$MOCK_PAGE_FILE" 2>/dev/null || echo "0x00")
case "$MOCK_PMIC:$addr:$page:$reg" in
  MP2985B:0x20:*:0x99) echo "0x5303" ;;
  MP2985B:0x20:0x02:0x0d) echo "0x0f32" ;; # bit4=1 -> 5mV
  MP2985B:0x20:0x02:0x0e) echo "0x000e" ;; # bit0=0 -> gain 1.0
  MP2985B:0x20:0x00:0x20) echo "0x40" ;;   # Direct 1mV/LSB
  MP2985B:0x20:0x00:0x21) echo "0x008b" ;; # 940mV
  MP2985B:0x20:0x00:0x28) echo "0xc81a" ;; # 0.203125mOhm
  MP2985B:0x20:0x00:0x8b) echo "0x03a9" ;; # 937mV
  MP2985B:0x20:0x00:0x8c) echo "0xe249" ;; # 36.5625A

  JWH63782:0x00:*:0x99) echo "0x5702" ;;
  JWH63782:0x00:0x05:0xc2) echo "0x0100" ;; # hi byte=1 -> 10mV
  JWH63782:0x00:0x05:0x22) echo "0x0000" ;; # bit[7:6]=0 -> GRS=1.0
  JWH63782:0x00:0x00:0x20) echo "0x21" ;;   # VID mode
  JWH63782:0x00:0x00:0x21) echo "0x002c" ;; # (44+49)*10 = 930mV no-load
  JWH63782:0x00:0x00:0x28) echo "0xe018" ;; # 24 * 2^-4 = 1.5mOhm
  JWH63782:0x00:0x00:0x8b) echo "0x0026" ;; # (38+49)*10 = 870mV loaded
  JWH63782:0x00:0x00:0x8c) echo "0x0028" ;; # 40A
  *) exit 1 ;;
esac
EOF
chmod +x "$WORK/bin/i2cset" "$WORK/bin/i2cget"

ORIG_PATH="$PATH"
export PATH="$WORK/bin:$PATH"
export MOCK_PAGE_FILE="$WORK/page"

export MOCK_PMIC="MP2985B"
expect_eq "Mock MP2985B @0x20 EVB 重载" "937|34.26" "$(collect_cv84x6_pmic_metrics)"
expect_eq "MP2985B 读完切回 page0" "0x00" "$(cat "$MOCK_PAGE_FILE")"

export MOCK_PMIC="JWH63782"
expect_eq "Mock JWH63782 @0x00 (0.93V-40A*1.5mΩ=0.87V)" "870|34.80" "$(collect_cv84x6_pmic_metrics)"
expect_eq "JWH63782 读完切回 page0" "0x00" "$(cat "$MOCK_PAGE_FILE")"

export MOCK_PMIC="NONE"
echo "938 mV (pmic=MP2985B)" > "$WORK/dvfs/cpu_volt_mv"
expect_eq "I2C 不可达时回退 sysfs cpu_volt_mv" "938|" "$(collect_cv84x6_pmic_metrics)"

rm -f "$WORK/dvfs/cpu_volt_mv"
expect_eq "I2C 与 sysfs 均不可达 -> 空串" "" "$(collect_cv84x6_pmic_metrics)"
export PATH="$ORIG_PATH"

echo
echo "----------------------------------------"
echo "PASS=$PASS FAIL=$FAIL"
[ "$FAIL" -eq 0 ] || exit 1
