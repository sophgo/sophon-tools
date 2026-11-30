#!/bin/bash
# 参考链接：https://github.com/sophgo/sophon-tools/tree/main/source/pota_update

# 配置区域
EMMC_SECTOR_B=512

rm -rf /dev/shm/ota_success_flag
rm -rf /dev/shm/ota_error_flag

function panic() {
    set >>"$LOGFILE"
    if [ $# -gt 0 ]; then
        echo "" >&1
        echo "[PANIC] $@" >&1
        echo "" >&1
    fi
    if [[ "$LAST_PART_NOT_FLASH" == "1" ]] || [[ "$LAST_PART_NOT_FLASH" == "LAST_PART_NOT_FLASH" \
]]; then
        if [ -f "$WORK_DIR/gpt.gz.ota_update_bak" ]; then
            mv "$WORK_DIR/gpt.gz.ota_update_bak" "$WORK_DIR/gpt.gz"
        fi
    fi
    popd &>/dev/null
    touch /dev/shm/ota_error_flag
    wall "[OTA PANIC] $@"
    exit 1
}

function file_validate() {
    local file
    # 入参可能为 find 多行结果（如 md5 文件），取首行；单路径场景行为不变
    file="$(printf '%s\n' "$1" | head -1)"
    [ -r "$file" ] || panic "$file is not readable"
}

# 必须是root账户
if [ ! "$(id -u)" -eq 0 ]; then
    panic "must use root"
fi

# 检查的工具（pigz: SHELL_NEED_AUTOBOOT_ONCE 重打包路径实际调用）
need_tools=("systemd" "systemd-run" "tee" "exec" "echo" "bc" "gdisk" "mkimage" "awk" "sed" "tr" \
"gzip" "pigz" "dd" "sgdisk" "fdisk" "fuser" "wall" "head" "cmp" "mktemp" "sync")
for tool in "${need_tools[@]}"; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        panic "$tool: cannot find"
    fi
done

CPU_MODEL=$(awk -F': ' '/model name/{print $2; exit}' /proc/cpuinfo)

# model name 兜底：CV84X2（SDK 标识 cv84x6）内核 compat 模式下 model name 可能输出
# null/缺行/或 cv186ah（0x27102014 & 0x7 常为 0x1 → 打印 "cv186ah"）。cv84x6 与 cv186ah
# 同为 CV 系但刷机包/路由路径需保持一致，以 dts 为权威信号二次识别：CV84X2 内核 dts 递归含
# "cvitek,cv84x6-*" compatible，而真实 bm1688/cv186ah 的 dts 不含。落入歧义集且 dts 含
# cv84x6 特征时升级为 cv84x6；已确定的 bm1684x/bm1684/bm1688 model name 不作改写。
case "${CPU_MODEL}" in
    ""|null|cv186ah)
        if [ -d /proc/device-tree ]; then
            _cv_match=$(find -L /proc/device-tree -name compatible -type f \
                -exec grep -la "cv84x6" {} + 2>/dev/null)
            if [ -n "${_cv_match}" ]; then
                CPU_MODEL="cv84x6"
            fi
            unset _cv_match
        fi
        ;;
esac

! [[ "$CPU_MODEL" == "" ]] || panic "cannot get cpu model from /proc/cpuinfo"
SOC_MODE_CPU_MODEL=("bm1684x" "bm1684" "bm1688" "cv186ah" "cv84x6")
WORK_MODE="ERROR"
for element in "${SOC_MODE_CPU_MODEL[@]}"; do
    if [ "$element" == "$CPU_MODEL" ]; then
        WORK_MODE="SOC"
        break
    fi
done
if [[ "$WORK_MODE" == "ERROR" ]]; then
    panic "chip type [$CPU_MODEL] not support"
fi

# 刷机用环境变量
if [[ "${CPU_MODEL}" == "bm1684" ]]; then
    # v3.0.0 uboot
otaenvsetup_str="setenv otaenvset 'if test -n \"\${unzip_addr}\";then echo \"new version uboot\"; \
else setenv ramdisk_addr_b 0x310400000; \
setenv ramdisk_addr_r 0x310000000; \
setenv scriptaddr 0x300040000; \
setenv chip_type bm1684; \
setenv unzip_addr 0x320000000; \
fi'
"
else
otaenvsetup_str="setenv otaenvset 'true'
"
fi

# 检查参数
LAST_PART_NOT_FLASH=1
SHELL_NEED_AUTOBOOT_ONCE=""
SHELL_NEED_AUTOBOOT_ONCE_TEMP_DIR=""
RUN_WORK_DIR=""
for arg in "$@"; do
    case $arg in
        RUN_WORK_DIR=*)
            RUN_WORK_DIR="${arg#*=}"
            shift
            ;;
        LAST_PART_NOT_FLASH=*)
            LAST_PART_NOT_FLASH="${arg#*=}"
            shift
            ;;
        SHELL_NEED_AUTOBOOT_ONCE=*)
            SHELL_NEED_AUTOBOOT_ONCE="${arg#*=}"
            SHELL_NEED_AUTOBOOT_ONCE="$(readlink -f "${SHELL_NEED_AUTOBOOT_ONCE}")"
            shift
            ;;
        SHELL_NEED_AUTOBOOT_ONCE_TEMP_DIR=*)
            SHELL_NEED_AUTOBOOT_ONCE_TEMP_DIR="${arg#*=}"
            SHELL_NEED_AUTOBOOT_ONCE_TEMP_DIR="$(readlink -f "${SHELL_NEED_AUTOBOOT_ONCE_TEMP_DIR}")"
            shift
            ;;
    esac
done

# 启动后台服务，依赖systemd
DDR_SHELL_FILE="/dev/shm/ota_shell.sh"
SHELL_FILE="$(readlink -f "${BASH_SOURCE[0]}")"
if [[ "$SHELL_FILE" != "${DDR_SHELL_FILE}" ]]; then
    rm -f "${DDR_SHELL_FILE}"
    cp "$SHELL_FILE" "${DDR_SHELL_FILE}"
    chmod +x "${DDR_SHELL_FILE}"
    cd /
    sudo systemctl stop sophon-ota-update.service 2>/dev/null
    sudo systemctl reset-failed sophon-ota-update.service 2>/dev/null
    sudo rm /run/systemd/transient/sophon-ota-update.service 2>/dev/null
    sudo systemctl daemon-reload 2>/dev/null
    # systemd-run 的 bash -c 参数在远端 shell 解析；参数来自外部刷机包路径，
    # 必须逐参数单引号转义，防止特殊字符（空格/引号/$）导致注入。
    _sh_quote() { printf "'%s'" "${1//\'/\'\\\'\'}"; }
    _ota_run_cmd=""
    for _ota_arg in \
        "$DDR_SHELL_FILE" \
        "RUN_WORK_DIR=$(dirname "$SHELL_FILE")" \
        "LAST_PART_NOT_FLASH=${LAST_PART_NOT_FLASH}" \
        "SHELL_NEED_AUTOBOOT_ONCE=${SHELL_NEED_AUTOBOOT_ONCE}" \
        "SHELL_NEED_AUTOBOOT_ONCE_TEMP_DIR=${SHELL_NEED_AUTOBOOT_ONCE_TEMP_DIR}"; do
        _ota_run_cmd+="$(_sh_quote "$_ota_arg") "
    done
    systemd-run --unit=sophon-ota-update.service --collect bash -c "$_ota_run_cmd"
    if [[ "$?" != "0" ]]; then
        systemd-run --unit=sophon-ota-update.service bash -c "$_ota_run_cmd"
    fi
    systemctl status sophon-ota-update.service --no-page -l
    echo "[INFO] ota server started, check status use: \"systemctl status sophon-ota-update.service \
--no-page -l\""
    echo '[INFO] server log file: /dev/shm/ota_shell.sh.log'
    echo '[INFO] if ota success, file /dev/shm/ota_success_flag will be created'
    echo '[INFO] else if ota error, file /dev/shm/ota_error_flag will be created'
    echo '[INFO] please wait file /dev/shm/ota_success_flag or /dev/shm/ota_error_flag'
    echo "[WARRNING] ota server will resize last partition on emmc, if error, please check emmc \
partitions"
    echo '[WARRNING] ota server will stop docker server and all program on last partition'
    exit 0
fi

# 配置日志能力
LOGFILE="$(readlink -f "${BASH_SOURCE[0]}").log"
rm -f "${LOGFILE}"*
exec > >(tee -a "$LOGFILE") 2>&1

echo "[INFO] ota update tool, version: v1.5.9"

WORK_DIR=""
if [ ! -d "${RUN_WORK_DIR}/sdcard" ]; then
    echo "[INFO] cannot find sdcard, maybe in sdcard ..."
    md5file=$(find "${RUN_WORK_DIR}" -type f -name "*md5*")
    file_validate "${md5file}"
    file_validate "${RUN_WORK_DIR}/BOOT"
    file_validate "${RUN_WORK_DIR}/boot.scr"
    WORK_DIR=$(realpath "${RUN_WORK_DIR}")
