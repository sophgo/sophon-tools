#!/bin/bash
# ota.sh U-Boot 刷机脚本生成器回归（MYS-3176 / 父任务 MYS-3172）
#
# 背景：source/pota_update/ota.sh 是「生成器」，真正在设备上跑的是它吐出来的两份
# mkimage -T script：
#   ① 刷机脚本（LOGFILE.update.cmd.scr）—— FIP 段 + 逐分区段 + 收尾
#   ② 引导脚本（LOGFILE.boot.cmd.scr）—— 设 bootcmd、读刷机脚本、source
# 这两个脚本由 U-Boot hush 解释。本脚本把生成器里「生成刷机文件」「生成刷机启动文件」
# 两段**原样抽出来**，在隔离目录里喂五款产品的包型，然后对生成结果做断言。
#
# 覆盖的四类修复（对应 MYS-3176 任务卡）：
#   A. FIP 失败处理：读失败/写失败都要停在 FIP 段（不推进进度、不刷后续分区）
#   B. 错误处理状态：错误码在清环境之前取，闪灯次数仍是 n
#   C. Linux 侧启动入口推迟到回读校验之后
#   D. U-Boot 运算符兼容：不用 setexpr / while / 算术展开，比较一律加引号
#
# 用法（仓库根）：
#   bash source/pota_update/tests/ota_uboot_script.sh
#
# 依赖：bash、mkimage（u-boot-tools）、awk、sed。不需要 gdisk/bc/root/块设备。
# 边界：只验证「生成的脚本内容」，不执行任何 U-Boot、不接触任何块设备。
# 本文件大量变量由被 source 的生产代码消费，在 shellcheck 眼里是「未使用」，属预期
# shellcheck disable=SC2034
set -u

TESTS_SRC_DIR="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"
REPO_ROOT="$(cd "${TESTS_SRC_DIR}/../../.." && pwd)"
OTA_SH="${REPO_ROOT}/source/pota_update/ota.sh"

[ -f "${OTA_SH}" ] || { echo "ERROR: 找不到 ${OTA_SH}" >&2; exit 2; }
command -v mkimage >/dev/null 2>&1 || { echo "ERROR: 需要 mkimage (u-boot-tools)" >&2; exit 2; }

WORK="$(mktemp -d)"
trap 'rm -rf "${WORK}"' EXIT

PASS=0
FAIL=0
FAILED_NAMES=()
ok()   { PASS=$((PASS + 1)); printf '  ok   %s\n' "$1"; }
bad()  { FAIL=$((FAIL + 1)); FAILED_NAMES+=("$1"); printf '  FAIL %s%s\n' "$1" "${2:+ — $2}"; }
check_eq()  { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "expect [$2] got [$3]"; fi; }
check_has() { if printf '%s' "$2" | grep -qF -- "$3"; then ok "$1"; else bad "$1" "missing [$3]"; fi; }
check_not() { if printf '%s' "$2" | grep -qF -- "$3"; then bad "$1" "should NOT contain [$3]"; else ok "$1"; fi; }
# 生成脚本里「某个动作出现了几次」——用来数 boot0 写入条数 / FIP 写入条数
count_of() { printf '%s' "$1" | grep -cF -- "$2"; }

# ---------------------------------------------------------------- 抽生成器两段
# ① 配置头（led_env_str / ota_led_blink_chain / OTA_MAX_RETRY_DOTS 等）
CFG_START=$(grep -n '^# 配置区域' "${OTA_SH}" | head -n1 | cut -d: -f1)
CFG_END=$(grep -n '^rm -rf /dev/shm/ota_success_flag' "${OTA_SH}" | head -n1 | cut -d: -f1)
# ② 生成刷机文件 + 生成刷机启动文件（到成功日志为止）
# 注意：从「生成刷机文件」开始抽，而不是更早的「地址表」段 —— 地址表段会从真实包文件
# 重新解析出写入列表，把夹具喂进去的数组整体覆盖掉。地址表段的解析逻辑与空列表守卫
# 由 E 组用例单独覆盖。
GEN_START=$(grep -n '^# 生成刷机文件$' "${OTA_SH}" | head -n1 | cut -d: -f1)
GEN_END=$(grep -n 'Generate Upgrade boot Script success' "${OTA_SH}" | head -n1 | cut -d: -f1)
# ③ Linux 侧写包/回读/切换入口
LIN_START=$(grep -n '^# 将包写入emmc' "${OTA_SH}" | head -n1 | cut -d: -f1)

