#!/bin/bash -x

#export SOPHON_QT_BG_PATH=sample.png # 配置自定义背景

#export SOPHON_QT_CMD_DEBUG=1 # 是否开启debug

#判断是否为麒麟操作系统
is_kylinos=$(cat /etc/os-release | grep kylinos |wc -l)

# 英文模式
export SOPHON_QT_EN_ENABLE=0

# 内嵌终端默认登陆用户
export SOPHON_QT_LOGIN_USER="linaro"

# TPU 使用率 sysfs 节点探测（CV84X6 新旧统一驱动兼容）。
#   新版统一 bm-sophon 驱动（5.10.4-5b54a0e23 起，纯 SoC 与 SoC+PCIe EP 均切换）：
#     /sys/class/bm-sophon/bm-sophon0/device/npu_usage
#   旧版 bm-tpu 驱动（旧 CV84X6 固件与 bm1684x/bm1688/cv186ah）：
#     /sys/class/bm-tpu/bm-tpu0/device/npu_usage
# 先新后旧探测，均不存在时返回空串。SOPHON_QT_1 在子 bash 进程里执行，
# 故辅助函数必须 export -f。
function sophon_npu_usage_path() {
        local p
        for p in /sys/class/bm-sophon/bm-sophon0/device/npu_usage \
                 /sys/class/bm-tpu/bm-tpu0/device/npu_usage; do
                if [ -r "$p" ]; then
                        echo "$p"
                        return 0
                fi
        done
        return 0
}
export -f sophon_npu_usage_path

# [npu_usage 路径] -> 节点内容；CV84X6 门控（npu_usage_enable=0）时节点输出
# "Please, set [Usage enable] to 1" 或空，此时写同目录 npu_usage_enable=1 并重读。
function sophon_npu_usage_text() {
        local p="${1:-}" s d
        [ -n "$p" ] && [ -r "$p" ] || return 0
        s=$(cat "$p" 2>/dev/null)
        case "$s" in
                *usage:*) ;;
                *)
                        d="${p%/*}"
                        if [ -e "$d/npu_usage_enable" ]; then
                                echo 1 > "$d/npu_usage_enable" 2>/dev/null
                                s=$(cat "$p" 2>/dev/null)
                        fi
                        ;;
        esac
        case "$s" in
                *usage:*) printf '%s\n' "$s" ;;
        esac
}
export -f sophon_npu_usage_text

# QT程序左下部分内容函数
function SOPHON_QT_2() {
        if [[ "$SOPHON_QT_EN_ENABLE" == "1" ]]; then
                echo "Version Info:"
        else
                echo "版本信息:"
        fi
        bm_version;
}
export -f SOPHON_QT_2

# # QT程序右下角详细信息按钮内容函数
# function SOPHON_QT_3() {
#         ip a;
#         ip route;
#         cat /etc/netplan/*;
# }
# export -f SOPHON_QT_3