else
    WORK_DIR="$RUN_WORK_DIR"/sdcard
fi
echo "[INFO] work dir: $WORK_DIR"
WORD_DIR_ROOTFS_RW_REPACK="${SHELL_NEED_AUTOBOOT_ONCE_TEMP_DIR}/ota_update_rootfs_rw_repack_temp"
echo "[INFO] work dir rootfs rw repack: $WORD_DIR_ROOTFS_RW_REPACK"
pushd "$WORK_DIR" || panic "cannot pushd $WORK_DIR, please check files healthy"

if [[ "$LAST_PART_NOT_FLASH" == "0" ]]; then
    LAST_PART_NOT_FLASH="0"
    echo "[INFO] LAST_PART_NOT_FLASH mode disable"
else
    LAST_PART_NOT_FLASH="1"
    echo "[INFO] LAST_PART_NOT_FLASH mode enable"
fi

if [[ "$SHELL_NEED_AUTOBOOT_ONCE" != "" ]]; then
    echo "[INFO] SHELL_NEED_AUTOBOOT_ONCE is $SHELL_NEED_AUTOBOOT_ONCE"
    file_validate "${SHELL_NEED_AUTOBOOT_ONCE}"
fi

# 记录系统信息
echo "-----------------------------------------------------------"
echo "$(date)" >>"$LOGFILE"
echo "Info:" >>"$LOGFILE"
bm_version >>"$LOGFILE"
bm_get_basic_info >>"$LOGFILE"
cat /factory/OEMconfig.ini >>"$LOGFILE"
lsblk -f >>"$LOGFILE"
df -h >>"$LOGFILE"
lsusb >>"$LOGFILE"
lspci >>"$LOGFILE"
top -n1 >>"$LOGFILE"

# 使用MD5文件进行刷机包校验
echo "[INFO] md5 check start"
md5file=$(find . -type f -name "*md5*")
file_validate "${md5file}"
md5sum -c "${md5file}" &>>"$LOGFILE" || panic "md5 check error!!!"
echo "[INFO] md5 check success"

ota_cleanup() {
    local rc=$1
    wall "[OTA INFO] clean ..."
    echo "[INFO] clean ..."
	if [[ "$LAST_PART_NOT_FLASH" == "1" ]]; then
        if [ -f "$WORK_DIR/gpt.gz.ota_update_bak" ]; then
            mv "$WORK_DIR/gpt.gz.ota_update_bak" "$WORK_DIR/gpt.gz"
        fi
    fi
    if [[ "$SHELL_NEED_AUTOBOOT_ONCE" != "" ]]; then
        if [[ -d "${WORD_DIR_ROOTFS_RW_REPACK}" ]]; then
            umount "${WORD_DIR_ROOTFS_RW_REPACK}/rootfs_rw_part_dir" 2>/dev/null
            if [[ "$(ls "$WORK_DIR"/rootfs_rw.*-of-*.gz.bak 2>/dev/null | wc -l)" != "0" ]]; then
                pushd "${WORK_DIR}"
                    rm -f rootfs_rw.*-of-*.gz
                    for f in rootfs_rw.*-of-*.gz.bak; do mv "$f" "${f%.bak}"; done
                popd
            fi
        fi
    fi
    mount -a
    exit "$rc"
}
trap 'ota_cleanup $?' EXIT
trap 'exit 1' SIGHUP SIGINT SIGQUIT SIGTERM

# An already armed entry can still address the staging area. Do not overwrite its package.
ota_check_pending_entry() {
    local entry=$1 rc
    if [[ -e "$entry" ]]; then
        if grep -aFq 'echo OTA update boot start' "$entry"; then
            panic "OTA entry already installed; staged package is still in use"
        else
            rc=$?
            [[ $rc == 1 ]] || panic "cannot inspect $entry"
        fi
        if [[ -e "$entry.otabak" ]]; then
            cmp -s -- "$entry" "$entry.otabak" || panic "existing backup differs from active entry: $entry.otabak"
        fi
    fi
}
OTA_BOOT_ENTRY=/boot/boot.scr.emmc
ota_check_pending_entry "$OTA_BOOT_ENTRY"

# 配置RW分区中的自动启动脚本
if [[ "$SHELL_NEED_AUTOBOOT_ONCE" != "" ]]; then
    echo "[INFO] configure rootfs_rw partition auto rootfs_rw once script start"
    if [[ "${WORD_DIR_ROOTFS_RW_REPACK}" == "" ]]; then
        panic "work dir rootfs rw repack not set"
    fi
    RANDOM_STR="$(openssl rand -hex 8)"
    umount "${WORD_DIR_ROOTFS_RW_REPACK}/rootfs_rw_part_dir" 2>/dev/null
    rm -rf "${WORD_DIR_ROOTFS_RW_REPACK}"
    mkdir -p "${WORD_DIR_ROOTFS_RW_REPACK}"
    # 需要RW分区X2大小的内存空间
    cp "${WORK_DIR}"/rootfs_rw.*-of-*.gz "${WORD_DIR_ROOTFS_RW_REPACK}/"
    pushd "${WORD_DIR_ROOTFS_RW_REPACK}/" >/dev/null
        echo "[INFO] dec rootfs_rw partition start"
        ls rootfs_rw.*-of-*.gz | sort -V | xargs cat | \
gunzip -c > rootfs_rw.part || panic "dec rootfs_rw partition error"
        mkdir rootfs_rw_part_dir
        mount rootfs_rw.part rootfs_rw_part_dir || panic "mount rootfs_rw partition error"
        mkdir -p rootfs_rw_part_dir/overlay/etc/systemd/system/
        mkdir -p rootfs_rw_part_dir/overlay/etc/systemd/system/multi-user.target.wants/
        mkdir -p rootfs_rw_part_dir/overlay/usr/sbin/
        echo "[Unit]
Description=autoboot after ota update, server id is ${RANDOM_STR}
After=network.target bmrt_setup.service bmrt_loadko.service

[Service]
Type=oneshot
ExecStart=/bin/bash -c /usr/sbin/ota_autoboot_once_${RANDOM_STR}.sh
ExecStartPost=/bin/systemctl disable ota_autoboot_once_${RANDOM_STR}.service

[Install]
WantedBy=multi-user.target" > \
rootfs_rw_part_dir/overlay/etc/systemd/system/ota_autoboot_once_${RANDOM_STR}.service
        cp "${SHELL_NEED_AUTOBOOT_ONCE}" rootfs_rw_part_dir/overlay/usr/sbin/ota_autoboot_once_${RANDOM_STR}.sh \
|| panic "copy ota_autoboot_once script error"
        chmod +x rootfs_rw_part_dir/overlay/usr/sbin/ota_autoboot_once_${RANDOM_STR}.sh
        pushd rootfs_rw_part_dir/overlay/etc/systemd/system/multi-user.target.wants/ >/dev/null
            ln -s ../ota_autoboot_once_${RANDOM_STR}.service ota_autoboot_once_${RANDOM_STR}.service
        popd
        echo "[INFO] creat ota_autoboot_once_${RANDOM_STR}.service success"
        sync
        umount rootfs_rw_part_dir || panic "umount rootfs_rw partition error"
        sync
        rm -rf rootfs_rw.*-of-*.gz
        rm -rf rootfs_rw_part_dir
        SECTOR_BYTES=512
        chunk_size=200704
        count=1
        offset=0
        part_name="rootfs_rw"
        size=$(du -b rootfs_rw.part | awk '{print $1}')
        size=$(expr \( ${size} + ${SECTOR_BYTES} - 1 \) / ${SECTOR_BYTES})
        function compute_round_quotient()
        {
            local total_size=$1
            local unit_size=$2
            [ ${unit_size} -gt 0 ] || panic "bad unit_size ${unit_size} in compute_round_quotient()"
            expr \( ${total_size} + ${unit_size} - 1 \) / ${unit_size}
        }
        limit=$(compute_round_quotient ${size} ${chunk_size})
        while true; do
            filename=${part_name}.${count}-of-${limit};
            if [ ${size} -lt ${chunk_size} ]; then
                chunk_size=${size}
            fi
            dd status=none if=rootfs_rw.part of="${filename}" bs=${SECTOR_BYTES} \
skip=${offset} count=${chunk_size} || panic "dd create part ${filename} from rootfs_rw.part error"
            pigz -v "$filename" || panic "gzip part ${filename} error"
            count=$(expr ${count} + 1)
            offset=$(expr ${offset} + ${chunk_size})
            echo "[INFO] create part ${filename} success, size: ${chunk_size} sectors, offset: ${offset} sectors"
            size=$(expr ${size} - ${chunk_size}) || break
        done
        rm -f rootfs_rw.part
        md5sum rootfs_rw.*-of-*.gz > rootfs_rw.md5
    popd >/dev/null
    pushd "${WORK_DIR}" >/dev/null
        ls rootfs_rw.*-of-*.gz | sort -V | xargs -I{} mv {} {}.bak
        cp "${WORD_DIR_ROOTFS_RW_REPACK}"/rootfs_rw.*-of-*.gz ./
    popd