for v in CFG_START CFG_END GEN_START GEN_END LIN_START; do
    eval "val=\$$v"
    [ -n "${val}" ] || { echo "ERROR: 定位不到 ${v}，ota.sh 结构可能已变化" >&2; exit 2; }
done

sed -n "${CFG_START},$((CFG_END - 1))p" "${OTA_SH}" > "${WORK}/cfg.sh"
sed -n "${GEN_START},${GEN_END}p"     "${OTA_SH}" > "${WORK}/gen.sh"

# 生成器依赖的上下文：这些在真机上由前序流程算好，这里给出可控的等价输入。
cat > "${WORK}/ctx.sh" <<'CTX'
# --- 被测生成器需要的上下文（由测试夹具注入） ---
EMMC_SECTOR_B=512
original_ifs=$IFS
panic() { echo "[PANIC] $*"; return 1; }
file_validate() { [ -r "$(printf '%s\n' "$1" | head -1)" ]; }

# LOGFILE 在真机上由前序流程设为 «脚本路径».log；生成器用它派生产物名
LOGFILE="$PWD/ota_test"

# 生成器会用到的、正常流程里已经算好的量
OTA_PACK_WRITE_START_SECTOR=1048576
OTA_FIP_WRITE_OFFSET=0x100000
OTA_FIP_WRITE_SIZE=0x800
OTA_UPDATE_PACK_WRITE_OFFSET=$((0x100000 + 0x800))
OTA_FIP_FILE=fip.bin
OTA_NEW_LAST_PACK_NAME=data
OTA_FIP_UPDATE_CMD_FILE=boot_fip.scr
OTA_EMMC_UPDATE_CMD_FILE="boot_emmc-gpt.scr boot_emmc-boot.scr boot_emmc-rootfs.scr"
OTA_PACK_READ_FILE_CMD=load
OTA_UPDATE_SCRIPT_FILE_OFFSET=0x300000
OTA_UPDATE_SCRIPT_FILE_SIZE=0x40
# otaenvsetup_str 在真机上由 CPU_MODEL 派生（bm1684 才注入旧环境变量补齐）
otaenvsetup_str="setenv otaenvset ';'
"
LAST_PART_NOT_FLASH=1
UBOOT_ENV_SUPPORT_OTA_ENABLE=1

# 生成器会 stat 这些文件算块数，夹具放占位内容即可（只需存在且非空）
for _f in "${OTA_FIP_FILE}" "${OTA_FIP_UPDATE_CMD_FILE}"; do
    [ -s "${_f}" ] || printf 'placeholder\n' > "${_f}"
done
unset _f

# refresh 由夹具在每次 load_case 时重设
CTX

