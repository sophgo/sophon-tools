# OTA 刷机脚本的 U-Boot 算子兼容性清单

本文盘点上电后 **U-Boot 实际解释**的那些脚本与变量，列出用到的运算符、在五款产品上的
可核实支持范围、以及在不改变原有分支/短路/进度/闪灯行为的前提下的等价替换方案。

- 适用对象：`source/pota_update/ota.sh`（v1.5.9 起）生成的两份 `mkimage -T script`
  - 刷机脚本 `${LOGFILE}.update.cmd.scr`
  - 引导脚本 `${LOGFILE}.boot.cmd.scr`
- **Linux Bash 侧的运算符不在本文范围**（`ota.sh` 自身跑在 bash 里，`[[ ]]`、`$(( ))`、
  `expr`、`bc` 都是宿主机能力，与 U-Boot 无关）。
- 结论基于源码与**构建产物 `.config`**；未在真机上逐条执行。凡不能确证的都单列在
  「兼容性未知项」。

## 1. 五款产品的 U-Boot 基线

| 产品 | U-Boot 树 | 版本 | 构建配置（BOARD） | 证据 |
|---|---|---|---|---|
| bm1684 / bm1684x | `bootloader-arm64/u-boot` | 2022.10 | `build/bm1684/.config` | 见下表 |
| bm1688 / cv186ah | `u-boot-2021.10` | 2021.10 | `build/edge_wevb_emmc/.config` | 见下表 |
| cv84x6（CV84X2） | `u-boot-2021.10`（cvitek 分支） | 2021.10 | `build/edge_84x6_wevb_emmc/.config` | 见下表 |
| bm1684 旧环境 | 2017.07 `-bm1684-v10.5.0` | 2017.07 | 无构建产物，按 Kconfig 默认 | `cmd/Kconfig` |

`ota.sh` 自己为 bm1684 保留了「旧 U-Boot」分支（补齐 `ramdisk_addr_b` / `ramdisk_addr_r` /
`scriptaddr` / `chip_type` / `unzip_addr`），说明现场确实存在 2017.07 那一代。

### 关键开关对照

| 配置 | bm1684(2022.10) | bm1688/cv186ah | cv84x6 | 说明 |
|---|---|---|---|---|
| `CONFIG_HUSH_PARSER` | `=y` | `=y` | `=y` | 三款都用 hush，不是 simple parser |
| `CONFIG_CMD_SETEXPR` | **`# ... is not set`** | `=y` | `=y` | **bm1684 没有 `setexpr` 命令** |
| `CONFIG_CMD_MEMORY` | `=y` | `=y` | `=y` | `cmp`/`mm`/`mw` 等 mem 子命令 |
| `CONFIG_CMD_SOURCE` | `=y` | `=y` | `=y` | `source` |
| `CONFIG_CMD_SAVEENV` | `=y` | `=y` | `=y` | `saveenv` |
| env 后端 | `ENV_IS_IN_MMC` (`OFFSET=0x0`) | `ENV_IS_IN_FAT` (`mmc 0:1`, `u-boot.env`) | `ENV_IS_IN_FAT` (`mmc 0:1`, `u-boot.env`) | 持久化介质不同 |
| `CONFIG_CMD_FAT` / `FAT_WRITE` | `=y` / `=y` | `=y` / `=y` | `=y` / `=y` | `fatload`/`fatwrite` 可用 |
| `CONFIG_CMD_I2C` | `=y` | `# is not set` | `# is not set` | CV 系关 MCU 看门狗那条是 no-op |
| `CONFIG_CMD_LED` | `=y` | `=y` | `=y` | 但 CV84X2 默认 DTB 无 `/gpio_leds` 节点 |

依据（`.config` 行号）：
- bm1684 `# CONFIG_CMD_SETEXPR is not set` — `build/bm1684/.config:594`
- bm1688 `CONFIG_CMD_SETEXPR=y` — `build/edge_wevb_emmc/.config:542`
- cv84x6 `CONFIG_CMD_SETEXPR=y` — `build/edge_84x6_wevb_emmc/.config:537`