fi

# 确定刷机包大小和刷机后占空空间
echo "[INFO] check update size check start"
set >>"$LOGFILE"
if [[ "$(find . -type f -name "partition*xml" | wc -l)" != "1" ]]; then
    panic "Unable to find one and only one partition.xml file."
fi
xmlfile=$(find . -type f -name "partition*xml")
file_validate "${xmlfile}"
# partition 表尺寸单位可能为 size_in_kb（bm1688 等）或 size_in_sectors（CV84X2，512B/扇区）。
# ota 内部统一按 KB 计算，故 sectors 值需 ÷2 折算为 KB（1 sector = 0.5KB）。
OTA_PARTITION_XML_KBDIV=1
if grep -q "size_in_sectors" "${xmlfile}"; then
    OTA_PARTITION_XML_KBDIV=2
fi
OTA_NEW_PACKAGE_GPT_PART_SIZE_KB=$(echo "$(cat ${xmlfile} | grep "<physical_partition " | awk -F'"' \
'{print $2}') / $OTA_PARTITION_XML_KBDIV" | bc)
OTA_NEW_ALL_PART_SIZE_KB=$(echo "$(cat ${xmlfile} | grep "<partition " | awk -F'"' '{print $4}' | \
paste -sd+ - | bc) / $OTA_PARTITION_XML_KBDIV" | bc)
OTA_NEW_LAST_PACK_NAME=$(cat ${xmlfile} | grep "<partition " | tail -n1 | awk -F'"' '{print $2}' | \
tr '[:upper:]' '[:lower:]')
OTA_EMMC_SIZE_KB=$(echo "$(lsblk -b | grep '^mmcblk0' | head -n1 | awk -F' ' '{print $4}') / 1024" \
| bc)
OTA_EMMC_SIZE_B=$(lsblk -b | grep '^mmcblk0' | head -n1 | awk -F' ' '{print $4}')
OTA_GPT_TEMP_FILE="/dev/shm/ota_gpt"
rm -f "${OTA_GPT_TEMP_FILE}"
gzip -cd gpt.gz >"${OTA_GPT_TEMP_FILE}"
OTA_GPT_TEMP_DISK_FILE="${OTA_GPT_TEMP_FILE}.disk"
rm -f "${OTA_GPT_TEMP_DISK_FILE}"
dd if="${OTA_GPT_TEMP_FILE}" of="${OTA_GPT_TEMP_DISK_FILE}" || panic "dd write ota info to file \
${OTA_GPT_TEMP_DISK_FILE} error"
dd if=/dev/null of="${OTA_GPT_TEMP_DISK_FILE}" bs=1 count=1 seek=${OTA_EMMC_SIZE_B} || panic "dd \
sparse file ${OTA_GPT_TEMP_DISK_FILE} error"
gdisk -l "${OTA_GPT_TEMP_DISK_FILE}" 2>&1 >>"$LOGFILE"
# 获取emmc扇区大小
OTA_NEW_SECTOR_SIZE=$(gdisk -l "${OTA_GPT_TEMP_DISK_FILE}" 2>&1 | grep "ector size" | awk -F' ' \
'{print $4}' | awk -F'/' '{print $1}')
if [[ "$EMMC_SECTOR_B" != "$OTA_NEW_SECTOR_SIZE" ]]; then
    panic "get emmc sector size [$OTA_NEW_SECTOR_SIZE] not is default size [$EMMC_SECTOR_B], please \
check emmc and gdisk tool"
fi
OTA_NEW_GPT_END_SECTOR=$(gdisk -l "${OTA_GPT_TEMP_DISK_FILE}" 2>&1 | tail -n1 | awk -F' ' '{print \
$3}')
OTA_NEW_GPT_END_PART_START=$(gdisk -l "${OTA_GPT_TEMP_DISK_FILE}" 2>&1 | tail -n1 | awk -F' ' '{print \
$2}')
OTA_NEW_GPT_END_SIZE_KB=$(echo "$OTA_NEW_SECTOR_SIZE * $OTA_NEW_GPT_END_SECTOR / 1024" | bc)
OTA_NEW_MAX_SIZE_KB=0
# 获取需要写入的范围
OTA_NEW_ALL_WRITE_OFFSET=0
EMMC_SECTOR_B=512
mapfile -t lines < <(grep "^mmc write" -a *.scr)
for line in "${lines[@]}"; do
    new_offset=0
    address="$(echo "$line" | awk -F' ' '{print $(NF-1)}')"
    size="$(echo "$line" | awk -F' ' '{print $(NF)}')"
    address=$(($address))
    size=$(($size))
    new_offset=$(echo "($address + $size) * $EMMC_SECTOR_B / 1024" | bc)
    if [ $OTA_NEW_ALL_WRITE_OFFSET -lt $new_offset ]; then
        OTA_NEW_ALL_WRITE_OFFSET=$new_offset
    fi
done
echo "[INFO] write all max offset: $OTA_NEW_ALL_WRITE_OFFSET KB"
if [ $OTA_NEW_MAX_SIZE_KB -lt $OTA_NEW_PACKAGE_GPT_PART_SIZE_KB ]; then
    OTA_NEW_MAX_SIZE_KB=$OTA_NEW_PACKAGE_GPT_PART_SIZE_KB
fi
if [ $OTA_NEW_MAX_SIZE_KB -lt $OTA_NEW_ALL_PART_SIZE_KB ]; then
    OTA_NEW_MAX_SIZE_KB=$OTA_NEW_ALL_PART_SIZE_KB
fi
if [ $OTA_NEW_MAX_SIZE_KB -lt $OTA_NEW_GPT_END_SIZE_KB ]; then
    OTA_NEW_MAX_SIZE_KB=$OTA_NEW_GPT_END_SIZE_KB
fi
if [ $OTA_NEW_MAX_SIZE_KB -lt $OTA_NEW_ALL_WRITE_OFFSET ]; then
    OTA_NEW_MAX_SIZE_KB=$OTA_NEW_ALL_WRITE_OFFSET
fi
OTA_PACK_SIZE_KB=$(ls -l --block-size=K | awk -F' ' '{print $5}' | tr -d 'K' | sed '/^$/d' | paste \
-sd+ - | bc)
# 如果需要保留最后一个分区，则判断新旧分区表最后一个分区的起始点是否相同
if [[ "$LAST_PART_NOT_FLASH" == "1" ]]; then
    OTA_OLD_GPT_END_PART_START=$(gdisk -l /dev/mmcblk0 2>&1 | tail -n 1 | awk '{print $2}')
    if [[ "$OTA_OLD_GPT_END_PART_START" != "$OTA_NEW_GPT_END_PART_START" ]] || [[ \
"$OTA_NEW_GPT_END_PART_START" == "" ]]; then
        panic "LAST_PART_NOT_FLASH mode, check last part start [$OTA_NEW_GPT_END_PART_START] != \
[$OTA_OLD_GPT_END_PART_START]"
    fi
    echo "[INFO] LAST_PART_NOT_FLASH mode, check last part start [$OTA_NEW_GPT_END_PART_START] = \
[$OTA_OLD_GPT_END_PART_START]"
fi
# 保留最后一个分区的情况下，最后分区的刷机包不计大小
if [[ "$LAST_PART_NOT_FLASH" == "1" ]]; then
    OTA_PACK_SIZE_KB=$(ls -l --block-size=K | grep -v "${OTA_NEW_LAST_PACK_NAME}." | awk -F' ' \
'{print $5}' | tr -d 'K' | sed '/^$/d' | paste -sd+ - | bc)
fi
OTA_NEED_SIZE_KB=$OTA_NEW_MAX_SIZE_KB
echo "[INFO] update need size: $OTA_NEED_SIZE_KB KB"
echo "[INFO] emmc size: $OTA_EMMC_SIZE_KB KB"
if [ $OTA_EMMC_SIZE_KB -le $OTA_NEED_SIZE_KB ]; then
    panic "check update size error!!!"
fi
# 判断最后一个分区是否已经扩容
OTA_EMMC_PART_SIZE=$(lsblk -b /dev/mmcblk0 | grep -v "^mmcblk0" | grep "mmcblk0" | awk -F' ' \
'{print $4}' | paste -sd+ - | bc)
OTA_EMMC_PART_SIZE=$(($OTA_EMMC_PART_SIZE + $OTA_EMMC_PART_SIZE / 10))
if [ $OTA_EMMC_SIZE_KB -gt $OTA_EMMC_PART_SIZE ]; then
    panic "check update size error, all partitions less than 90% of the emmc space!!!"
fi
echo "[INFO] check update size check success"

# 判断fip是否和芯片相配合
file_validate "boot.cmd"
file_validate "boot_emmc.cmd"
OTA_PACK_READ_FILE_CMD="load"
if [[ "$(grep -a '^tftp' boot.cmd | wc -l)" != "0" ]]; then
    OTA_PACK_READ_FILE_CMD="tftp"
elif [[ "$(grep -a '^cvi_utask' boot.cmd | wc -l)" != "0" ]]; then
    OTA_PACK_READ_FILE_CMD="cvi_utask"
elif [[ "$(grep -a '^load' boot.cmd | wc -l)" != "0" ]]; then
    OTA_PACK_READ_FILE_CMD="load"
else
    panic "cannot get update pack type"
fi
OTA_EMMC_UPDATE_CMD_FILE=$(grep -a "^${OTA_PACK_READ_FILE_CMD}" boot_emmc.cmd | \
grep boot_emmc | awk -F' ' '{print $NF}' | awk -F'/' '{print $NF}')
OTA_FIP_UPDATE_CMD_FILE=$(grep -a "^${OTA_PACK_READ_FILE_CMD}" boot.cmd | \
head -n1 | awk -F' ' '{print $NF}' | awk -F'/' '{print $NF}')
# 分区刷机段完整性校验（2026-08-28 OTA 死循环事故）：
# 残缺包（构建时 mcopy 失败、分区 .gz 镜像缺失）的 boot_emmc.cmd 只剩 gpt 段，
# 后续流程会静默生成仅含 fip+gpt 的刷机脚本，刷完无收尾（不恢复 /boot/boot.scr.emmc）
# → 设备陷入 OTA 循环。这里在预检阶段拦截：
# ① 每个 boot_emmc-*.cmd 引用的分区镜像 .gz 必须存在且非空；
# ② boot_emmc.cmd 至少要含 4 个分区刷机段（gpt+boot+rootfs+data 是最小可用集）。
if [[ -z "${OTA_EMMC_UPDATE_CMD_FILE// /}" ]]; then
    panic "boot_emmc.cmd has no boot_emmc-*.cmd partition sections, package looks incomplete"
fi
OTA_EMMC_SECTION_COUNT=0
for _sec in ${OTA_EMMC_UPDATE_CMD_FILE}; do
    [[ -z "$_sec" ]] && continue
    file_validate "${_sec}"
    OTA_EMMC_SECTION_COUNT=$((OTA_EMMC_SECTION_COUNT + 1))
    # 校验该段引用的每个分区镜像文件（.scr 是 mkimage 二进制，load 行可直接 grep -a）
    for _img in $(grep -a "^${OTA_PACK_READ_FILE_CMD} " "${_sec}" | awk -F' ' '{print $NF}' \
| awk -F'/' '{print $NF}'); do
        [[ -z "$_img" ]] && continue
        [[ "$_img" == *.cmd || "$_img" == *.scr ]] && continue
        if [[ ! -s "$_img" ]]; then
            panic "partition image $_img (referenced by ${_sec}) is missing or empty, \
package looks incomplete (broken build?)"
        fi
    done
done
unset _sec _img
if [[ "$OTA_EMMC_SECTION_COUNT" -lt 4 ]]; then
    panic "boot_emmc.cmd only has ${OTA_EMMC_SECTION_COUNT} partition section(s), \
expect at least 4 (gpt/boot/rootfs/data), package looks incomplete"
fi
echo "[INFO] boot_emmc.cmd partition sections: ${OTA_EMMC_SECTION_COUNT}, images all present"
file_validate "${OTA_FIP_UPDATE_CMD_FILE}"
OTA_FIP_FILE=$(grep -a "^${OTA_PACK_READ_FILE_CMD}" "$OTA_FIP_UPDATE_CMD_FILE" | \
awk -F' ' '{print $NF}' | awk -F'/' '{print $NF}')
if [[ "$OTA_FIP_UPDATE_CMD_FILE" == "" ]]; then
    panic "cannot find fip update cmd file"
fi
if [[ "$OTA_FIP_FILE" == "" ]]; then
    panic "cannot find fip file"
fi
echo "[INFO] Check fip file and chip type start"
if [[ "${CPU_MODEL}" == "bm1684x" ]] || [[ "${CPU_MODEL}" == "bm1684" ]]; then
    if [[ "$(grep -ra ${CPU_MODEL}- "${OTA_FIP_FILE}" | wc -l)" == "0" ]]; then
        panic "chip is ${CPU_MODEL}, but fip file not have info about it"
    fi
elif [[ "${CPU_MODEL}" == "bm1688" ]] || [[ "${CPU_MODEL}" == "cv186ah" ]] \
|| [[ "${CPU_MODEL}" == "cv84x6" ]]; then
    if [[ "$(grep -ra CVBL01 "${OTA_FIP_FILE}" | wc -l)" == "0" ]] || \
[[ "$(grep -ra CVLD02 "${OTA_FIP_FILE}" | wc -l)" == "0" ]]; then
        panic "chip is ${CPU_MODEL}, but fip file not have info about it"
    fi
fi
echo "[INFO] Check fip file and chip type success"

# Parse the commands that the OTA generator consumes before touching the last filesystem.
# Offsets and lengths in mmc/unzip command arguments are hexadecimal in U-Boot.
ota_hex='^(0[xX])?[[:xdigit:]]+$'
ota_zero='^(0[xX])?0+$'
OTA_FIP_FLASH_OFFSET=()
OTA_FIP_FLASH_SIZE=()
case "$CPU_MODEL" in
    bm1684|bm1684x)
        # The packager can put sf update in both arms of an inline chip_type test.
        spi_start='(^|;)[[:blank:]]*((then|else)[[:blank:]]+)?'
        spi_arg='[[:blank:]]+[^;[:space:]]+'
        grep -aEq "${spi_start}sf[[:blank:]]+update(${spi_arg}){3}[[:blank:]]*(;|$)" \
            "$OTA_FIP_UPDATE_CMD_FILE" || panic "missing SPI update in $OTA_FIP_UPDATE_CMD_FILE"
        ;;
    *)
        while read -r _ _ addr offset size extra; do
            [[ -n "$addr" && -z "$extra" && $offset =~ $ota_hex && $size =~ $ota_hex && ! $size =~ $ota_zero ]] ||
                panic "invalid boot0 write in $OTA_FIP_UPDATE_CMD_FILE"
            OTA_FIP_FLASH_OFFSET+=("$offset")
            OTA_FIP_FLASH_SIZE+=("$size")
        done < <(grep -aE '^mmc[[:space:]]+write([[:space:]]|$)' "$OTA_FIP_UPDATE_CMD_FILE")
        (( ${#OTA_FIP_FLASH_OFFSET[@]} )) || panic "missing boot0 write in $OTA_FIP_UPDATE_CMD_FILE"
        ;;
esac

declare -A OTA_EMMC_FLASH_OFFSET OTA_EMMC_FLASH_SIZE OTA_EMMC_FLASH_UNZIP_SIZE
OTA_EMMC_FILES=()
for section in $OTA_EMMC_UPDATE_CMD_FILE; do
    if [[ $LAST_PART_NOT_FLASH == 1 && ${section%.*} == *"$OTA_NEW_LAST_PACK_NAME"* ]]; then
        echo "[INFO] preserving last partition: $section"
        continue
    fi
    filename=
    before=${#OTA_EMMC_FILES[@]}
    while read -r -a fields; do
        case "${fields[0]}" in
            "$OTA_PACK_READ_FILE_CMD")
                [[ -z "$filename" ]] || panic "missing write for $filename in $section"
                filename=${fields[-1]##*/}
                [[ $filename =~ ^[[:alnum:]_.+-]+$ && -s "$filename" && -z "${OTA_EMMC_FLASH_SIZE[$filename]:-}" ]] ||
                    panic "missing, invalid or repeated image $filename in $section"
                ;;
            unzip)
                size=${fields[3]:-}
                [[ -n "$filename" && ${#fields[@]} == 4 && $size =~ $ota_hex && ! $size =~ $ota_zero &&
                    -z "${OTA_EMMC_FLASH_UNZIP_SIZE[$filename]:-}" ]] || panic "invalid unzip in $section"
                OTA_EMMC_FLASH_UNZIP_SIZE["$filename"]=$size
                ;;
            mmc)
                offset=${fields[3]:-}
                size=${fields[4]:-}
                [[ -n "$filename" && -n "${OTA_EMMC_FLASH_UNZIP_SIZE[$filename]:-}" &&
                    ${#fields[@]} == 5 && $offset =~ $ota_hex && $size =~ $ota_hex && ! $size =~ $ota_zero ]] ||
                    panic "invalid image write in $section"
                OTA_EMMC_FLASH_OFFSET["$filename"]=$offset
                OTA_EMMC_FLASH_SIZE["$filename"]=$size
                OTA_EMMC_FILES+=("$filename")
                filename=
                ;;
        esac
    done < <(grep -aE "^($OTA_PACK_READ_FILE_CMD|unzip|mmc[[:space:]]+write)([[:space:]]|$)" "$section")
    [[ -z "$filename" && ${#OTA_EMMC_FILES[@]} -gt $before ]] || panic "incomplete partition section $section"
done
(( ${#OTA_EMMC_FILES[@]} )) || panic "empty partition write plan"

# 缩小最后一个分区，空出刷机包大小的空间
echo "[INFO] resize last part to write update pack start"
set >>"$LOGFILE"
OTA_LAST_DEVICE=/dev/$(lsblk -l -o NAME /dev/mmcblk0 | tail -n1)
OTA_LAST_DEVICE_MOUNT_POINT=$(df | grep "${OTA_LAST_DEVICE}" | awk -F' ' '{print $6}')
OTA_LAST_DEVICE_SIZE_KB=$(echo "$(lsblk -b "${OTA_LAST_DEVICE}" | tail -n1 | awk -F' ' '{print $4}') \
/ 1024" | bc)
OTA_PACK_NUM=$(ls -l ./ | wc -l)
# 最后一个分区后预留100MB空间，并且每一个包开始都是一个扇区对齐
## 100MB空间=末尾20MB预留不写入+80MB写入升级脚本
OTA_LAST_DEVICE_NEW_SIZE_KB=$(echo "$OTA_LAST_DEVICE_SIZE_KB - $OTA_PACK_SIZE_KB - ($OTA_PACK_NUM) \
- (10 * 1024) - (100 * 1024)" | bc)
OTA_PACK_WRITE_START_SECTOR=$(echo "($OTA_EMMC_SIZE_KB - $OTA_PACK_SIZE_KB - ($OTA_PACK_NUM) - (100 \
* 1024)) * (1024 / $EMMC_SECTOR_B)" | bc)
echo "[INFO] last device $OTA_LAST_DEVICE need resize $OTA_LAST_DEVICE_SIZE_KB KB -> \
$OTA_LAST_DEVICE_NEW_SIZE_KB KB"
cd /
echo "[INFO] kill process of ${OTA_LAST_DEVICE_MOUNT_POINT} start"
systemctl stop docker
echo "[INFO] fuser find need kill: "
fuser -mk "${OTA_LAST_DEVICE}"
fuser -mk "${OTA_LAST_DEVICE}"
fuser -mk "${OTA_LAST_DEVICE}"
fuser -mk "${OTA_LAST_DEVICE}"
fuser -mk "${OTA_LAST_DEVICE}"
echo "[INFO] kill process of ${OTA_LAST_DEVICE_MOUNT_POINT} success"
for i in {1..50}; do
    fuser -mk "${OTA_LAST_DEVICE}"
    umount -f "${OTA_LAST_DEVICE}"
    df | grep "${OTA_LAST_DEVICE}"
done
if [[ "$(df | grep "${OTA_LAST_DEVICE}" | wc -l)" != "0" ]]; then
    panic "umount ${OTA_LAST_DEVICE} error!!!"
fi
# 把最后一个分区的文件系统腾出一段尾部空间，供刷机包写入。
#
# ext4 走 e2fsck + resize2fs 缩容。
# f2fs 只能离线缩容（resize.f2fs 启动会先做未挂载检查），此处已经 umount，加上 -s 即可。
# 两种模式都**先试缩容**：缩容成功就已经腾出尾部空间，而且不像重建那样要求刷机包不在最后一个
# 分区上；只有缩容做不到（旧数据装不下目标尺寸）才退回：保留数据（LAST_PART_NOT_FLASH=1）直接
# panic，全量刷机（=0）按目标尺寸重建一个空 f2fs —— 重建会抹掉分区上的一切，走那条路之前必须
# 先确认刷机包不在这块分区上。
# 坑：resize.f2fs 在"目标装不下数据"时**静默不动且退出码仍为 0**，所以要回读超级块核对
# block_count，核对不过一律按"没缩容"处理，不能带着没缩容的分区继续往下写包。
#
# 读 f2fs 超级块里的一个整数字段：f2fs_sb_field <绝对偏移> <字节数> <设备>。
# 超级块起始偏移 1024，字段均为小端。
f2fs_sb_field() {
    local v
    v=$(od -A n -j "$1" -N "$2" -t u1 "$3" 2>/dev/null | \
        awk '{ for (i = 1; i <= NF; i++) v += $i * 256 ^ (i - 1); printf "%d", v }')
    [[ -n "${v}" ]] || return 1
    printf '%s' "${v}"
}
# 与打包链 bm_make_package_sectors.sh 的 F2FS_MKFS_FEATURES 保持一致：设备上重建出来的 f2fs
# 必须和镜像里的一样带生产级特性（掉电能否检出撕裂的 inode/超级块、孤立即 inode 的去处），
# 否则全量刷机后 /data 的特性就比打包出来的镜像退化了。
OTA_F2FS_MKFS_FEATURES="extra_attr,inode_checksum,sb_checksum,lost_found,inode_crtime"
OTA_LAST_DEVICE_FSTYPE=$(blkid -o value -s TYPE "${OTA_LAST_DEVICE}" 2>/dev/null)
echo "[INFO] last device ${OTA_LAST_DEVICE} fstype: ${OTA_LAST_DEVICE_FSTYPE:-unknown}"
OTA_LAST_RESIZE_RC=0
case "${OTA_LAST_DEVICE_FSTYPE}" in
    ext2|ext3|ext4)
        e2fsck -yf "${OTA_LAST_DEVICE}"
        resize2fs -f "${OTA_LAST_DEVICE}" ${OTA_LAST_DEVICE_NEW_SIZE_KB}K
        OTA_LAST_RESIZE_RC=$?
        ;;
    f2fs)
        OTA_LAST_DEVICE_NEW_SIZE_SECTORS=$(echo "${OTA_LAST_DEVICE_NEW_SIZE_KB} * 1024 / \
${EMMC_SECTOR_B}" | bc)
        # 优先 /usr/local/sbin：rootfs 里 1.16.0 的 f2fs 工具装在那儿（-s 是 1.16 才有的），
        # 而 /usr/sbin 下可能是不带 -s 的发行版自带版本。
        OTA_RESIZE_F2FS=/usr/local/sbin/resize.f2fs
        [[ -x "${OTA_RESIZE_F2FS}" ]] || OTA_RESIZE_F2FS=$(command -v resize.f2fs 2>/dev/null \
|| true)
        OTA_F2FS_SHRUNK=0
        OTA_F2FS_SHRINK_RC=-1
        if [[ -n "${OTA_RESIZE_F2FS}" && -x "${OTA_RESIZE_F2FS}" ]]; then
            echo "[INFO] shrink f2fs last partition ${OTA_LAST_DEVICE} -> \
${OTA_LAST_DEVICE_NEW_SIZE_KB}K (${OTA_LAST_DEVICE_NEW_SIZE_SECTORS} sectors) by ${OTA_RESIZE_F2FS}"
            "${OTA_RESIZE_F2FS}" -s -t "${OTA_LAST_DEVICE_NEW_SIZE_SECTORS}" "${OTA_LAST_DEVICE}"
            OTA_F2FS_SHRINK_RC=$?
            # 超级块内：log_blocksize 在 0x10（偏移 1040）、block_count 在 0x24（偏移 1060），
            # block_count 的单位是块。
            OTA_F2FS_LOG_BLOCKSIZE=$(f2fs_sb_field 1040 4 "${OTA_LAST_DEVICE}") || \
panic "cannot read f2fs superblock from ${OTA_LAST_DEVICE}"
            OTA_F2FS_BLOCK_COUNT=$(f2fs_sb_field 1060 8 "${OTA_LAST_DEVICE}") || \
panic "cannot read f2fs superblock from ${OTA_LAST_DEVICE}"
            OTA_F2FS_BLOCK_COUNT_MAX=$(echo "${OTA_LAST_DEVICE_NEW_SIZE_KB} * 1024 / \
(2 ^ ${OTA_F2FS_LOG_BLOCKSIZE})" | bc)
            echo "[INFO] f2fs block_count after shrink: ${OTA_F2FS_BLOCK_COUNT} (must be <= \
${OTA_F2FS_BLOCK_COUNT_MAX}, resize rc=${OTA_F2FS_SHRINK_RC})"
            if [[ "${OTA_F2FS_SHRINK_RC}" == "0" && \
                  "${OTA_F2FS_BLOCK_COUNT}" -le "${OTA_F2FS_BLOCK_COUNT_MAX}" ]]; then
                OTA_F2FS_SHRUNK=1
            fi
        else
            echo "[WARN] resize.f2fs not found, cannot shrink ${OTA_LAST_DEVICE} offline"
        fi
        if [[ "${OTA_F2FS_SHRUNK}" != "1" ]]; then
            if [[ "${LAST_PART_NOT_FLASH}" == "1" ]]; then
                panic "f2fs ${OTA_LAST_DEVICE} was not shrunk to ${OTA_LAST_DEVICE_NEW_SIZE_KB}K: \
resize.f2fs -s -t ${OTA_LAST_DEVICE_NEW_SIZE_SECTORS} on ${OTA_LAST_DEVICE} failed \
(rc=${OTA_F2FS_SHRINK_RC}, block_count=${OTA_F2FS_BLOCK_COUNT:-?} must be <= \
${OTA_F2FS_BLOCK_COUNT_MAX:-?}); the data on it does not fit the target size, or resize.f2fs does \
not support -s (needs f2fs-tools >= 1.16)"
            fi
            # 缩容做不到，只能重建 —— 重建会抹掉该分区上的一切，包括刷机包自己，所以先确认包不在
            # 最后一个分区上。缩容路径（保留数据）没有这个限制。
            OTA_WORK_DEV=$(df -P "${WORK_DIR}" 2>/dev/null | tail -1 | awk '{print $1}')
            if [[ "${OTA_WORK_DEV}" == "${OTA_LAST_DEVICE}" ]]; then
                panic "the update pack is on ${OTA_LAST_DEVICE} (${WORK_DIR}), but its f2fs \
filesystem could not be shrunk and has to be recreated, which would erase the pack itself; \
extract the pack onto another partition (e.g. /var/tmp) and run again"
            fi
            OTA_MKFS_F2FS=/usr/local/sbin/mkfs.f2fs
            [[ -x "${OTA_MKFS_F2FS}" ]] || OTA_MKFS_F2FS=$(command -v mkfs.f2fs 2>/dev/null || true)
            [[ -n "${OTA_MKFS_F2FS}" && -x "${OTA_MKFS_F2FS}" ]] || panic "last partition \
${OTA_LAST_DEVICE} is f2fs but mkfs.f2fs not found"
            echo "[INFO] full flash onto f2fs last partition (pack on ${OTA_WORK_DEV}), recreate \
it at ${OTA_LAST_DEVICE_NEW_SIZE_KB}K by ${OTA_MKFS_F2FS}"
            "${OTA_MKFS_F2FS}" -O "${OTA_F2FS_MKFS_FEATURES}" -f "${OTA_LAST_DEVICE}" \
                "${OTA_LAST_DEVICE_NEW_SIZE_SECTORS}"
            OTA_LAST_RESIZE_RC=$?
        fi
        ;;
    *)
        panic "cannot determine filesystem type of last partition ${OTA_LAST_DEVICE} (got \
'${OTA_LAST_DEVICE_FSTYPE}')"
        ;;
esac
if [[ "${OTA_LAST_RESIZE_RC}" != "0" ]]; then
    panic "resize ${OTA_LAST_DEVICE} -> ${OTA_LAST_DEVICE_NEW_SIZE_KB}K failed, please check if your \
eMMC partition is healthy"
fi
mount -a
cd "$WORK_DIR"
if [[ "$?" != "0" ]]; then
    panic "cannot cd $WORK_DIR, please check files healthy"
fi
echo "[INFO] resize last part to write update pack success"

# 保留最后一个分区的情况下，拷贝当前emmc分区表最后一个分区的配置到新的
# 分区表文件中
if [[ "$LAST_PART_NOT_FLASH" == "1" ]]; then
    echo "[INFO] LAST_PART_NOT_FLASH mode, need change gpt info"
    sgdisk -e "${OTA_GPT_TEMP_DISK_FILE}" || panic "sgdisk change file ${OTA_GPT_TEMP_DISK_FILE} \
error"
    OTA_GPT_PART_NUM=$(fdisk -l "${OTA_GPT_TEMP_DISK_FILE}" 2>&1 | grep "^${OTA_GPT_TEMP_DISK_FILE}" \
| wc -l)
    OTA_OLD_GPT_END_PART_END=$(($OTA_OLD_GPT_END_PART_START + $OTA_LAST_DEVICE_NEW_SIZE_KB * 1024 / \
$EMMC_SECTOR_B))
    echo -e \
"d\n${OTA_GPT_PART_NUM}\nn\n${OTA_GPT_PART_NUM}\n${OTA_OLD_GPT_END_PART_START}\n${OTA_OLD_GPT_END_PA\
RT_END}\n0700\nw\nY\n" | gdisk "${OTA_GPT_TEMP_DISK_FILE}"
    gdisk -l "${OTA_GPT_TEMP_DISK_FILE}"
    dd if="${OTA_GPT_TEMP_DISK_FILE}" of="${OTA_GPT_TEMP_FILE}" bs=1 count=17408 || panic "dd sparse \
file new info ${OTA_GPT_TEMP_DISK_FILE} to gpt file ${OTA_GPT_TEMP_FILE} error"
    mv gpt.gz gpt.gz.ota_update_bak
    gzip -c "${OTA_GPT_TEMP_FILE}" >gpt.gz || panic "gzip file ${OTA_GPT_TEMP_FILE} to gpt.gz error"
    sync
fi

# The preservation path may have recompressed gpt.gz. Size the staging records now.
OTA_FIP_WRITE_OFFSET=$(printf '0x%X' "$OTA_PACK_WRITE_START_SECTOR")
OTA_FIP_WRITE_SIZE=$(printf '0x%X' "$(( $(stat -c %s "$OTA_FIP_FILE") / EMMC_SECTOR_B + 1 ))")
OTA_UPDATE_PACK_WRITE_OFFSET=$(( OTA_FIP_WRITE_OFFSET + OTA_FIP_WRITE_SIZE ))
declare -A OTA_EMMC_WRITE_OFFSET OTA_EMMC_WRITE_SIZE
for filename in "${OTA_EMMC_FILES[@]}"; do
    size=$(( $(stat -c %s "$filename") / EMMC_SECTOR_B + 1 ))
    OTA_EMMC_WRITE_OFFSET["$filename"]=$(printf '0x%X' "$OTA_UPDATE_PACK_WRITE_OFFSET")
    OTA_EMMC_WRITE_SIZE["$filename"]=$(printf '0x%X' "$size")
    OTA_UPDATE_PACK_WRITE_OFFSET=$(( OTA_UPDATE_PACK_WRITE_OFFSET + size ))
done

# 生成刷机文件
OTA_UPDATE_SCRIPT_FILE=$LOGFILE.update.cmd
OTA_UPDATE_BOOT_SCRIPT_FILE=$LOGFILE.boot.cmd

# A failed step latches its code. Every later operation in this stage, including
# its checkpoint, is conditional on that latch. The next stage needs the new flag.
ota_step() {
    local code=$1 command=$2
    echo 'if test "$LED_OTA_ERROR_FLAG" = 0; then'
    case "$command" in
        "sf update "*|"mmc write "*) echo '    setenv ota_write_issued 1' ;;
    esac
    cat <<EOF
    if $command; then true; else setenv LED_OTA_ERROR_FLAG $code; fi
fi
EOF
}

ota_finish_stage() {
    echo 'if test "$LED_OTA_ERROR_FLAG" = 0; then'
    echo 'run led_ota_flash_run_flash; run ota_advance'
    if [[ -n "${1:-}" ]]; then
        echo "if test \"\$LED_OTA_ERROR_FLAG\" = 0; then bm_savelog mmc 0:1 $1; fi"
    fi
    echo 'fi'
    echo 'fi'
}

{
    cat <<'UBOOT'
i2c dev 1; i2c mw 0x69 1 0
run led_ota_flash_run
echo OTA UPDATE START flag=$OTA_UPDATE_FLAG
setenv ota_advance 'setenv ota_prev "$OTA_UPDATE_FLAG"; setenv OTA_UPDATE_FLAG ${OTA_UPDATE_FLAG}.; if test "$UBOOT_ENV_SUPPORT_OTA_ENABLE" = 1; then if saveenv; then true; else setenv OTA_UPDATE_FLAG "$ota_prev"; setenv LED_OTA_ERROR_FLAG 8; fi; fi'
if test "$OTA_UPDATE_FLAG" = .; then
UBOOT
    echo "echo Program $OTA_FIP_FILE start"
    if [[ "$CPU_MODEL" != bm1684 && "$CPU_MODEL" != bm1684x ]]; then
        echo 'if cmp.b 0x05207f82 0x05207f83 1; then true; else setenv consoledev ttyS2; fi'
    fi
    ota_step 7 'run ota_user'
    echo "setenv ota_read_cmd 'mmc read \${ramdisk_addr_r} $OTA_FIP_WRITE_OFFSET $OTA_FIP_WRITE_SIZE'"
    echo 'setenv ota_read_code 7'
    ota_step 7 'run ota_try_read'
    if [[ "$CPU_MODEL" == bm1684 || "$CPU_MODEL" == bm1684x ]]; then
        ota_step 3 'sf probe'
        ota_step 8 'run ota_arm_fip'
        if [[ " ${OTA_EMMC_FILES[*]} " == *"system."* ]]; then
            ota_step 3 'sf update ${ramdisk_addr_r} 0x0 0x120000'
        else
            echo 'if test "$chip_type" = bm1684; then setenv ota_spi_addr "$ramdisk_addr_b"; else setenv ota_spi_addr "$ramdisk_addr_r"; fi'
            ota_step 3 'sf update $ota_spi_addr 0x0 0x200000'
            ota_step 3 'sf update $ota_spi_addr 0x200000 0x200000'
        fi
    else
        ota_step 8 'run ota_arm_fip'
        ota_step 3 'run ota_boot0'
        for i in "${!OTA_FIP_FLASH_OFFSET[@]}"; do
            ota_step 3 "mmc write \${ramdisk_addr_r} ${OTA_FIP_FLASH_OFFSET[i]} ${OTA_FIP_FLASH_SIZE[i]}"
        done
        ota_step 3 'run ota_user'
    fi
    ota_step 8 'setenv ota_fip_pending 0'
    ota_finish_stage
    flag=..
    for i in "${!OTA_EMMC_FILES[@]}"; do
        filename=${OTA_EMMC_FILES[i]}
        echo "if test \"\$OTA_UPDATE_FLAG\" = $flag; then"
        echo "echo Program $filename start"
        ota_step 4 'run ota_user'
        ota_step 4 "mmc read \${ramdisk_addr_r} ${OTA_EMMC_WRITE_OFFSET[$filename]} ${OTA_EMMC_WRITE_SIZE[$filename]}"
        ota_step 5 "unzip \${ramdisk_addr_r} \${unzip_addr} ${OTA_EMMC_FLASH_UNZIP_SIZE[$filename]}"
        ota_step 6 "mmc write \${unzip_addr} ${OTA_EMMC_FLASH_OFFSET[$filename]} ${OTA_EMMC_FLASH_SIZE[$filename]}"
        if (( i % 10 == 0 )); then
            ota_finish_stage "ota_update_$((i / 10)).log"
        else
            ota_finish_stage
        fi
        flag+=.
    done

    # A stale/out-of-range flag must not fall through to the success indication.
    ota_step 8 "test \"\$OTA_UPDATE_FLAG\" = $flag"
    echo 'if test "$LED_OTA_ERROR_FLAG" = 0; then'
    cat <<EOF
if test "\$UBOOT_ENV_SUPPORT_OTA_ENABLE" = 1; then
    setenv ota_restore_cmd 'if test -n "\$bootcmd_otabak"; then setenv bootcmd "\$bootcmd_otabak"; else false; fi'
    setenv ota_clear_flag 'setenv OTA_UPDATE_FLAG'
    setenv ota_save 'saveenv'
    if run ota_restore_cmd ota_clear_flag ota_save; then true; else
        setenv bootcmd "\$ota_bootcmd"
        setenv OTA_UPDATE_FLAG $flag
        setenv LED_OTA_ERROR_FLAG 8
    fi
fi
if test "\$LED_OTA_ERROR_FLAG" = 0; then echo OTA UPDATE DONE; run led_ota_flash_ok; reset; fi
fi
EOF
} >"$OTA_UPDATE_SCRIPT_FILE"

mkimage -A arm64 -O linux -T script -C none -a 0 -e 0 -n "boot.scr" -d "$OTA_UPDATE_SCRIPT_FILE" \
    "$OTA_UPDATE_SCRIPT_FILE.scr" || panic "mkimage update script failed"
OTA_UPDATE_SCRIPT_FILE_OFFSET=$OTA_UPDATE_PACK_WRITE_OFFSET
OTA_UPDATE_SCRIPT_FILE_SIZE=$(( $(stat -c %s "$OTA_UPDATE_SCRIPT_FILE.scr") / EMMC_SECTOR_B + 1 ))

# Join clauses into one quoted environment command for the legacy hush parser.
ota_env() {
    local name=$1
    shift
    printf "setenv %s '%s'\n" "$name" "$*"
}

# 生成刷机启动文件
{
    echo "$otaenvsetup_str"
    cat <<'UBOOT'
setenv led_ota_flash_run 'led status off; led error on; sleep 2'
setenv led_ota_flash_run_flash 'led status off; led error on; sleep 0.1; led error off; sleep 0.1; led error on; sleep 0.1; led error off; sleep 0.1; led error on; sleep 0.1; led error off; sleep 0.1; led error on; sleep 0.1; led error off; sleep 0.1; led error on'
setenv led_ota_flash_ok 'led status on; led error off; sleep 2'
setenv ota_blink 'led error on; sleep 0.5; led error off; sleep 0.5'
setenv ota_user 'setenv ota_user_ok 0; if mmc dev 0 0; then setenv ota_user_ok 1; else false; fi'
setenv ota_boot0 'setenv ota_user_ok 0; mmc dev 0 1'
setenv ota_hold 'echo OTA stopped. Inspect the error on serial before retrying.; while true; do sleep 1; done'
UBOOT
    for n in {1..8}; do
        printf "setenv ota_blink_%s 'run" "$n"
        for ((i=0; i<n; i++)); do printf ' ota_blink'; done
        echo "'"
    done
    cat <<'UBOOT'
setenv ota_report 'echo OTA UPDATE ERROR code=$LED_OTA_ERROR_FLAG flag=$OTA_UPDATE_FLAG write_issued=$ota_write_issued fip_pending=$ota_fip_pending; led status off; led error off; sleep 2; led status on; sleep 0.5; led status off; sleep 0.5; run ota_blink_${LED_OTA_ERROR_FLAG}; led status on; sleep 0.5; led status off; sleep 2'
setenv ota_record_error 'if test "$UBOOT_ENV_SUPPORT_OTA_ENABLE" = 1; then if test "$ota_user_ok" = 1; then if test "$LED_OTA_ERROR_FLAG" != 8; then if saveenv; then echo OTA error saved; else echo OTA error save failed; fi; fi; fi; fi'
UBOOT
    printf "setenv ota_load 'mmc read \${scriptaddr} 0x%X 0x%X'\n" "$OTA_UPDATE_SCRIPT_FILE_OFFSET" "$OTA_UPDATE_SCRIPT_FILE_SIZE"
    cat <<'UBOOT'
setenv ota_source 'setenv ota_read_cmd "$ota_load"; setenv ota_read_code 1; if run ota_try_read; then source ${scriptaddr}; if test "$LED_OTA_ERROR_FLAG" = 0; then setenv LED_OTA_ERROR_FLAG 2; fi; else setenv LED_OTA_ERROR_FLAG 1; fi'
setenv ota_checkpoint_start 'if test "$bootcmd" = "$ota_bootcmd"; then if test -n "$bootcmd_otabak"; then if test -n "$ota_first_read"; then true; else saveenv; fi; else false; fi; else false; fi'
setenv ota_start 'setenv ota_write_issued 0; run otaenvset; if run ota_user; then if test "$UBOOT_ENV_SUPPORT_OTA_ENABLE" = 1; then if run ota_checkpoint_start; then run ota_source; else setenv LED_OTA_ERROR_FLAG 8; fi; else run ota_source; fi; else setenv LED_OTA_ERROR_FLAG 1; fi'
UBOOT
    # Only a failed read on the selected user area in the initial FIP stage qualifies.
    # Save the diagnostic and spend the single automatic reset in one checkpoint.
    ota_env ota_before_write \
        'if test "$OTA_UPDATE_FLAG" = .; then' \
            'if test "$ota_fip_pending" = 0; then' \
                'if test "$ota_write_issued" = 0; then test "$ota_user_ok" = 1; else false; fi;' \
            'else false; fi;' \
        'else false; fi'
    ota_env ota_poll_read \
        'while test "$LED_OTA_ERROR_FLAG" != 0; do sleep 5;' \
            'if run ota_read_cmd; then setenv LED_OTA_ERROR_FLAG 0; fi;' \
        'done; test "$LED_OTA_ERROR_FLAG" = 0'
    ota_env ota_retry_read \
        'run ota_report;' \
        'if test -n "$ota_first_read"; then run ota_poll_read; else' \
            'if setenv ota_first_read "${ota_read_code}@${OTA_UPDATE_FLAG}"; then' \
                'if test "$UBOOT_ENV_SUPPORT_OTA_ENABLE" = 1; then' \
                    'if saveenv; then echo OTA read retry armed "$ota_first_read"; reset; else echo OTA read retry save failed; fi;' \
                    'run ota_hold; false;' \
                'else run ota_poll_read; fi;' \
            'else echo Cannot record first OTA read error; run ota_hold; false; fi;' \
        'fi'
    ota_env ota_try_read \
        'if run ota_read_cmd; then true; else setenv LED_OTA_ERROR_FLAG "$ota_read_code";' \
            'if run ota_before_write; then run ota_retry_read; else false; fi;' \
        'fi'
    # Commit intent on the user area before switching hardware partition or issuing sf update.
    # A power loss or failed boot0 write can leave only this checkpoint readable.
    ota_env ota_arm_fip \
        'if setenv ota_fip_pending 1; then' \
            'if test "$UBOOT_ENV_SUPPORT_OTA_ENABLE" = 1; then saveenv; else true; fi;' \
        'else false; fi'
    ota_env ota_resume_read \
        'if test "$ota_first_read" = "${LED_OTA_ERROR_FLAG}@."; then' \
            'if run ota_before_write; then' \
                'if test "$LED_OTA_ERROR_FLAG" = 7; then setenv LED_OTA_ERROR_FLAG 0; else' \
                    'if test "$LED_OTA_ERROR_FLAG" = 1; then setenv LED_OTA_ERROR_FLAG 0; fi;' \
                'fi;' \
            'fi;' \
        'fi'
    ota_env otacmd \
        'run ota_resume_read;' \
        'if test "$LED_OTA_ERROR_FLAG" = 0; then' \
            'if test "$ota_fip_pending" = 1; then setenv LED_OTA_ERROR_FLAG 8; else' \
                'run ota_start; if test "$LED_OTA_ERROR_FLAG" != 0; then run ota_record_error; fi;' \
            'fi;' \
        'fi;' \
        'if test "$LED_OTA_ERROR_FLAG" != 0; then run ota_report; run ota_hold; fi'
    cat <<'UBOOT'
setenv ota_bootcmd 'if cvi_update; then true; else run otacmd; fi'
echo OTA update boot start
if test "$bootcmd" != "$ota_bootcmd"; then
    setenv OTA_UPDATE_FLAG .
    setenv ota_fip_pending 0
    setenv ota_first_read
    setenv ota_write_issued 0
    setenv LED_OTA_ERROR_FLAG 0
    if test "$UBOOT_ENV_SUPPORT_OTA_ENABLE" = 1; then
        if test -n "$bootcmd"; then
            if setenv bootcmd_otabak "$bootcmd"; then
                if setenv bootcmd "$ota_bootcmd"; then true; else setenv LED_OTA_ERROR_FLAG 8; fi
            else
                setenv LED_OTA_ERROR_FLAG 8
            fi
        else
            setenv LED_OTA_ERROR_FLAG 8
        fi
    fi
fi
run otacmd
UBOOT
} >"$OTA_UPDATE_BOOT_SCRIPT_FILE"

mkimage -A arm64 -O linux -T script -C none -a 0 -e 0 -n "boot.scr" -d "$OTA_UPDATE_BOOT_SCRIPT_FILE" \
    "$OTA_UPDATE_BOOT_SCRIPT_FILE.scr" || panic "mkimage boot script failed"
echo "[INFO] Generate Upgrade boot Script success"

# 将包写入emmc
echo "[INFO] Write packs to emmc start"
set >>"$LOGFILE"
dd if="$OTA_FIP_FILE" of=/dev/mmcblk0 bs=$EMMC_SECTOR_B seek=$((${OTA_FIP_WRITE_OFFSET} + 0)) \
count=$((${OTA_FIP_WRITE_SIZE} + 0)) status=progress
if [[ "$?" != "0" ]]; then
    panic "Write file $OTA_FIP_FILE to emmc error!!!"
fi
for ((item = 0; item < ${#OTA_EMMC_FILES[@]}; item++)); do
    filename=${OTA_EMMC_FILES[$item]}
    echo -e "[INFO] write file $filename
    \t to emmc offset: ${OTA_EMMC_WRITE_OFFSET["$filename"]},
    \t size: ${OTA_EMMC_WRITE_SIZE["$filename"]}"
    file_validate "$filename"
    dd if="$filename" of=/dev/mmcblk0 bs=$EMMC_SECTOR_B \
seek=$((${OTA_EMMC_WRITE_OFFSET["$filename"]})) count=$((${OTA_EMMC_WRITE_SIZE["$filename"]})) \
status=progress
    if [[ "$?" != "0" ]]; then
        panic "Write file $filename to emmc error!!!"
    fi
done
dd if=/dev/zero of=/dev/mmcblk0 bs=$EMMC_SECTOR_B \
seek=${OTA_UPDATE_SCRIPT_FILE_OFFSET} count=$(($OTA_UPDATE_SCRIPT_FILE_SIZE + 1)) status=progress || panic "clear script staging area failed"
dd if="$OTA_UPDATE_SCRIPT_FILE.scr" of=/dev/mmcblk0 bs=$EMMC_SECTOR_B \
seek=${OTA_UPDATE_SCRIPT_FILE_OFFSET} count=${OTA_UPDATE_SCRIPT_FILE_SIZE} status=progress
if [[ "$?" != "0" ]]; then
    panic "Write file $OTA_UPDATE_SCRIPT_FILE.scr to emmc error!!!"
fi
sync || panic "cannot sync staged package"
echo 3 >/proc/sys/vm/drop_caches || panic "cannot invalidate cache before eMMC readback"
echo "[INFO] Write packs to emmc success"

# Compare exactly the source file's bytes. A failed reader or checksum command
# must fail the check even when the other pipeline command exits successfully.
ota_verify_staged() {
    local device=$1 offset=$2 file=$3 bytes expected actual
    bytes=$(stat -c %s "$file") && (( bytes > 0 )) || panic "empty or unreadable $file"
    expected=$(md5sum <"$file") || panic "cannot hash $file"
    actual=$(set -o pipefail
        dd if="$device" bs=1M iflag=skip_bytes,count_bytes,fullblock skip=$((offset * EMMC_SECTOR_B)) \
            count="$bytes" status=none | md5sum) || panic "cannot read $file from $device"
    [[ "$actual" == "$expected" ]] || panic "readback mismatch for $file at sector $offset"
}

# Use a sibling on the same filesystem. The destination always names a complete
# file, including when cp, sync, comparison or rename fails.
ota_publish_boot_file() {
    local src=$1 dest=$2 temp
    temp=$(mktemp -- "${dest}.XXXXXX") || panic "cannot stage $dest"
    if ! cp -- "$src" "$temp" || ! sync -f "$temp" ||
        ! dd if="$temp" iflag=nocache count=0 status=none || ! cmp -s -- "$src" "$temp" ||
        ! mv -fT -- "$temp" "$dest"; then
        rm -f -- "$temp"
        panic "cannot publish $dest"
    fi
}

ota_install_boot_entry() {
    local entry=$1 script=$2
    if [[ -f "$entry" ]]; then
        if [[ -e "$entry.otabak" ]]; then
            cmp -s -- "$entry" "$entry.otabak" || panic "existing backup differs from active entry: $entry.otabak"
        else
            ota_publish_boot_file "$entry" "$entry.otabak"
        fi
    fi
    ota_publish_boot_file "$script" "$entry"
}

ota_verify_staged /dev/mmcblk0 "$OTA_FIP_WRITE_OFFSET" "$OTA_FIP_FILE"
for filename in "${OTA_EMMC_FILES[@]}"; do
    ota_verify_staged /dev/mmcblk0 "${OTA_EMMC_WRITE_OFFSET[$filename]}" "$filename"
done
ota_verify_staged /dev/mmcblk0 "$OTA_UPDATE_SCRIPT_FILE_OFFSET" "$OTA_UPDATE_SCRIPT_FILE.scr"
echo "[INFO] all staged files passed readback"
ota_install_boot_entry "$OTA_BOOT_ENTRY" "$OTA_UPDATE_BOOT_SCRIPT_FILE.scr"
echo "[INFO] installed verified OTA boot entry"


set >>"$LOGFILE"
if [[ "$LAST_PART_NOT_FLASH" == "1" ]]; then
    if [ -f gpt.gz.ota_update_bak ]; then
        mv gpt.gz.ota_update_bak gpt.gz
    fi
fi
if [[ "$SHELL_NEED_AUTOBOOT_ONCE" != "" ]]; then
    if [[ -d "${WORD_DIR_ROOTFS_RW_REPACK}" ]]; then
        umount "${WORD_DIR_ROOTFS_RW_REPACK}/rootfs_rw_part_dir" 2>/dev/null
        if [[ "$(ls "$WORK_DIR"/rootfs_rw.*-of-*.gz.bak 2>/dev/null | wc -l)" != "0" ]]; then
            pushd "${WORK_DIR}"
                rm -f rootfs_rw.*-of-*.gz
                for f in rootfs_rw.*-of-*.gz.bak; do mv "$f" "${f%.bak}"; done
            popd
        fi
    fi
fi
popd #sdcard
sync
echo "[INFO] Upgrade preparation is complete. Please restart the device to begin the upgrade."
touch /dev/shm/ota_success_flag
sync
# 保留数据模式下，最后一个分区要在下次开机时由 resize-helper 离线扩回去，而 f2fs 的
# resize.f2fs 拒绝在「非正常卸载」的文件系统上工作（checkpoint 缺 CP_UMOUNT_FLAG 时直接以
# "Mount unclean image to replay log first" 退出）。本脚本收尾是 reboot -f，不会卸载任何东西，
# 所以这里必须先把最后一个分区干净卸掉，否则首启 /data 扩不回分区满。
if [[ "$LAST_PART_NOT_FLASH" == "1" ]]; then
    cd /
    for _ota_i in 1 2 3; do
        umount "${OTA_LAST_DEVICE}" 2>/dev/null && break
        sync
        sleep 1
    done
    if [[ "$(df | grep "${OTA_LAST_DEVICE}" | wc -l)" == "0" ]]; then
        echo "[INFO] umount ${OTA_LAST_DEVICE} done, keep it clean for the offline resize on boot"
    else
        echo "[WARN] umount ${OTA_LAST_DEVICE} failed, its filesystem may stay unclean and the \
offline resize on next boot may be refused"
    fi
fi
sync
# Comment out the next line to wait for a manual reboot after preparation.
reboot -f
while true; do
    wall "[OTA] Upgrade preparation is complete. Please restart the device to begin the upgrade."
    sleep 5
done
