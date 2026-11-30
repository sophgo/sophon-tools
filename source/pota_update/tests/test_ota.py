"""Run the production parser, generator and Linux installer on ordinary files."""
import os
from pathlib import Path
import re
import subprocess

import pytest


HERE = Path(__file__).resolve().parent
SRC = Path(os.environ.get("OTA_TEST_SOURCE", HERE.parent / "ota.sh")).read_text()
PACKERS = HERE.parents[1] / "psocbak/socbak/script"
SPI = ("bm1684", "bm1684x")
MODELS = (*SPI, "bm1688", "cv186ah", "cv84x6")


def block(start, end):
    return SRC[SRC.index(start):SRC.index(end, SRC.index(start) + len(start))]


def bash(path, script, check=True, **env):
    result = subprocess.run(["bash", "-c", script], cwd=path, capture_output=True, text=True,
                            env={**os.environ, **env}, timeout=15)
    if check:
        assert result.returncode == 0, result.stdout + result.stderr
    return result


def package(path, model, single=False, loader="load"):
    spi = model in SPI
    packer = (PACKERS / ("bm1684" if spi else "bm1688") / "bm_make_package.sh").read_text()
    method = "create_spif_script" if spi else "create_fip_script"
    funcs = [re.search(r"^function " + name + r"\(\).*?^}", packer, re.M | re.S)[0]
             for name in ("script_update", "compile_script", method)]
    (path / "source").mkdir()
    (path / "source/fip.bin").write_bytes(b"CVBL01 CVLD02")
    (path / "source/spi_flash.bin").write_bytes(b"bm1684- bm1684x-")
    names = ["gpt", "boot", "system" if single else "rootfs", "data"]
    fip_script = "boot_spif" if spi else "boot_fip"
    bash(path, "\n".join(funcs) + "\n" + method,
         SOURCE_FILES_PATH="source", RECOVERY_DIR=".", SPIFCMD_SCRIPT=fip_script,
         FIPCMD_SCRIPT=fip_script, IN_ADDR="${ramdisk_addr_r}", IN_ADDR_B="${ramdisk_addr_b}",
         LOAD_COMMAND=loader, OTA_PATH="/pkg/")
    (path / "boot.cmd").write_text(f"{loader} S /pkg/{fip_script}.scr\n")
    (path / "boot_emmc.cmd").write_text("".join(f"{loader} S /pkg/boot_emmc-{n}.scr\n" for n in names))
    for i, name in enumerate(names):
        image = f"{name}.1-of-1.gz"
        (path / image).write_bytes((name * 155).encode())
        (path / f"boot_emmc-{name}.scr").write_text(
            f"# partition\n{loader} R /pkg/{image}\nunzip R U 0x200\nmmc write U 0x{i}000 0x1\n")


def generate(path, model, keep="1", check=True):
    header = block("# 配置区域", "rm -rf /dev/shm/ota_success_flag")
    setup = block("# 刷机用环境变量", "# 检查参数")
    preflight = block("# 判断fip是否和芯片相配合", "# 缩小最后一个分区")
    table = ("# The preservation path" if "# The preservation path" in SRC
             else "# 生成刷机文件emmc中存储位置表")
    code = "\n".join((header, setup, 'panic() { echo "PANIC $*" >&2; exit 1; }',
                      'file_validate() { [[ -r "$1" ]] || panic "$1"; }',
                      preflight, block(table, "# 将包写入emmc"),
                      'declare -p OTA_EMMC_FILES OTA_EMMC_WRITE_OFFSET OTA_EMMC_WRITE_SIZE '
                      'OTA_FIP_FILE OTA_FIP_WRITE_SIZE OTA_FIP_WRITE_OFFSET OTA_UPDATE_SCRIPT_FILE '
                      'OTA_UPDATE_SCRIPT_FILE_OFFSET OTA_UPDATE_SCRIPT_FILE_SIZE OTA_UPDATE_BOOT_SCRIPT_FILE > layout',
                      'if [[ -v OTA_UPDATE_SCRIPT_FILE_MD5 ]]; then declare -p OTA_UPDATE_SCRIPT_FILE_MD5 >> layout; fi'))
    return bash(path, code, check, CPU_MODEL=model, LAST_PART_NOT_FLASH=keep,
                OTA_NEW_LAST_PACK_NAME="data", OTA_PACK_WRITE_START_SECTOR="100", LOGFILE="ota")


