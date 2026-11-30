# OTA远程刷机工具

## 简介

本工具用于对SoC模式的SOPHON设备进行OTA远程刷机

## 文件内容

1. ota.sh OTA远程刷机工具
2. arm64_bin 该目录下会存放一些ota.sh依赖的二进制文件
3. get_network_info.sh 保留网络配置的OTA流程中，自动抓取网络配置的范例程序

## 构建产物

统一构建入口 `bash release.sh [ARCH] [VERSION]`：

- ARCH：arm64（默认，设备）或 amd64（仅打包脚本，bc 依赖系统自带）
- VERSION：默认从 ota.sh 提取 v1.4.0，可显式传入；产物带版本标识
- env OUTPUT_DIR：覆盖产物目录（默认 `<repo>/output/pota_update/`）

产物形态：

- `pota_update_<VERSION>.zip` 完整整包（顶层目录 `pota_update_<VERSION>/`，内含 `ota_update.sh`、`get_network_info.sh`、arm64 时含 `arm64_bin/`），用于归档与分发。解包即得全部内容，输出目录只保留该 zip。

部署时按 readme 使用方式，将 `ota_update.sh` 拷贝到刷机包内并改名（不要与刷机包中已有文件冲突），与 BOOT 文件同目录。

## 适用范围

1. 针对BM1684平台，适用于2.7.0-最新release版本的OTA升级
2. 针对BM1684X平台，适用于V23.03.01-最新release版本的OTA升级
3. 针对BM1688和CV186AH平台，适用于1.5-最新release版本（边侧）的OTA升级
4. 针对CV84X2（cv84x6）平台，与BM1688/CV186AH 同属 CV 系，走相同刷机/烧录路径

> CV84X2（cv84x6）平台注意：
> - CV84X2 刷机包的 partition xml 使用 `size_in_sectors`（512B/扇区）单位，v1.5.0 起自动折算，无需手工处理
> - CV84X2 EVB 的 U-Boot 未编入 `led` 与 `bm_savelog` 命令，刷机期间的 LED 状态指示与 U-Boot 阶段日志保存不可用（脚本不会中断，属功能降级），进度与错误请通过串口日志观察
> - 刷机前 `get_network_info.sh` 保留网络配置流程：部分系统（如 CV84X2 真机 Ubuntu 22.04 rootfs）的 `/run/systemd/network/*.network` 为 root-only（0640），非 root 运行会自动回退解析 `/etc/netplan/` 源 yaml（v1.5.1 起）

## 使用条件

1. 准备sd卡卡刷包，且sd卡卡刷包可以正常刷机并启动新的系统
2. 在执行刷机脚本前，emmc上最后一个分区（通常是data分区）需要有（刷机包大小+100MB）的空闲空间
3. 系统中需要有如下命令："systemd" "systemd-run" "tee" "exec" "echo" "bc" "gdisk" "mkimage" "awk" "sed" "tr" "gzip" "dd" "sgdisk" "fdisk"

## 使用方式

1. 将sd卡卡刷包拷贝到设备上并解压
2. 将ota.sh脚本内容cp到刷机包内，文件名自定义，不要和刷机包中已有文件冲突，与BOOT文件同目录
3. 检查目录格式是否类似这个

    ```bash
    linaro@bm1684:/xxxxx$ ls
    BOOT                boot_emmc-opt.scr        data.12-of-58.gz  data.25-of-58.gz  data.38-of-58.gz  data.50-of-58.gz  gpt.gz              rootfs.12-of-32.gz  rootfs.25-of-32.gz  rootfs.9-of-32.gz
    boot.1-of-2.gz      boot_emmc-recovery.cmd   data.13-of-58.gz  data.26-of-58.gz  data.39-of-58.gz  data.51-of-58.gz  md5.txt             rootfs.13-of-32.gz  rootfs.26-of-32.gz  rootfs_rw.1-of-2.gz
    boot.2-of-2.gz      boot_emmc-recovery.scr   data.14-of-58.gz  data.27-of-58.gz  data.4-of-58.gz   data.52-of-58.gz  misc.1-of-1.gz      rootfs.14-of-32.gz  rootfs.27-of-32.gz  rootfs_rw.2-of-2.gz
    <ota_shell_file>       ...
    ```
4. 尽可能得关闭业务，尤其是占用最后一个分区的业务或服务。并保存工作文件，OTA服务准备完成后会自动重启设备。
5. 以root账户身份执行<ota_shell_file>脚本，比如命令`sudo bash <ota_shell_file>`，默认情况下OTA服务会保留最后一个分区（data分区）不烧录，如果当前设备和刷机包不满足这个条件，会报错 `[OTA PANIC] LAST_PART_NOT_FLASH mode, check last part start XXX != XXX`。如果**需要烧录data分区**，需要增加**一个参数说明不需要保留最后一个分区**：`sudo bash <ota_shell_file> LAST_PART_NOT_FLASH=0`

    ```bash
    linaro@bm1684:/xxxxx$ sudo bash <ota_shell_file>
    Running as unit: sophon-ota-update.service
    Unit sophon-ota-update.service could not be found.
    [INFO] ota server started, check status use: "systemctl status sophon-ota-update.service --no-page -l"
    [INFO] server log file: /dev/shm/ota_shell.sh.log
    [INFO] if ota success, file /dev/shm/ota_success_flag will be created
    [INFO] else if ota error, file /dev/shm/ota_error_flag will be created
    [INFO] please wait file /dev/shm/ota_success_flag or /dev/shm/ota_error_flag
    [WARRNING] ota server will resize last partition on emmc, if error, please check emmc partitions
    [WARRNING] ota server will stop docker server and all program on last partition
    ```