# ---------------------------------------------------------------- 夹具装载
# load_case <cpu_model> <fip_write_offsets...>  —— 每个参数是一条 boot0 写入的偏移
load_case() {
    local model="$1"; shift
    CPU_MODEL="${model}"
    OTA_FIP_FLASH_OFFSET=()
    OTA_FIP_FLASH_SIZE=()
    local o
    for o in "$@"; do
        OTA_FIP_FLASH_OFFSET+=("${o}")
        OTA_FIP_FLASH_SIZE+=("0x800")
    done

    # 分区文件列表（三份：gpt/boot/rootfs，够验证逐段结构）
    OTA_EMMC_FILES=(gpt.1-of-1.gz boot.1-of-1.gz rootfs.1-of-1.gz)
    declare -gA OTA_EMMC_FLASH_OFFSET OTA_EMMC_FLASH_SIZE OTA_EMMC_FLASH_UNZIP_SIZE \
               OTA_EMMC_WRITE_OFFSET OTA_EMMC_WRITE_SIZE
    OTA_EMMC_FLASH_OFFSET=(); OTA_EMMC_FLASH_SIZE=(); OTA_EMMC_FLASH_UNZIP_SIZE=()
    OTA_EMMC_WRITE_OFFSET=(); OTA_EMMC_WRITE_SIZE=()
    local i
    for i in 0 1 2; do
        local f="${OTA_EMMC_FILES[$i]}"
        OTA_EMMC_FLASH_OFFSET["${f}"]="0x$(printf '%X' $((i * 0x2000)))"
        OTA_EMMC_FLASH_SIZE["${f}"]="0x100"
        OTA_EMMC_FLASH_UNZIP_SIZE["${f}"]=4194304
        OTA_EMMC_WRITE_OFFSET["${f}"]="0x$(printf '%X' $((0x200000 + i * 0x1000)))"
        OTA_EMMC_WRITE_SIZE["${f}"]="0x80"
    done
}