def boot(path, model="cv84x6", fault="", persist="1", entry="first", also="", cvi="1", reject_cmd="",
         poll_cut="0", power_cut=""):
    result = bash(path, (HERE / "mock_uboot.sh").read_text(), MODEL=model, FAIL_AT=fault,
                  PERSIST=persist, ENTRY=entry, ALSO_FAIL=also, CVI_STATUS=cvi,
                  REJECT_BOOTCMD=reject_cmd, POLL_CUT=poll_cut, POWER_CUT=power_cut)
    assert "undefined command:" not in result.stderr, result.stderr
    return result.stdout


@pytest.mark.parametrize("model", MODELS)
@pytest.mark.parametrize("keep", ["0", "1"])
@pytest.mark.parametrize("persist", ["0", "1"])
def test_products(tmp_path, model, keep, persist):
    package(tmp_path, model)
    generate(tmp_path, model, keep)
    trace = boot(tmp_path, model, persist=persist)
    assert "OTA UPDATE DONE" in trace and "STOP RESET" in trace
    writes = [s for s in trace.splitlines() if s.startswith(("TRACE sf_update", "TRACE write_"))]
    if model in SPI:
        addr = "B" if model == "bm1684" else "R"
        expected = [f"TRACE sf_update {addr} {offset} 0x200000" for offset in ["0x0", "0x200000"]]
    else:
        expected = [f"TRACE write_boot0 R {offset} 0x800" for offset in ["0x0", "0x800"]]
    expected += [f"TRACE write_user U 0x{i}000 0x1" for i in range(4 if keep == "0" else 3)]
    assert writes == expected
    assert ("TRACE save" in trace) == (persist == "1")
    assert "bootcmd=run factory_boot" in trace
    generated = (tmp_path / "ota.boot.cmd").read_text() + (tmp_path / "ota.update.cmd").read_text()
    assert all(op not in generated for op in ("setexpr", "$((", "&&", "||"))


@pytest.mark.parametrize("model", SPI)
@pytest.mark.parametrize("loader", ["tftp", "cvi_utask", "load"])
def test_single_spi(tmp_path, model, loader):
    package(tmp_path, model, single=True, loader=loader)
    generate(tmp_path, model)
    trace = boot(tmp_path, model)
    assert [s for s in trace.splitlines() if s.startswith("TRACE sf_update")] == [
        "TRACE sf_update R 0x0 0x120000"]
    assert "OTA UPDATE DONE" in trace


# Fault, code, current flag, completed/attempted boot0 and user writes.
@pytest.mark.parametrize("fault,code,flag,bwrites,uwrites", [
    ("select_user:1", 1, ".", 0, 0),
    ("source:1", 2, ".", 0, 0), ("select_user:2", 7, ".", 0, 0),
    ("select_boot0:1", 3, ".", 0, 0),
    ("write_boot0:1", 3, ".", 1, 0), ("write_boot0:2", 3, ".", 2, 0),
    ("select_user:3", 3, ".", 2, 0), ("select_user:4", 4, "..", 2, 0),
    ("read:3", 4, "..", 2, 0), ("unzip:1", 5, "..", 2, 0),
    ("write_user:1", 6, "..", 2, 1), ("write_user:2", 6, "...", 2, 2),
    ("save:1", 8, ".", 0, 0), ("save:2", 8, ".", 0, 0), ("save:3", 8, ".", 2, 0), ("save:7", 8, ".....", 2, 3),
])
def test_stop(tmp_path, fault, code, flag, bwrites, uwrites):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    trace = boot(tmp_path, fault=fault)
    assert f"STOP HOLD flag={flag} code={code} bootcmd=if cvi_update" in trace
    assert "OTA UPDATE DONE" not in trace and "STOP RESET" not in trace
    assert trace.count("TRACE write_boot0") == bwrites and trace.count("TRACE write_user") == uwrites
    assert f"flag={flag} write_issued={int(bwrites + uwrites > 0)}" in trace
    assert trace.split("OTA UPDATE ERROR")[1].count("LED error on") == code
    if fault.startswith("select_"):
        assert "TRACE " not in trace.rsplit("TRACE select_", 1)[1]


