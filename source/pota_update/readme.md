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
> - CV84X2 EVB 样本已启用 `led` 命令，实际亮灯效果取决于 DTB 是否配置了对应灯名；缺少灯节点或 `bm_savelog` 的板卡，可直接通过串口查看进度和错误码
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
        7. n=7 从 eMMC 暂存区读取 FIP 文件失败（v1.5.9 起单独区分；早期版本会将其当作「跳过 FIP」继续刷机）
        8. n=8 启动入口或进度保存失败、段号超出当前刷机包范围，或上次 FIP 写入尚未确认完成

        报错时，串口会同步打印：`OTA UPDATE ERROR code=<n> flag=<点串> write_issued=<0 或 1> fip_pending=<0 或 1>`。其中 `flag` 用点串标示当前停在哪一步：`.` 为 FIP 段，`..` 为第 1 个分区分片，此后每完成一个分片增加一个 `.`，最后一个点串对应收尾阶段。

8. 全部写入完成后，若设备开启了环境持久化，会先恢复原 `bootcmd`、清除刷机进度并保存环境；随后串口输出 `OTA UPDATE DONE`、点亮成功灯并自动复位。

## 错误后如何判断能否恢复（v1.5.9）

### 1. 先看串口输出，判断停在哪一步

串口报错行包含错误码 `code`、段号 `flag` 以及两项写入状态：

- `write_issued=1`：本次执行已发出过固件或分区写命令。
- `fip_pending=1`：已进入 FIP 写入流程，但尚未提交完成检查点。
- **注意**：上述两项标记仅表示状态，都不能用于判断实际已经写入了多少字节。

### 2. 哪些故障会自动重试

只有**写前读取失败**才会自动重试。此时设备已选中 eMMC 用户区，串口显示 `flag=.`、`write_issued=0`、`fip_pending=0`。读刷机脚本失败对应码 `1`，读 FIP 暂存区失败对应码 `7`。脚本通过串口报错、尝试闪灯，并用 `ota_first_read` 记录首次错误码和段号，例如 `7@.`。

| 故障场景 | 设备动作 | 现场处理 |
|---|---|---|
| 写前读取失败，持久化开启 | 首次保存诊断成功后自动复位 1 次。设备经已保存的 OTA 启动命令（`bootcmd`）重入，重新选区并读取。若仍读失败，每 5 秒只重读失败地址。 | 启动入口有效、同一刷机包恢复可读时，设备会继续刷写。若诊断保存失败或复位命令返回，则停在当前段等待维护。 |
| 写前读取失败，持久化关闭 | 在本次启动内每 5 秒重读失败地址，全程不调用 `saveenv`。 | 读取成功后自动继续。若持续不可读，检查暂存区或介质。 |
| 介质选择、脚本执行、SPI 探测、FIP 写入或切回用户区失败 | 停在失败段。开启持久化时，脚本在首次 SPI 更新或切入 `boot0` 前保存 `fip_pending=1`，整段成功后才随下一段号保存 `fip_pending=0`。重启时若标记仍为 1，设备显示已保存的错误码或码 `8`，等待维护。 | 先核实介质状态。第二次写入失败或两次写入之间掉电，都可能只改写了部分 FIP。 |
| 分区分片读取、解压、写入或保存进度失败 | 保留本段并停止后续操作。开启持久化且成功保存错误时，下次启动会再次显示故障信息。若错误保存失败，重启后可能从上次成功保存的段号重新刷写该分片。 | 人工续刷前，核对同一刷机包、暂存地址和段号。 |

等待重读期间，脚本不写固件、不保存环境，也不触发复位。

### 3. 断电与环境持久化边界

- **开关生效条件**：仅当 `UBOOT_ENV_SUPPORT_OTA_ENABLE` 的值为字符串 `1` 时，脚本才保存环境。值为 `0` 或未设置时，持久化关闭。
- **关闭持久化时断电**：段号和诊断信息仅存在 RAM 中；外部断电后，若设备仍能进入磁盘上的 OTA 脚本，会从 FIP 段重新开始。
- **开启持久化时断电**：续刷依赖环境和 OTA 入口仍可读。CV 系的 FAT 环境位于 BOOT 分区，若在写入 BOOT 分区期间掉电，可能同时丢失环境和启动入口。
- **`boot0` 写失败时的记录差异**：串口会显示当次错误码，持久化环境中可能只保存了写前标记（`fip_pending=1`）。

### 4. 现场人工处理与续刷步骤

- **持续读失败**：先修复暂存区或存储介质。
- **首次保存启动入口失败**：修复环境写入条件后，重新执行同一引导脚本。
- **人工重试已写过的段**：先在 U-Boot 控制台核对板型、同一刷机包、暂存地址、当前段号，确认目标区域可安全重写，再按顺序执行：
  1. 仅当 `fip_pending=1` 且已确认整段 FIP 可安全重刷时，才执行 `setenv ota_fip_pending 0`。
  2. 清除错误标记：`setenv LED_OTA_ERROR_FLAG 0`。
  3. 重新触发刷机：`run otacmd`。
- **何时改用恢复介质**：若检查点或刷机包无法确认、FIP 无法启动，或启动入口/环境已损坏，应通过该板卡已验证的恢复介质处理，不要强行续刷。
- **备份边界**：旧启动脚本备份不能还原 FIP、GPT 或分区；Linux 准备阶段也可能已经缩小了最后一个分区。

### 5. Linux 准备阶段：回读校验与启动入口安装失败

- **先回读校验，后切换入口**：FIP、各分片和刷机脚本全部逐项回读校验通过后，才会在 `/boot` 同目录下写入临时文件、同步、逐字节比对并替换启动文件。
- **安装失败保留原入口**：复制或替换失败时，活动入口保持原内容不变，原有文件仍可供重试使用。
- **避免覆盖挂起升级**：若活动入口已经是 OTA 脚本，工具会在重新写暂存区前退出；请先处理已挂起的升级。
- **断电边界**：FAT 在突然断电时的目录项持久性取决于具体设备和文件系统。

上电脚本与各产品的命令依赖见[运算符与替换方案](uboot-operator-compat.md)。

## 保留最后一个分区（`LAST_PART_NOT_FLASH=1`，默认）

默认模式只跳过最后一个分区的镜像段；FIP 段与前序分区段的刷写行为与全量模式完全一致，上述失败判定、自动重试及人工恢复规则同样适用。

## 禁止OTA准备服务自动重启配置方式

如需禁止准备完成后自动重启，注释掉 `ota.sh` 末尾的 `reboot -f` 即可；准备服务完成后会等待手动重启。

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