## 2. 被 U-Boot 解释的脚本与环境变量

| 载体 | 什么时候执行 | 谁产生 |
|---|---|---|
| `bootcmd`（默认） | 每次上电，`autoboot` | 编译期 `CONFIG_BOOTCOMMAND` |
| `/boot/boot.scr.emmc` | 默认 `bootcmd` 里的 `load mmc 0:1 ... boot.scr.emmc && source` | Linux 侧用引导脚本覆盖 |
| 引导脚本（内存） | 上电后由 `bootcmd` 载入并 `source` | `ota.sh` 的「生成刷机启动文件」段 |
| `otacmd` 环境变量 | 引导脚本内 `run otacmd`；以及后续启动的 `bootcmd = cvi_update \|\| run otacmd` | 引导脚本 `setenv` |
| 刷机脚本（eMMC 尾部扇区） | `otacmd` 里 `mmc read` + `source` | `ota.sh` 的「生成刷机文件」段 |
| `ota_*` / `led_*` 环境变量 | 刷机脚本执行期 | 两份脚本里的 `setenv` |

### 2.1 首次启动 → 后续 bootcmd → 成功/报错分支

```text
上电
 └─ autoboot 执行 bootcmd
     ├─ 首次：默认 bootcmd 载入 /boot/boot.scr.emmc（= OTA 引导脚本）
     │    └─ 引导脚本：备份原 bootcmd → 设 bootcmd="cvi_update || run otacmd"
     │         → run ota_uf_clear → saveenv → run otacmd（直接进入，不依赖新 bootcmd）
     ├─ 后续：bootcmd 已是 "cvi_update || run otacmd"
     │    ├─ cvi_update 返回 0  → 走正常升级/启动（短路，不进 otacmd）
     │    └─ cvi_update 返回非0 → run otacmd → 继续同一段
     ├─ 成功：flash_post → echo "OTA UPDATE DONE" → led ok
     │    → UBOOT_ENV_SUPPORT_OTA_ENABLE=1 时 env default -a; saveenv → reset
     └─ 报错：ota_fail → 取 ledcode/ledseg → 闪 n 次 → ota_after_error
          → OTA_RETRY 追加一个点 → saveenv
          → 未到上限：reset（回到失败段重试）
          → 到上限(4 次)：ota_give_up → 恢复 boot.scr.emmc.otabak
               → env default -a; saveenv → reset
```

## 3. 用到的运算符与可核实支持范围

「支持」= 三份构建产物 + 2017.07 源码里都能核实；「有条件」= 需要改写才能全产品通用。

| 运算符 / 语法 | 出现位置（v1.5.8 原状） | bm1684 | bm1688/cv186ah | cv84x6 | 结论 |
|---|---|---|---|---|---|
| `test A = B` / `!=` | 进度门控、`chip_type` 分支 | ✅ | ✅ | ✅ | 支持 |
| `test N -eq/-ne/-lt/-le/-gt/-ge` | `$?` 判断、闪灯循环 | ✅ | ✅ | ✅ | 支持 |
| `test -z` / `-n` | `OTA_UPDATE_FLAG`、`UBOOT_ENV_*` | ✅ | ✅ | ✅ | 支持，**但必须加引号** |
| `if / then / elif / else / fi` | 全篇 | ✅ | ✅ | ✅ | 支持 |
| `$?` | 每个失败检查点 | ✅ | ✅ | ✅ | 支持（U-Boot 归一化为 0/1） |
| `\|\|` / `&&` | `bootcmd`、`cvi_update \|\| ...` | ✅ | ✅ | ✅ | 支持（`PIPE_OR`/`PIPE_AND`） |
| `run` / `setenv` / `saveenv` / `reset` / `echo` / `sleep` | 全篇 | ✅ | ✅ | ✅ | 支持 |
| `source` | `otacmd` | ✅ | ✅ | ✅ | 支持（`CONFIG_CMD_SOURCE=y`） |
| `cmp.b` | 选 `ttyS2` | ✅ | ✅ | ✅ | 支持（`CONFIG_CMD_MEMORY=y`） |
| **`setexpr X $X + 1`** | 闪灯循环计数 | ❌ **不存在** | ✅ | ✅ | **必须去掉** |
| **`while ... do ... done`** | 闪灯循环 | ✅(hush) | ✅(hush) | ✅(hush) | 语法可用，但**只为等 setexpr 自增而存在**，一并去掉 |
| **`$(( ))` 算术展开** | （v1.5.8 未用） | ❌ hush 无算术展开 | ❌ | ❌ | 不可用，禁止引入 |
| **`exit` 内建** | （v1.5.8 未用） | ❌ `#ifndef __U_BOOT__` 内 | ❌ | ❌ | 不可用，禁止引入 |