@pytest.mark.parametrize("single,kind,attempt", [(True, "sf_update", 1), (False, "sf_probe", 1),
                                                (False, "sf_update", 1), (False, "sf_update", 2)])
def test_spi_fault(tmp_path, single, kind, attempt):
    package(tmp_path, "bm1684", single)
    generate(tmp_path, "bm1684")
    trace = boot(tmp_path, "bm1684", fault=f"{kind}:{attempt}")
    assert "STOP HOLD flag=. code=3 " in trace and "TRACE write_user" not in trace
    assert trace.count("TRACE sf_update") == (attempt if kind == "sf_update" else 0)
    assert "OTA UPDATE DONE" not in trace


@pytest.mark.parametrize("persist", ["", "0", "1"])
def test_power_cycle(tmp_path, persist):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    first = boot(tmp_path, fault="write_user:2", persist=persist)
    assert "STOP HOLD flag=... code=6 " in first
    assert ("TRACE save" in first) == (persist == "1")
    if persist == "1":
        # Persisted bootcmd must still offer the vendor update path first.
        assert "TRACE read" not in boot(tmp_path, entry="bootcmd", cvi="0")
        hold = boot(tmp_path, entry="bootcmd")
        assert "STOP HOLD flag=... code=6 " in hold and "TRACE read" not in hold
        resumed = boot(tmp_path, entry="retry")
        assert "TRACE write_boot0" not in resumed and resumed.count("TRACE write_user") == 2
    else:
        resumed = boot(tmp_path, persist=persist)
        assert resumed.count("TRACE write_boot0") == 2 and resumed.count("TRACE write_user") == 3
    assert "OTA UPDATE DONE" in resumed


def test_error_save_fails(tmp_path):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    first = boot(tmp_path, fault="write_user:1", also="save:4")
    assert "OTA error save failed" in first and "STOP HOLD flag=.. code=6 " in first
    assert "OTA error saved" not in first
    second = boot(tmp_path, entry="bootcmd")
    assert "TRACE write_boot0" not in second and "OTA UPDATE DONE" in second


def test_invalid_checkpoint(tmp_path):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    boot(tmp_path, fault="save:2")
    trace = boot(tmp_path, entry="invalid")
    assert "STOP HOLD flag=bad code=8 " in trace
    assert "TRACE write_" not in trace and "OTA UPDATE DONE" not in trace


@pytest.mark.parametrize("model,file,remove", [
    ("bm1684", "boot_spif.scr", b"sf update"), ("cv84x6", "boot_fip.scr", b"mmc write"),
    ("cv84x6", "boot_emmc-boot.scr", b"mmc write"), ("cv84x6", "boot_emmc-boot.scr", b"unzip"),
    ("cv84x6", "boot_emmc-boot.scr", b"load"),
])
def test_reject_plan(tmp_path, model, file, remove):
    package(tmp_path, model)
    script = tmp_path / file
    script.write_bytes(script.read_bytes().replace(remove, b"unused"))
    result = generate(tmp_path, model, check=False)
    assert result.returncode and "PANIC" in result.stderr
    assert not (tmp_path / "ota.update.cmd.scr").exists()