6. 第五步执行完毕后会直接退出，此时后台会自动启动OTA准备服务。如果OTA准备服务完成，则设备会自动重启。如果文件 `/dev/shm/ota_error_flag` 被创建或者有 `[OTA PANIC]` 相关的全局广播，则代表发生错误。如下是OTA服务准备过程中的一些信息：

    1. OTA服务的日志会存放到`/dev/shm/ota_shell.sh.log`中，日志文件会有所有的log，可以用命令`sudo tail -f /dev/shm/ota_shell.sh.log`监控该文件的最新变更
    2. OTA服务会停止docker服务
    3. OTA服务会杀死所有依赖最后一个分区的进程，所以当前终端被杀死是有概率发生的
    4. 如果文件`/dev/shm/ota_error_flag`被创建或者有 `[OTA PANIC]` 相关的全局广播，需要检查emmc上分区表和最后一个分区的数据是否完整。然后检查`/dev/shm/ota_shell.sh.log`文件中的报错信息。
    5. 如果想要中断OTA准备服务，需要执行 `sudo systemctl stop sophon-ota-update.service`
    6. OTA准备服务可能会修改刷机包中的 `gpt.gz` 文件，用于与设备对齐末尾分区偏移和大小，服务在准备完毕后会自动恢复该文件

7. 设备重启后会开始OTA刷机过程，刷机期间会ota程序会尝试驱动bootloader阶段注册的led灯（status灯和error灯），功能如下：

    1. 在SE5/7上，status灯大多数情况是绿色的，error灯则是其他颜色。并且系统正常启动后长亮的那个是status灯，可以根据这个确定灯的名称
    2. 正常刷机状态下为status灯灭，error灯亮
    3. 正常刷机状态下每烧录一个包，error灯会快速地连续闪烁3次
    4. 刷机过程全部完成后status灯亮，error灯灭
    5. 刷机出现错误后会按照如下顺序报错：两个灯都灭2s，status灯闪烁一次，error灯闪烁n次，status灯闪烁一次。如果error灯闪烁n次，则对应了如下的错误：
        1. n=1 从emmc加载刷机脚本错误
        2. n=2 从emmc加载刷机脚本的格式校验错误
        3. n=3 fip文件烧录错误
        4. n=4 从emmc加载刷机包数据错误
        5. n=5 将数据包解压错误
        6. n=6 将解压后的数据写入emmc中错误
        7. n=7 从emmc暂存区读取fip文件错误（v1.5.9 起单独区分；早期版本这种情况会被当作「跳过fip」继续刷）

        > v1.5.9 起，错误码在清空环境变量**之前**取出，闪烁次数与上表一致；早期版本先执行 `env default -a` 把错误码删掉，导致「闪 n 次」不成立（多数情况下不闪）。同时每次失败都会在串口打印 `OTA UPDATE ERROR code=<n> flag=<进度点号>`，可直接定位失败段。

8. 刷机完成后设备会再次自动重启，重启后即进入刷机后第一次正常启动的状态。

## 失败重试与放弃（v1.5.9 起）

U-Boot 阶段任一动作失败都会**停在该段**、按上表闪灯，然后复位重试；不会「跳过失败继续往下刷」再报成功。

- **FIP 段失败不再被记为完成**：读不到 fip、`sf probe` 失败、切 boot0 失败、`sf update` / 每条 boot0 `mmc write` 失败，全部进入错误处理并复位。早期版本读 fip 失败只打印 `skip ... flash.` 就推进进度，`sf update` 与 boot0 写入也不检查返回值，结果是「新系统配旧 FIP 或半截 FIP」却照样打印 `OTA UPDATE DONE`。
- **重试计数持久化**：失败次数存在 `u-boot.env` 的 `OTA_RETRY`（点号串，最多 4 个点）。第 4 次失败时判定放弃：用 `boot.scr.emmc.otabak` 恢复原启动入口、`env default -a` 回到出厂默认环境（`OTA_RETRY` / `OTA_UPDATE_FLAG` / `bootcmd_otabak` 一并清除），再复位。因此**重试是有限的**，不会无限循环刷同一个失败段。
- **恢复的前提**：`boot.scr.emmc.otabak` 存在且可读。Linux 侧在替换启动入口前一定会先做这份备份并校验 md5；若镜像里原本没有 `/boot/boot.scr.emmc`，则不产生备份，此时放弃阶段只能清环境、由 U-Boot 默认 `bootcmd` 兜底（该默认值仍可引导，但不再是 OTA 前的入口）。
- **进度是否会丢**：正常段尾只在 `UBOOT_ENV_SUPPORT_OTA_ENABLE=1` 时 `saveenv` 持久化进度；显式报错路径不改动进度，只累加 `OTA_RETRY`。也就是说「从失败段重试」成立的前提是环境持久化开启且 `u-boot.env` 未被重写（BOOT 分区重写窗口内断电会丢进度，退化为从头刷）。
- **Linux 回读校验失败**：v1.5.9 起启动入口的替换排在 fip / 各分区镜像 / 刷机脚本全部回读 md5 通过之后，因此校验失败时设备**仍按原入口启动**，不会进 OTA 去执行一份没校验过的包。