### 3.1 为什么 `setexpr` 是硬缺陷

`cmd/Makefile` 里 `setexpr.o` 由 `obj-$(CONFIG_CMD_SETEXPR)` 编入；bm1684 的
`build/bm1684/.config:594` 是 `# CONFIG_CMD_SETEXPR is not set`，所以那条命令在 bm1684 上
不存在。旧版 `led_ota_flash_error` 里：

```text
while test $ledei -lt $LED_OTA_ERROR_FLAG; do
    led error on; sleep 0.5; led error off; sleep 0.5; setexpr ledei $ledei + 1
done
```

在 bm1684 上这条链会**变成死循环**，原因是三个已核实的事实叠加：

1. 该 handler 的第一条命令就是 `env default -a`，而 `LED_OTA_ERROR_FLAG` **不在任何产品
   编译期默认 env 里**（已核 `bitmain_bm1684.h`、`cv186x-asic.h`、`cv84x6-asic.h` 的
   `CONFIG_EXTRA_ENV_SETTINGS` 均无此变量），它只是运行时 `setenv` 的临时变量 →
   执行到 `while` 时变量已被删除。
2. `test $ledei -lt $LED_OTA_ERROR_FLAG`（未加引号）在右值消失后塌成 3 参数
   `["0", "-lt"]`；`do_test` 里 `left(2) < adv(3)` 落入 `expr = 1` 分支，再取反 →
   **恒为真**（实测见 §6）。所以循环条件是「真」，永远不会自己退出。
3. 循环体没有 `break`，唯一的增量是 `setexpr`。bm1684 上 `setexpr` 不存在
   （`find_cmd` 失败 → 打印 `Unknown command` → 返回非 0），`ledei` 永远停在 0 →
   **每一轮判断都仍然为真，U-Boot 停在原地无限闪灯，不返回、不复位。**

同一个缺陷在 bm1688/cv186ah/cv84x6 上不会挂死（`setexpr` 存在，`ledei` 会递增到
`LED_OTA_ERROR_FLAG`）；但那三个变量已被删，右值为空，`do_test` 恒真 → `ledei` 一路加到
溢出才可能退出，实际表现同样是长时间卡在闪灯。**所以这条在任何产品上都不成立，只是
bm1684 上必然挂死。**

### 3.2 `test` 由 hush 带入，不是独立开关

三棵树（含 2017.07）的 `cmd/Makefile` 都是：

```make
obj-$(CONFIG_HUSH_PARSER) += test.o
```

（bm1684:159 / bm1688:163 / cv84x6:166 / 2017.07:127）

所以只要有 hush 就有 `test`；不存在「某产品有 hush 但没有 test」的组合。`op_adv[]`
三棵树完全一致，且都包含 `= != < > -eq -ne -lt -le -gt -ge ! -o -a -z -n -e`。

### 3.3 引号不是风格问题，会改变语义

U-Boot 的 hush 在 `done_word()` 里对**带引号**的空展开保留一个空参数
（`dest->nonnull` 置位），不加引号则整个参数消失。于是：