def prepare_files(path, fault=""):
    # Redirect the entire production write/readback/install block to a regular file.
    # No physical device, cache sysctl or real /boot path is reachable here.
    code = block("# 将包写入emmc", 'set >>"$LOGFILE"\nif [[ "$LAST_PART_NOT_FLASH"')
    code = code.replace("/dev/mmcblk0", "disk.img").replace("/proc/sys/vm/drop_caches", "/dev/null")
    code = code.replace("/boot/boot.scr.emmc", "./boot.scr.emmc")
    harness = r'''
set -u
. ./layout
LOGFILE=ota
EMMC_SECTOR_B=512
declare -A OTA_EMMC_MD5SUM
OTA_BOOT_ENTRY=./boot.scr.emmc
panic() { echo "PANIC $*" >&2; exit 1; }
file_validate() { [[ -r "$1" ]] || panic "$1"; }
cp() {
    if [[ $FAULT == backup-copy && "$*" == *otabak* ||
          $FAULT == entry-copy && "$*" == *boot.cmd.scr* ]]; then
        printf 'BAD' > "${!#}"; return 1
    fi
    command cp "$@"
}
sync() { [[ $FAULT != stage-sync || ${1:-} != -f ]]; }
cmp() { [[ $FAULT != stage-compare || $* != *boot.cmd.scr* ]] && command cmp "$@"; }
mv() { [[ $FAULT != rename || ${!#} != *boot.scr.emmc ]] && command mv "$@"; }
dd() {
    # Corrupt the selected staged file after it is written, preserving lengths.
    command dd "$@" || return 1
    if [[ $FAULT == corrupt-* && $1 == "if=${FAULT#corrupt-}" ]]; then
        local arg
        for arg; do
            if [[ $arg == seek=* ]]; then
                printf '!' | command dd of=disk.img bs=1 seek=$(( ${arg#seek=} * 512 )) conv=notrunc status=none
            fi
        done
    fi
}
'''
    return bash(path, harness + code, False, FAULT=fault)


@pytest.mark.parametrize("fault", ["backup-copy", "entry-copy", "stage-sync", "stage-compare", "rename",
                                   "corrupt-fip.bin", "corrupt-gpt.1-of-1.gz", "corrupt-ota.update.cmd.scr"])
def test_install_retry(tmp_path, fault):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    entry = tmp_path / "boot.scr.emmc"
    backup = tmp_path / "boot.scr.emmc.otabak"
    original = b"original boot entry\n"
    entry.write_bytes(original)
    result = prepare_files(tmp_path, fault)
    assert result.returncode != 0 and "PANIC" in result.stderr, result.stderr
    assert entry.read_bytes() == original
    assert not backup.exists() or backup.read_bytes() == original
    assert set(tmp_path.glob("boot.scr.emmc.*")) <= {backup}
    retry = prepare_files(tmp_path)
    assert retry.returncode == 0, retry.stderr
    assert entry.read_bytes() == (tmp_path / "ota.boot.cmd.scr").read_bytes()
    assert backup.read_bytes() == original
    # Re-running Linux preparation while this installed script still references
    # the staging area exits before resizing or writing the first sector.
    check = block("ota_check_pending_entry() {", "OTA_BOOT_ENTRY=/boot")
    assert SRC.index('ota_check_pending_entry "$OTA_BOOT_ENTRY"') < SRC.index("# 缩小最后一个分区")
    result = bash(tmp_path, 'panic() { exit 1; }\n' + check + '\nota_check_pending_entry ./boot.scr.emmc', False)
    assert result.returncode == 1 and backup.read_bytes() == original


def test_missing_original_entry(tmp_path):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    failed = prepare_files(tmp_path, "entry-copy")
    assert failed.returncode and not (tmp_path / "boot.scr.emmc").exists()
    assert prepare_files(tmp_path).returncode == 0
    assert not (tmp_path / "boot.scr.emmc.otabak").exists()
    assert (tmp_path / "boot.scr.emmc").read_bytes() == (tmp_path / "ota.boot.cmd.scr").read_bytes()