## 保留最后一个分区（`LAST_PART_NOT_FLASH=1`，默认）

此模式只跳过最后一个分区的镜像段，FIP 段与前序分区段的行为与全量模式完全一致，上述失败/重试语义同样适用。

## 禁止OTA准备服务自动重启配置方式

修改脚本末尾几行，注释掉的 `reboot -f` 即可

## 保留网络配置的OTA流程

> 考虑到兼容性，该模式通过用户自定义刷机后第一次启动时自动运行的脚本实现保留网络配置

1. 获取当前设备的网络配置，编写或生成配置网络的脚本。目前为使用者提供一个自动抓取网络配置的范例程序，当前目录的 `get_network_info.sh` 文件，功能如下：
	- 自动检测**netplan/systemd/networkManager**配置的**IP地址、子网掩码、网关、DNS**
	- 范例不支持IPV6、路由配置、高级网络安全相关的配置（PEAP等）、wifi配置
	- 范例会生成使用**bm_set_ip**和**bm_set_ip_auto**进行配网的脚本
2. 执行`ota.sh`脚本时增加如下两个参数
	- `SHELL_NEED_AUTOBOOT_ONCE` 需要刷机后第一次启动时自动运行的脚本路径，该脚本包含了网络配置的命令，文件大小推荐1MB以下
	- `SHELL_NEED_AUTOBOOT_ONCE_TEMP_DIR` 修改刷机包的临时工作目录路径，需要预留 `ROOTFS_RW已用分区+200MB` 的大小。

> `ROOTFS_RW已用分区大小` 获取方式，查看刷机包中有多少个`rootfs_rw.*.gz`文件，如果有3个，则 `ROOTFS_RW已用分区大小` 为300M

如果使用者有超出范例的需求，需要使用者自行编写启动脚本

## 准备阶段常见报错处理方式

### \[PANIC\] umount /dev/mmcblk0px error!!!

没有自动关闭掉占用最后一个分区的进程，需要手动使用 `sudo fuser -m mmc0最后一个分区的挂载点` 看一下哪个进程在一直占用这个分区。mmc0最后一个分区通常会挂载到 `/data`

### \[OTA PANIC\] LAST_PART_NOT_FLASH mode, check last part start XXX != XXX

当前刷机包中最后一个分区的偏移和当前设备最后一个分区的偏移不一致。如果需要保留最后一个分区的内容，需要校对刷机包是否正确;如果不需要保留最后一个分区的内容，执行时增加`LAST_PART_NOT_FLASH=0`参数即可

### \[OTA PANIC\] resize2fs /dev/mmcblk0p7 -> 10820655K, please check if your eMMC partition is healthy

缩小最后一个分区大小失败，执行如下操作做检查：

1. `mount -a` 然后查看最后一个分区是否挂载完毕
2. 使用 `fsck` 工具尝试修复最后一个分区
3. `resize-helper` 整理最后一个分区
4. 清理mmc0最后一个分区的的内容

然后再尝试

## ota准备过程资源消耗

![屏幕截图_20241220_115824](https://github.com/user-attachments/assets/79346334-6e4a-4104-806f-26eee6b5b89e)

## 使用视频

### 不烧录最后一个分区（默认）

https://github.com/user-attachments/assets/9362c671-0a5e-4be2-aaec-6411704c39b4

1. 拷贝刷机包到/data分区
2. 不带参数直接执行刷机包中的 `<ota_shell_file>`
3. ssh终端由于在/data下，所以被kill掉了。重新连接，查看OTA准备服务的日志
4. 准备完成后设备自动重启，查看串口log
5. 刷机到root-ro分区的第13个包时设备断电然后重新上电，模拟OTA刷机时电压不稳。设备重新上电后基于之前的刷机进度继续刷机
6. 刷机完成后自动重启（文件大小原因这部分跳过）
7. 启动后查看/data分区，发现该分区文件被保留

### 烧录最后一个分区

https://github.com/user-attachments/assets/ea21d468-b1d3-4b13-bd3e-d2fbd4852d46

1. 拷贝刷机包到家目录
2. 带 `LAST_PART_NOT_FLASH=0` 参数直接执行刷机包中的 `<ota_shell_file>`，查看OTA准备服务的日志，期间在/data分区创建了文件testfile
3. 准备完成后设备自动重启，查看串口log
5. 刷机完成后自动重启
6. 启动后查看/data分区，发现创建的testfile文件被删除