| 写法 | 变量为空时 do_test 收到的 | 结果 |
|---|---|---|
| `test -z $X` | `["-z"]`，argc=2 | 直接 `return 1` → **假**（应为真） |
| `test "$X" = 1` | `["X=", "=", "1"]` → 3 参数 | 正确比较 → 假 |
| `test $X = 1` | `["=  1"]` 塌成 2 参数 | `strcmp("=","1")` → **真**（应为假） |

第三条尤其危险：`UBOOT_ENV_SUPPORT_OTA_ENABLE` 一旦为空，旧版的
`if test ${UBOOT_ENV_SUPPORT_OTA_ENABLE} = 1; then saveenv; fi` 会**误判为真**并 `saveenv`。
以上结论已用厂商 `cmd/test.c` 里的 `do_test()` 原样编译后实测复核（见 §6）。

## 4. 等价替换方案

### 4.1 已随本次修复落地（修复自身需要）

| 原写法 | 替换为 | 如何保持原有行为 |
|---|---|---|
| `while test $ledei -lt $LED_OTA_ERROR_FLAG; do ...; setexpr ledei $ledei + 1; done` | 生成期展开成 `if test "$ledcode" = 1;then <1×闪烁>fi;if test "$ledcode" = 2;then <2×闪烁>fi;...` | 闪烁次数逐档写死，错误码 → 闪烁次数的映射不变；不再依赖自增，也就不需要 `setexpr`/`while` |
| `if test -z $X \|\| test $X != 1` | `if test -z "$X" \|\| test "$X" != 1` | 短路顺序不变（仍是 `-z` 先判、`\|\|` 短路），语义按 bash/test 直觉修正 |
| `if test ${UBOOT_ENV_SUPPORT_OTA_ENABLE} = 1` | `if test "${UBOOT_ENV_SUPPORT_OTA_ENABLE}" = 1` | 同上；空值不再误判为真 |
| `if test \${OTA_UPDATE_FLAG} = .` | `if test "\${OTA_UPDATE_FLAG}" = .` | 同上 |
| 失败计数（需要整数加一） | 点号串 `setenv OTA_RETRY ${OTA_RETRY}.`，与 `OTA_UPDATE_FLAG` 同一套路，比较 `test "$OTA_RETRY" = "...."` | 完全不做算术；上限 4 次由字面量判定 |

### 4.2 产品通用替换方案（本次未改动，供后续统一）

面向「任何一款产品的 U-Boot 都可能更弱」的场景，建议把所有 U-Boot 侧逻辑限制在下面这个
最小子集内。这个子集在四棵树里都能核实：

```text
命令：     test  run  setenv  saveenv  echo  sleep  reset  source  cmp  mmc  sf  fatload  fatwrite  led  env
内建：     if/then/elif/else/fi     $?     ||     &&     ${var} 与 $var
test 算子： =  !=  -eq  -ne  -lt  -le  -gt  -ge  -z  -n  !  -a  -o
禁止：     setexpr   算术展开 $(( ))   命令替换 $( )   子 shell ( )   exit 内建   while/until/for 中需要计数器的用法
```

替代手法：

1. **整数计数** → 用点号/字符串长度表达（`${X}.`），或用 `setenv` 的分支穷举。
   需要「第 N 段」这类判断时，生成期就把字面量算好写进脚本（`ota.sh` 本来就有
   `CPU_MODEL` 和全部偏移量）。
2. **算术比较** → 全部前移到 Linux 侧生成期。刷机脚本里只保留「相等/不等」这种
   `test` 能直接做的判断。
3. **循环** → 生成期展开（本仓库的段数、fip 写入条数本来就是 Linux 侧已知的）。
4. **命令替换** → U-Boot hush 不支持 `$( )`；需要取值时用 `setenv` 落到变量再引用。

## 5. 兼容性未知项（明确列出，未做假设）