def test_old_backup_mismatch(tmp_path):
    entry = tmp_path / "boot.scr.emmc"
    backup = tmp_path / "boot.scr.emmc.otabak"
    entry.write_bytes(b"current boot")
    backup.write_bytes(b"other boot")
    check = block("ota_check_pending_entry() {", "OTA_BOOT_ENTRY=/boot")
    result = bash(tmp_path, 'panic() { exit 1; }\n' + check + '\nota_check_pending_entry ./boot.scr.emmc', False)
    assert result.returncode and entry.read_bytes() == b"current boot" and backup.read_bytes() == b"other boot"


def test_unexpected_source_return(tmp_path):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    (tmp_path / "ota.update.cmd").write_text("true\n")
    trace = boot(tmp_path)
    assert "STOP HOLD flag=. code=2" in trace and "TRACE write_" not in trace


@pytest.mark.parametrize("command,flag,writes", [("if cvi_update; then true; else run otacmd; fi", ".", 0),
                                                ("run factory_boot", ".....", 3)])
def test_bootcmd_change_fails(tmp_path, command, flag, writes):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    trace = boot(tmp_path, reject_cmd=command)
    assert f"STOP HOLD flag={flag} code=8" in trace and "OTA UPDATE DONE" not in trace
    assert trace.count("TRACE write_user") == writes


def assert_no_flash(trace):
    assert all(action not in trace for action in ("TRACE write_", "TRACE sf_update", "OTA UPDATE DONE"))


@pytest.mark.parametrize("model", MODELS)
@pytest.mark.parametrize("fault,code", [("read:1", 1), ("read:2", 7)])
def test_prewrite_read_recovers_via_bootcmd(tmp_path, model, fault, code):
    package(tmp_path, model)
    generate(tmp_path, model)
    failed = boot(tmp_path, model, fault=fault)
    assert f"STOP RESET flag=. code={code} bootcmd=if cvi_update" in failed
    assert f"STATE first_read={code}@. fip_pending=0" in failed
    assert failed.split("OTA UPDATE ERROR")[1].count("LED error on") == code
    assert_no_flash(failed)
    # A process restart reloads only the saved environment. No interactive commands.
    resumed = boot(tmp_path, model, entry="bootcmd")
    assert f"STATE first_read={code}@. fip_pending=0" in resumed
    assert "TRACE cvi_update" in resumed and "OTA UPDATE DONE" in resumed
    assert resumed.count("TRACE write_user") == 3
    assert resumed.count("TRACE sf_update" if model in SPI else "TRACE write_boot0") == 2
    normal = boot(tmp_path, model, entry="bootcmd")
    assert "STOP SYSTEM" in normal and "TRACE read " not in normal
    assert_no_flash(normal)


@pytest.mark.parametrize("persist", ["", "0", "1"])
def test_persistent_read_error_polls_only_the_failed_read(tmp_path, persist):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    sector_fault = "sector:0x64"  # FIP staging sector
    entry = "first"
    if persist == "1":
        first = boot(tmp_path, fault=sector_fault)
        assert "STOP RESET flag=. code=7" in first
        assert_no_flash(first)
        original = (tmp_path / "snapshot").read_bytes()
        entry = "bootcmd"
    waiting = boot(tmp_path, entry=entry, fault=sector_fault, persist=persist, poll_cut="6")
    assert "STOP POWER_CUT flag=. code=7" in waiting
    assert "STATE first_read=7@. fip_pending=0" in waiting
    assert "STOP RESET" not in waiting and "TRACE save " not in waiting
    assert_no_flash(waiting)
    after_report = waiting.split("OTA UPDATE ERROR")[1]
    actions = [line for line in after_report.splitlines() if line.startswith("TRACE ")]
    assert actions == ["TRACE poll 5", "TRACE read user R 0x64 0x1"] * 5 + ["TRACE poll 5"]
    if persist == "1":
        assert (tmp_path / "snapshot").read_bytes() == original
    else:
        assert not (tmp_path / "snapshot").exists()
    # Two more failed reads, then the same read succeeds during this boot.
    recovered = boot(tmp_path, persist=persist, entry=entry, fault="read:2", also="read:3")
    assert recovered.count("TRACE poll 5") == 2 and "OTA UPDATE DONE" in recovered
    assert recovered.count("TRACE write_boot0") == 2 and recovered.count("TRACE write_user") == 3
    assert ("TRACE save " in recovered) == (persist == "1")