# generate <case-name>  —— 在隔离目录里跑一次生成器，导出两个 .cmd
generate() {
    local name="$1"
    local dir="${WORK}/gen_${name}"
    rm -rf "${dir}"; mkdir -p "${dir}"
    (
        cd "${dir}" || exit 1
        # shellcheck source=/dev/null
        . "${WORK}/ctx.sh"
        # shellcheck source=/dev/null
        . "${WORK}/cfg.sh"
        # shellcheck source=/dev/null
        . "${WORK}/gen.sh"
    ) >"${dir}/run.log" 2>&1
    local rc=$?
    if [ "${rc}" != "0" ]; then
        echo "  [gen ${name} rc=${rc}]" ; tail -5 "${dir}/run.log"
        return "${rc}"
    fi
    # 生成器把产物放在 $LOGFILE.update.cmd / $LOGFILE.boot.cmd
    UPDATE_CMD=$(ls "${dir}"/*.update.cmd 2>/dev/null | head -1)
    BOOT_CMD=$(ls "${dir}"/*.boot.cmd 2>/dev/null | head -1)
    [ -n "${UPDATE_CMD}" ] && [ -n "${BOOT_CMD}" ] || {
        echo "  [gen ${name}] 产物缺失"; ls "${dir}"; return 1; }
    UPDATE_SCR="${UPDATE_CMD}.scr"
    BOOT_SCR="${BOOT_CMD}.scr"
    return 0
}

echo "== 夹具自检 =="
load_case cv84x6 0x0 0x800
if generate selftest; then
    ok "生成器可在隔离目录运行并产出 .cmd / .scr"
else
    bad "生成器无法运行（后续用例将不可信）"
fi
check_eq "生成器产物 mkimage 脚本非空" "yes" "$([ -s "${UPDATE_SCR}" ] && echo yes || echo no)"

# ---------------------------------------------------------------- A. FIP 失败处理
echo
echo "== A. FIP 段失败必须停在本段（不推进进度、不刷后续分区） =="

# A1/A2：两种情况各验一遍 —— spi(bm1684) 与 boot0(cv84x6)
load_case cv84x6 0x0 0x800
generate cv_fip >/dev/null 2>&1 || bad "cv84x6 生成失败"
body="$(cat "${UPDATE_CMD}")"

check_has "A1 boot0 FIP 读失败 -> run ota_fail（不再 skip 后继续）" \
    "${body}" 'if test $? -ne 0; then setenv LED_OTA_ERROR_FLAG 7;run ota_fail;fi'
check_not "A2 不再出现「读失败就跳过 FIP」的 skip fip flash" "${body}" 'echo skip fip flash.'
# boot0 段里有 3 处 LED_OTA_ERROR_FLAG 3：切 boot0 失败 1 处 + 每条 mmc write 各 1 处。
# 2 条写入选自包内 boot_fip.scr，所以这里必须是 3；旧版是 0。
check_eq "A3 boot0 切分区 + 每条 mmc write 都检查返回值（1+2=3 处）" \
    "3" "$(count_of "${body}" 'if test $? -ne 0; then setenv LED_OTA_ERROR_FLAG 3;run ota_fail;fi')"
# FIP 段必须闭包在 ota_fail 里 —— 失败不再流向「推进 flag」
fip_block="$(printf '%s' "${body}" | awk '/if test "\$\{OTA_UPDATE_FLAG\}" = \.; then/{f=1} f{print} f&&/^fi$/{exit}')"
check_has "A4 FIP 段内失败路径走 ota_fail" "${fip_block}" 'run ota_fail'
# FIP 段必须在「推进进度」之前就跳出：ota_fail 内含 reset 路径，而
# run ota_update_flag_add1 只允许出现在段尾（失败分支必须已经离开）
# boot0：读FIP 1 处 + 切 boot0 1 处 + 2 条写入 = 4 个失败检查点（旧版 1 处）
fip_fail_lines="$(printf '%s' "${fip_block}" | grep -c 'run ota_fail')"
check_eq "A5 FIP 段失败检查点 = 读1+切1+每条写入2" "4" "${fip_fail_lines}"
check_has "A6 FIP 段尾才推进进度" "${fip_block}" 'run ota_update_flag_add1'

load_case bm1684
generate bm_fip >/dev/null 2>&1 || bad "bm1684 生成失败"
body="$(cat "${UPDATE_CMD}")"
check_has "A6 SPI FIP 读失败 -> run ota_fail" \
    "${body}" 'if test $? -ne 0; then setenv LED_OTA_ERROR_FLAG 7;run ota_fail;fi'
check_not "A7 SPI 不再有「读失败就跳过 SPI 更新」" "${body}" 'echo skip SPI flash update.'
check_has "A8 SPI sf update 之后检查返回值" "${body}" 'if test $? -ne 0; then setenv LED_OTA_ERROR_FLAG 3;run ota_fail;fi'
# SPI 段：sf probe 1 处 + 两个 sf update 各 1 处 = 3 处（旧版只有 sf probe 那 1 处）
check_eq "A9 SPI sf probe + 双段 sf update 都检查返回值（3 处）" \
    "3" "$(count_of "${body}" 'if test $? -ne 0; then setenv LED_OTA_ERROR_FLAG 3;run ota_fail;fi')"

# A10：正常包必须保留既有地址/顺序/写入次数
load_case cv84x6 0x0 0x800
generate cv_normal >/dev/null 2>&1
body="$(cat "${UPDATE_CMD}")"
check_eq "A10 正常包 boot0 仍是 2 条写入、偏移与包脚本一致" \
    "2" "$(printf '%s' "${body}" | grep -cE '^mmc write \$\{ramdisk_addr_r\} 0x(0|800) 0x800$')"

# ---------------------------------------------------------------- B. 错误处理状态
echo
echo "== B. 错误码在清环境之前取出，闪灯次数仍为 n =="

gen_all="$(cat "${UPDATE_CMD}")${BOOT_CMD:+$(cat "${BOOT_CMD}")}"
check_not "B1 handler 不再一上来就 env default -a" "${gen_all}" "led_ota_flash_error 'env default -a"
check_has "B2 handler 先取错误码" "${gen_all}" 'setenv ledcode $LED_OTA_ERROR_FLAG'
# 取错误码必须早于 env default -a
err_handler="$(printf '%s' "${gen_all}" | sed -n "/setenv ota_fail '/,/run ota_after_error/p")"
pos_code=$(printf '%s' "${err_handler}" | grep -bo 'setenv ledcode \$LED_OTA_ERROR_FLAG' | head -1 | cut -d: -f1)
pos_default=$(printf '%s' "${err_handler}" | grep -bo 'env default -a' | head -1 | cut -d: -f1)
if [ -n "${pos_code}" ] && { [ -z "${pos_default}" ] || [ "${pos_code}" -lt "${pos_default}" ]; }; then
    ok "B3 取错误码的顺序早于 env default -a"
else
    bad "B3 取错误码的顺序早于 env default -a" "code=${pos_code:-none} default=${pos_default:-none}"
fi
# 闪灯：n=1..6 都写死，每档闪烁次数 = n 次
# 闪灯链是一串 `if test "$ledcode" = N;then <N 次闪烁>fi;`，逐个分支取 body 数闪烁次数
blink_body() { # <n>
    printf '%s' "${gen_all}" | awk -v n="$1" '{
        m = "if test \"$ledcode\" = " n ";then";
        i = index($0, m);
        if (i > 0) {
            rest = substr($0, i + length(m));
            j = index(rest, "fi;");
            if (j > 0) { print substr(rest, 1, j - 1); exit }
        }
    }'
}
for n in 1 2 3 4 5 6 7; do
    cnt=$(blink_body "${n}" | grep -o 'led error on' | wc -l)
    check_eq "B4 错误码 ${n} 的 error 灯闪烁次数 = ${n}" "${n}" "${cnt}"
done
check_not "B5 不再用 setexpr 做自增" "${gen_all}" 'setexpr ledei'
check_not "B6 不再用 while 循环" "${gen_all}" 'while test'
# 旧版病根：handler 先 env default -a 删掉 LED_OTA_ERROR_FLAG，while 条件里的右值随之消失。
# 未加引号时 do_test 把它判成恒真（厂商 do_test 实测），叠加 bm1684 无 setexpr（ledei 永不
# 递增）就是死循环。这里钉住「闪灯分支引用的是已保存的 ledcode，且不再引用会被删的变量」。
check_has "B7 闪灯分支引用已保存的 ledcode" "${gen_all}" 'if test "$ledcode" = 1;then'
check_not "B8 不再出现 test \$ledei -lt（旧版恒真条件）" "${gen_all}" 'test $ledei -lt'

# ---- 失败重试有界 + 放弃后能回到原启动入口（「不能永久掉线」的落点） ----
# 注意：led_env_str 里的续行符在 bash 里会把整条 setenv 合成**一行**，
# 所以这里按行取，不按段落取。
giveup_line="$(printf '%s\n' "${gen_all}" | grep -F "setenv ota_give_up '" | head -1)"
aftererr_line="$(printf '%s\n' "${gen_all}" | grep -F "setenv ota_after_error '" | head -1)"
check_has "B9 重试上限用字面量判定（4 个点）" "${aftererr_line}" 'setenv OTA_RETRY ${OTA_RETRY}.'
check_has "B10 达到上限才进入放弃分支" "${aftererr_line}" 'if test "$OTA_RETRY" = "....";then'
check_has "B11 放弃时把 bootcmd 改回 bootcmd_otabak（下次上电不再进 OTA）" \
    "${giveup_line}" 'if test -n "$bootcmd_otabak";then setenv bootcmd "$bootcmd_otabak";'
check_has "B12 放弃时恢复 media 上的 boot.scr.emmc 备份" \
    "${giveup_line}" 'fatwrite mmc 0:1 ${scriptaddr} boot.scr.emmc $filesize'
# 只有「连 bootcmd_otabak 都没有」的异常镜像才退回 env default -a
giveup_default=$(printf '%s' "${giveup_line}" | grep -o 'env default -a' | wc -l)
check_eq "B13 放弃路径中 env default -a 只作为最后兜底（1 处）" "1" "${giveup_default}"
check_has "B14 放弃后 saveenv 落盘" "${giveup_line}" 'saveenv'
check_has "B15 放弃后有明确串口提示" "${giveup_line}" 'OTA UPDATE ABORTED'
# 未到上限必须复位重试（不能既不复位也不放弃）
check_has "B16 未到上限时 reset 重试" "${aftererr_line}" 'run ota_give_up;fi;reset'

# ---- 错误码与闪灯分支必须一一对应 ----
# 生成脚本里每一个 setenv LED_OTA_ERROR_FLAG N 都必须在闪灯链里有 N 次的分支，
# 否则那个错误码会「闪 0 次」—— 现场看起来像没报错。（v1.5.9 新增错误码 7 时踩过。）
# 0 是初始化值（setenv LED_OTA_ERROR_FLAG 0），不是错误码，排除
used_codes=$(printf '%s' "${gen_all}" | grep -oE 'setenv LED_OTA_ERROR_FLAG [0-9]+' \
    | awk '$3 != 0 {print $3}' | sort -un)
missing=""
for c in ${used_codes}; do
    blink_body "${c}" | grep -q 'led error on' || missing="${missing} ${c}"
done
if [ -z "${missing}" ]; then
    ok "F0 每个用到的错误码都有对应闪灯分支（已覆盖: $(echo ${used_codes} | tr '\n' ' ')）"
else
    bad "F0 每个用到的错误码都有对应闪灯分支" "缺:${missing}"
fi

# ---- 环境变量定义的完整性 ----
# led_env_str 是一段双引号多行字符串；里面若出现 # 开头的行，bash 不当注释，
# 而 U-Boot 会把 # 之后吃掉 —— 曾因此让 ota_give_up 整条定义静默消失。
for v in led_ota_flash_run led_ota_flash_run_flash led_ota_flash_ok \
         LED_OTA_ERROR_FLAG ota_fail ota_after_error ota_give_up; do
    if printf '%s' "${gen_all}" | grep -q "^setenv ${v} "; then
        ok "F1 ${v} 已定义在生成的脚本里"
    else
        bad "F1 ${v} 已定义在生成的脚本里" "缺失（多行字符串被 # 或引号截断？）"
    fi
done
# 生成脚本里不该残留被截断的注释（多行字符串里误写 # 的特征）
if printf '%s' "${gen_all}" | grep -qE '^#   '; then
    bad "F2 生成脚本不含被 # 截断残留的注释" \
        "$(printf '%s' "${gen_all}" | grep -m1 -E '^#   ')"
else
    ok "F2 生成脚本不含被 # 截断残留的注释"
fi

# ---------------------------------------------------------------- D. 运算符兼容
echo
echo "== D. U-Boot 运算符兼容（后台产品普遍不支持的写法必须消失） =="

for name in cv84x6 bm1684 bm1688 cv186ah bm1684x; do
    case "${name}" in
        bm1684|bm1684x) load_case "${name}" ;;         # SPI 分支，无 boot0 写入列表
        *)              load_case "${name}" 0x0 0x800 ;;
    esac
    generate "op_${name}" >/dev/null 2>&1 || { bad "D0 ${name} 生成失败"; continue; }
    all="$(cat "${UPDATE_CMD}")$(cat "${BOOT_CMD}")"
    check_not "D1 ${name}: 不含 setexpr（bm1684 U-Boot 未编入 CONFIG_CMD_SETEXPR）" "${all}" 'setexpr'
    check_not "D2 ${name}: 不含 while/until 循环" "${all}" 'while test'
    check_not "D3 ${name}: 不含算术展开 \$((" "${all}" '$(('
    # 未加引号的变量比较：`test $X = ...` / `test $X != ...` 在 X 为空时会塌成 2 参数，
    # do_test 直接 return 1（假），语义反了。这里禁止出现未加引号的变量做比较。
    if printf '%s' "${all}" | grep -qE 'test +\$[A-Za-z_][A-Za-z0-9_]* +(=|!=|-eq|-ne|-lt|-gt|-le|-ge)'; then
        bad "D4 ${name}: 存在未加引号的变量比较" "$(printf '%s' "${all}" | grep -oE 'test +\$[A-Za-z_]+ +(=|!=|-eq|-ne|-lt|-gt|-le|-ge)' | head -1)"
    else
        ok "D4 ${name}: 变量比较均已加引号"
    fi
    # 只允许白名单内的 test 运算符
    if printf '%s' "${all}" | grep -oE 'test +"?[^;"]*"? +[^ ]+' | grep -oE ' (-[a-z]{1,2}) ' | sort -u | grep -vE ' (-eq|-ne|-lt|-le|-gt|-ge|-z|-n) ' | grep -q .; then
        bad "D5 ${name}: 使用了非白名单 test 运算符" \
            "$(printf '%s' "${all}" | grep -oE 'test +[^;]*' | grep -oE ' -[a-z]{1,2} ' | sort -u | tr '\n' ' ')"
    else
        ok "D5 ${name}: test 运算符都在白名单内（-eq -ne -lt -le -gt -ge -z -n）"
    fi
    # 引号平衡：生成的 hush 脚本里单引号必须成对，否则 U-Boot 解析到 EOF
    sq=$(printf '%s' "${all}" | tr -cd "'" | wc -c)
    check_eq "D6 ${name}: 单引号成对" "0" "$((sq % 2))"
done

# ---------------------------------------------------------------- C. Linux 侧顺序
echo
echo "== C. 启动入口切换到回读校验之后 =="

lin_block="$(sed -n "${LIN_START},\$p" "${OTA_SH}")"
# 回读校验的锚点：最后一次 md5 比对通过之后的成功日志
pos_readback=$(printf '%s' "${lin_block}" | grep -n 'chack pack md5sum on emmc success' | head -1 | cut -d: -f1)
pos_switch=$(printf '%s' "${lin_block}" | grep -n 'Write update script to boot start' | head -1 | cut -d: -f1)
if [ -n "${pos_readback}" ] && [ -n "${pos_switch}" ] && [ "${pos_switch}" -gt "${pos_readback}" ]; then
    ok "C1 回读校验成功之后才替换 /boot/boot.scr.emmc"
else
    bad "C1 回读校验成功之后才替换 /boot/boot.scr.emmc" "readback=${pos_readback:-none} switch=${pos_switch:-none}"
fi
# 只看代码行，注释里提到旧写法不算（注释是解释这段为什么改）
lin_code="$(printf '%s' "${lin_block}" | grep -vE '^\s*#')"
check_not "C2 备份判存不再用相对路径（代码行）" "${lin_code}" '[ ! -f boot.scr.emmc.otabak ]'
check_has "C3 备份判存使用绝对路径" "${lin_code}" '[ ! -f "$OTA_BOOT_ENTRY_BAK" ]'
check_has "C4 覆盖前核对备份 md5" "${lin_block}" 'backup $OTA_BOOT_ENTRY_BAK md5 mismatch'
check_has "C5 写入后回读核对新入口 md5" "${lin_block}" 'boot entry $OTA_BOOT_ENTRY md5'
check_has "C6 新入口校验失败时恢复旧入口" "${lin_block}" 'cp "$OTA_BOOT_ENTRY_BAK" "$OTA_BOOT_ENTRY"'
# 生成引导脚本时不得再用会自我覆盖的 bootcmd_otabak 赋值
check_has "C7 bootcmd_otabak 只在为空时写入（避免第二次覆盖备份）" \
    "$(cat "${BOOT_CMD}")" 'if test -z "$bootcmd_otabak"; then setenv bootcmd_otabak "$bootcmd"; fi'

# ---------------------------------------------------------------- E. 空写入列表拦截
echo
echo "== E. 空写入列表必须 panic，不得生成「假成功」脚本 =="
# 直接把生成器里的守卫段抽出来跑：把列表清空后应当 panic
sed -n "$(grep -n '空写入列表 = 假成功' "${OTA_SH}" | head -1 | cut -d: -f1),\
$(grep -n 'Generate Upgrade Package File Address Data Table success' "${OTA_SH}" | head -1 | cut -d: -f1)p" \
    "${OTA_SH}" > "${WORK}/guard.sh"
grep -q 'panic' "${WORK}/guard.sh" || { echo "ERROR: 抽取的守卫段不含 panic" >&2; exit 2; }

run_guard() { # <fip_count> <files_count>
    (
        EMMC_SECTOR_B=512
        panic() { echo "PANIC:$*"; exit 1; }
        OTA_FIP_UPDATE_CMD_FILE=boot_fip.scr
        OTA_EMMC_UPDATE_CMD_FILE=boot_emmc.cmd
        echo 'x' > boot_fip.scr
        OTA_FIP_FLASH_OFFSET=(); OTA_FIP_FLASH_SIZE=()
        OTA_EMMC_FILES=()
        declare -A OTA_EMMC_FLASH_OFFSET OTA_EMMC_FLASH_SIZE OTA_EMMC_FLASH_UNZIP_SIZE \
                   OTA_EMMC_WRITE_OFFSET OTA_EMMC_WRITE_SIZE
        OTA_EMMC_FLASH_OFFSET=(); OTA_EMMC_FLASH_SIZE=(); OTA_EMMC_FLASH_UNZIP_SIZE=()
        OTA_EMMC_WRITE_OFFSET=(); OTA_EMMC_WRITE_SIZE=()
        local i
        for ((i = 0; i < $1; i++)); do
            OTA_FIP_FLASH_OFFSET+=("0x0"); OTA_FIP_FLASH_SIZE+=("0x800")
        done
        for ((i = 0; i < $2; i++)); do
            OTA_EMMC_FILES+=("f${i}.gz")
            OTA_EMMC_FLASH_OFFSET["f${i}.gz"]=0x0
            OTA_EMMC_FLASH_SIZE["f${i}.gz"]=0x100
            OTA_EMMC_FLASH_UNZIP_SIZE["f${i}.gz"]=4096
            OTA_EMMC_WRITE_OFFSET["f${i}.gz"]=0x200000
            OTA_EMMC_WRITE_SIZE["f${i}.gz"]=0x80
        done
        # shellcheck source=/dev/null
        . "${WORK}/guard.sh"
    ) 2>&1
}
out=$(cd "${WORK}" && run_guard 0 3)
if printf '%s' "${out}" | grep -q 'PANIC:.*no .mmc write. line'; then
    ok "E1 FIP 写入列表为空 -> panic"
else
    bad "E1 FIP 写入列表为空 -> panic" "got: ${out}"
fi
out=$(cd "${WORK}" && run_guard 2 0)
if printf '%s' "${out}" | grep -q 'PANIC:.*no partition image matched'; then
    ok "E2 分区写入列表为空 -> panic"
else
    bad "E2 分区写入列表为空 -> panic" "got: ${out}"
fi
out=$(cd "${WORK}" && run_guard 2 3)
if printf '%s' "${out}" | grep -q 'PANIC'; then
    bad "E3 正常列表不应 panic" "got: ${out}"
else
    ok "E3 正常列表放行"
fi

# ---------------------------------------------------------------- 汇总
echo
printf '总计: %d PASS / %d FAIL\n' "${PASS}" "${FAIL}"
if [ "${FAIL}" -ne 0 ]; then
    printf '失败项:\n'
    printf '  - %s\n' "${FAILED_NAMES[@]}"
    exit 1
fi
exit 0