# QT程序重置网络操作函数
function SOPHON_QT_4() {
        rm -rf /etc/netplan/*;
        cp -a /media/root-ro/etc/netplan/* /etc/netplan/;
        sync;
        netplan apply;
}
export -f SOPHON_QT_4

CPU_MODEL=$(awk -F': ' '/model name/{print $2; exit}' /proc/cpuinfo)
# CV84X2（SDK 标识 cv84x6）读 /proc/cpuinfo model name 可能为 null/空/cv186ah；
# 以 dts 递归含 "cvitek,cv84x6-" compatible 兜底识别（与 get_info 一致）。
# cv84x6 与 bm1688/cv186ah 同属 CV 家族，HDMI 走原生 DRM(card0) 通路，与 fl2000/USB 方案区分。
if [ "$CPU_MODEL" != "bm1688" ] && [ "$CPU_MODEL" != "cv186ah" ] && [ "$CPU_MODEL" != "cv84x6" ] \
   && [ -d /proc/device-tree ]; then
    if find -L /proc/device-tree -name compatible -type f -exec grep -laE "cvitek,cv84x6-" {} + 2>/dev/null | grep -q .; then
        CPU_MODEL="cv84x6"
    fi
fi
if [ "$CPU_MODEL" == "bm1688" ] || [ "$CPU_MODEL" == "cv186ah" ] || [ "$CPU_MODEL" == "cv84x6" ];then
        function SOPHON_QT_1() {
                if [[ "$SOPHON_QT_EN_ENABLE" == "1" ]]; then
                        echo "Device Info:"
                else
                        echo "设备信息:"
                fi
                bm_get_basic_info | grep -v '\-\-\-';
                # TPU 使用率：优先 bm-sophon 新路径，回退 bm-tpu 旧路径
                tpuU=$(sophon_npu_usage_text "$(sophon_npu_usage_path)" | sed 's/^/\t/');
                cpuU=$(top -bin1 | grep "Cpu(s)" | awk '{print $2 + $4}');
                echo "TPU(%):$tpuU";
                echo "CPU(%):$cpuU";
        }
        export -f SOPHON_QT_1

        # cv84x6 的 HDMI EDID 挂在 i2c bus 12，其余同族平台为 11
        if [ "$CPU_MODEL" == "cv84x6" ]; then
                edid_bus=12
        else
                edid_bus=11
        fi
        get_edid=$(sudo get-edid -b "$edid_bus" 2>/dev/null | parse-edid 2>/dev/null | awk '/DisplaySize/ {if ($2 == 0 || $3 == 0) {print ""} else{print "get-edid"}}')
        if [ "$get_edid" == ""  ]; then
                export QT_QPA_EGLFS_PHYSICAL_WIDTH=487
                export QT_QPA_EGLFS_PHYSICAL_HEIGHT=274
        fi

        export QT_QPA_PLATFORM_PLUGIN_PATH=/usr/lib/aarch64-linux-gnu/qt5/plugins
        export LD_LIBRARY_PATH=$LD_LIBRARY_PATH:/usr/lib/aarch64-linux-gnu/qt5/lib
        export QT_QPA_FB_DRM=1
        export QT_QPA_PLATFORM=linuxfb:fb=/dev/dri/card0


        #specify connector index if not specify,use the first connected connector
        #export QT_QPA_EGLFS_KMS_CONNECTOR_INDEX=1

        #使用该环境变量配置程序默认字体大小
        export SOPHON_QT_FONT_SIZE=20

        # hdmi status file
        status_file="/sys/class/drm/card0-HDMI-A-1/status"

        hdmi_status="unknown"

        systemctl stop getty@tty1.service
        set +x
        sophui_pid=""
        while true; do
        # get hdmi status
        new_hdmi_status=$(cat "$status_file")
        # if hdmi status changed; do
        if [ "$new_hdmi_status" != "$hdmi_status" ]; then
                hdmi_status="$new_hdmi_status"
                if [ "$hdmi_status" = "connected" ]; then
                        # ensure card0 is not in use.
                        if [ ! -n "$(lsof /dev/dri/card0|head -n 1)" ];then
                                # hdmi connected
                                echo "HDMI connected and card0 not in use. Starting SophUI."
                                # start SophUI
                                ./SophUI 1>/dev/null 2>&1 &
                                sophui_pid=$!
                        else
                                echo "HDMI connected.However card0 is in use,can't start SophUI"
                        fi
                else
                        echo "HDMI disconnected. Stopping SophUI."
                        # stop SophUI (精确匹配二进制进程,避免 pkill -f 匹配到
                        # 本脚本自身 argv(路径含 SophonHDMI)导致看门脚本被自杀)
                        pkill -f "SophUI$"
                        sophui_pid=""
                fi
        fi
        # SophUI 意外退出(含"运行 Demo"后的 QCoreApplication::quit)时自动重启;
        # HDMI 断开时不拉起,避免 card0 被其它程序占用后反复抢占
        if [ "$hdmi_status" = "connected" ] && \
           ( [ -z "$sophui_pid" ] || ! kill -0 "$sophui_pid" 2>/dev/null ) && \
           [ ! -n "$(lsof /dev/dri/card0|head -n 1)" ]; then
                echo "SophUI exited. Restarting."
                ./SophUI 1>/dev/null 2>&1 &
                sophui_pid=$!
        fi
        # sleep
        sleep 1
        done
else
        # QT程序左上角内容函数
        function SOPHON_QT_1() {
                if [[ "$SOPHON_QT_EN_ENABLE" == "1" ]]; then
                        echo "Device Info:"
                else
                        echo "设备信息:"
                fi
                bm_get_basic_info | grep -v '\-\-\-';
                # TPU 使用率：优先 bm-sophon 新路径，回退 bm-tpu 旧路径
                tpuU=$(sophon_npu_usage_text "$(sophon_npu_usage_path)" | awk '{print $1}' | awk -F':' '{print $2}');
                cpuU=$(top -bin1 | grep "Cpu(s)" | awk '{print $2 + $4}');
                chip_reg_flag=$(busybox devmem 0x50010000)
                if [[ "$chip_reg_flag" == "0x16860000" ]]; then
                        echo "chip type: bm1684x"
                elif [[ "$chip_reg_flag" == "0x16840000" ]]; then
                        echo "chip type: bm1684"
                fi
                echo "TPU: $tpuU%";
                echo "CPU: $cpuU%";
        }
        export -f SOPHON_QT_1

        fl2000=$(lsmod | grep fl2000 | awk '{print $1}')

        echo $fl2000
        if [ "$fl2000" != "fl2000" ]; then
                echo "insmod fl2000"
        else
                echo "fl2000 already insmod"
        fi

        if [ $is_kylinos -gt 1 ]; then
                function SOPHON_QT_4() {
                        systemctl stop NetworkManager
                        rm -rf /etc/NetworkManager/system-connections/*
                        systemctl start NetworkManager
                        /usr/sbin/bm_set_ip eth1 192.168.150.1 255.255.255.0 '' ''
                        /usr/sbin/bm_set_ip_auto eth0
                }
                export -f SOPHON_QT_4
        else
                export PATH=$PATH:/opt/bin:/bm_bin
                export QTDIR=/usr/lib/aarch64-linux-gnu #qtsdk在系统上的路径
                export QT_QPA_FONTDIR=$QTDIR/fonts
                export QT_QPA_PLATFORM_PLUGIN_PATH=$QTDIR/qt5/plugins/
                export LD_LIBRARY_PATH=/opt/lib:$LD_LIBRARY_PATH
                export QT_QPA_PLATFORM=linuxfb:fb=/dev/fl2000-0 #framebuffer驱动
                if [[ "$(cat /proc/device-tree/info/file-name)" == "bm1684x_se7_v3.0.dtb" ]] && [[ "$(lspci | grep uPD72020 | wc -l
)" != "0" ]] ; then
                        export QT_QPA_PLATFORM=${QT_QPA_PLATFORM}':fl2kSize=1440x900'
                else
                        export QT_QPA_PLATFORM=${QT_QPA_PLATFORM}':fl2kSize=1920x1080'
                fi
                # for ms91xx
                # export QT_QPA_PLATFORM=linuxfb:ms91xxmode=2
        fi
        export SOPHON_QT_FONT_SIZE=20 #使用该环境变量配置程序默认字体大小
        SophUI_path=/bm_services/SophonHDMI/
        SophUIDEMO_path=${SophUI_path}/SophUIDEMO.sh

        mkdir -p /dev/input/

        while true; do
                rm -f $SophUIDEMO_path
                if [ $is_kylinos -gt 1 ]; then
                        /usr/bin/xinit ${SophUI_path}/SophUI 2>/dev/null
                else
                        ${SophUI_path}/SophUI 2>/dev/null
                fi
                ret=$?
                if [ $ret -ne 0 ]; then
                echo "SophUI exited with error code: $ret"
                exit $ret
        fi
                if [ -e "$SophUIDEMO_path" ]; then
                        chmod +x $SophUIDEMO_path
                        bash -x $SophUIDEMO_path
                                ret=$?
                                if [ $ret -ne 0 ]; then
                                        echo "SophUIDEMO exited with error code: $ret"
                                        exit $ret
                                fi
                else
                        echo "File does not exist: $SophUIDEMO_path"
                fi
        done
fi