1. **2017.07 那代 bm1684 U-Boot 只有源码、没有构建产物**。`cmd/test.c` 的 `op_adv[]`
   与 `cmd/Makefile` 的 gating 与 2022.10 一致，但它的实际 `.config` 未能核实。
   §3 的「bm1684 支持」以 2022.10 构建产物为准；旧环境若连 `test` 都没有，需现场确认。
2. **`cmd/test.o` 是否被更早版本用别的符号门控**：本仓库四棵树一致，更老的分支未核。
3. **`cvi_update` 命令本身**在 CV 系构建里存在（`cmd/cvi_update.c`），但它内部行为
   （尤其返回 0 时是否已经接管启动）未在本次范围内审。
4. **`fatwrite` 在 boot0 分区被选中的状态下是否可用**：`saveenv`（`ENV_IS_IN_FAT`，`mmc 0:1`）
   与 `fatload`/`fatwrite` 都走 FAT 分区；脚本在错误处理后显式 `mmc dev 0 0` 回用户区，
   但「切到 boot0 后不做处理直接 FAT 访问」在真机上的具体报错未实测。
5. **`sleep 0.x` 的小数秒**由 `do_sleep` 解析（`cmd/sleep.c` 支持一位/多位小数，精度取决于
   `CONFIG_SYS_HZ`）。三棵树实现一致，但实际闪烁节奏随 `CONFIG_SYS_HZ` 变化的幅度未实测量化。
6. **`CONFIG_SYS_MAXARGS` 上限**：`test` 与 `setenv` 的 `U_BOOT_CMD` 用的是
   `CONFIG_SYS_MAXARGS`。本文最长的一条命令（`ota_fail` 的闪灯链）远低于常见默认值 16，
   但若某产品改小了该值需复核。
7. **bm1684 的 env 落点与 OTA 写入区可能重叠（既有事实，本次未改）**：
   `build/bm1684/.config` 是 `CONFIG_ENV_IS_IN_MMC` + `CONFIG_ENV_OFFSET=0x0` +
   `CONFIG_ENV_SIZE=0x100000` + `CONFIG_SYS_MMC_ENV_DEV=0`，也就是 `saveenv` 写到 eMMC
   用户区起始处；而 OTA 分区段的第一段正是把 gpt 写到起始扇区 `0x0`。
   **旧版脚本在每个段尾同样会 `saveenv`**（`ota_update_flag_add1` 里），所以这不是本次
   改动引入的，本文也不对它的实际后果下结论 —— 需要真机确认 bm1684 上这块区域是否被
   U-Boot 预留、以及 GPT 写入后 env 是否失效。CV 三款用 `ENV_IS_IN_FAT`（`mmc 0:1`
   的 `u-boot.env` 文件），不受这一条影响。

## 6. 复核方法（可复跑）

`source/pota_update/tests/ota_uboot_script.sh` 会把生成器原样抽出来跑，并对**生成结果**
断言：不含 `setexpr` / `while` / `$( )`、变量比较一律带引号、`test` 算子限定在白名单、
单引号成对。它同时覆盖 FIP 失败路径、错误码取值顺序、启动入口切换顺序。

`do_test` 的语义（尤其 §3.3 的空参数塌陷、§3.1 的恒真条件）是直接取厂商 `cmd/test.c`
里的 `do_test()` 与 `mem.c` 里的 `do_mem_cmp()` 原样编译后实测的，不是按 POSIX 推测：

```text
test -z ""        -> 0 (真)      # 带引号，空参数保留
test -z           -> 1 (假)      # 不带引号，参数消失
test "" = .       -> 1 (假)
test = 1          -> 0 (真)      # 变量为空时塌成 2 参数 → 误判为真
test 0 -lt        -> 0 (真)      # 右值消失 → 恒真（旧版 while 死循环的根因）
test 0 -lt 3      -> 0 (真)
test 0 -lt 0      -> 1 (假)
cmp.b same        -> 0
cmp.b differ      -> 1
```