def test_retry_checkpoint_failure_never_resets(tmp_path):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    trace = boot(tmp_path, fault="read:2", also="save:2")
    assert "OTA read retry save failed" in trace and "STOP HOLD flag=. code=7" in trace
    assert "STOP RESET" not in trace
    assert_no_flash(trace)


def test_failed_retry_reset_holds_with_saved_diagnostic(tmp_path):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    failed = boot(tmp_path, fault="read:2", also="reset:1")
    assert "STOP HOLD flag=. code=7" in failed and failed.count("TRACE reset") == 1
    assert "STATE first_read=7@. fip_pending=0" in failed
    assert_no_flash(failed)
    assert "OTA UPDATE DONE" in boot(tmp_path, entry="bootcmd")


def test_script_read_after_fip_commit_never_arms_retry(tmp_path):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    interrupted = boot(tmp_path, power_cut="read:3")
    assert "STOP POWER_CUT flag=.. code=0" in interrupted
    assert interrupted.count("TRACE write_boot0") == 2
    failed = boot(tmp_path, entry="bootcmd", fault="read:1")
    assert "STOP HOLD flag=.. code=1" in failed and "STATE first_read= fip_pending=0" in failed
    assert "TRACE reset" not in failed and "TRACE poll" not in failed
    assert_no_flash(failed)
    held = boot(tmp_path, entry="bootcmd")
    assert "STOP HOLD flag=.. code=1" in held and "TRACE read " not in held
    assert_no_flash(held)


@pytest.mark.parametrize("model,operation", [("bm1684x", "sf_update"), ("cv84x6", "write_boot0")])
@pytest.mark.parametrize("cut", [True, False])
def test_incomplete_fip_is_not_automatically_replayed(tmp_path, model, operation, cut):
    package(tmp_path, model)
    generate(tmp_path, model)
    first = boot(tmp_path, model, **{"power_cut" if cut else "fault": operation + ":2"})
    assert first.count("TRACE " + operation) == 2 and "TRACE write_user" not in first
    assert ("STOP POWER_CUT" if cut else "STOP HOLD") in first
    snapshot = (tmp_path / "snapshot").read_bytes()
    for _ in range(2):
        rebooted = boot(tmp_path, model, entry="bootcmd")
        assert "STOP HOLD flag=." in rebooted and "fip_pending=1" in rebooted
        assert all(action not in rebooted for action in ("TRACE read ", "TRACE save ", "STOP RESET"))
        assert_no_flash(rebooted)
        assert (tmp_path / "snapshot").read_bytes() == snapshot


def test_incomplete_fip_without_persistence_holds_until_external_restart(tmp_path):
    package(tmp_path, "cv84x6")
    generate(tmp_path, "cv84x6")
    failed = boot(tmp_path, persist="0", fault="write_boot0:2")
    assert "STOP HOLD flag=. code=3" in failed and "fip_pending=1" in failed
    assert failed.count("TRACE write_boot0 ") == 2 and "TRACE write_user " not in failed
    assert "TRACE reset" not in failed and "TRACE save " not in failed
    assert not (tmp_path / "snapshot").exists()
    # An external reboot via the on-disk OTA entry loses all RAM diagnostics.
    restarted = boot(tmp_path, persist="0")
    assert restarted.count("TRACE write_boot0 ") == 2 and "OTA UPDATE DONE" in restarted
