# Trace generated hush scripts with Bash and model the U-Boot commands used by OTA.
# Every device access is a shell function. A new process models each power cycle.
declare -A calls=() names=()
media=unknown
setenv() {
    local key=$1
    shift
    if [[ "$key" == bootcmd && -v bootcmd && ${REJECT_BOOTCMD:-} == "$*" ]]; then return 1; fi
    names[$key]=1
    if (( $# )); then printf -v "$key" '%s' "$*"; else unset "$key"; fi
}
run() {
    local key
    for key; do
        if [[ ! -v "$key" ]]; then echo "undefined command: $key" >&2; return 1; fi
        eval "${!key}" || return 1
    done
}
action() {
    local kind=$1
    shift
    calls[$kind]=$(( ${calls[$kind]:-0} + 1 ))
    echo "TRACE $kind $*"
    if [[ ${POWER_CUT:-} == "$kind:${calls[$kind]}" ]]; then stop POWER_CUT; fi
    [[ "$FAIL_AT" != "$kind:${calls[$kind]}" && "$ALSO_FAIL" != "$kind:${calls[$kind]}" ]]
}
mmc() {
    local op=$1
    shift
    case "$op" in
        dev)
            if [[ "${2:-0}" == 1 ]]; then
                action select_boot0 "$@" || return 1
                media=boot0
            else
                action select_user "$@" || return 1
                media=user
            fi ;;
        read) action read "$media $*" && [[ "$FAIL_AT" != "sector:$2" ]] ;;
        write) action "write_$media" "$@" ;;
        *) return 1 ;;
    esac
}
sf() { local op=$1; shift; action "sf_$op" "$@"; }
unzip() { action unzip "$@"; }
source() { action source "$*" && builtin source ./ota.update.cmd; }
saveenv() {
    local key
    action save "$media $OTA_UPDATE_FLAG $LED_OTA_ERROR_FLAG" || return 1
    for key in "${!names[@]}"; do
        [[ ! -v "$key" ]] || printf 'setenv %s %q\n' "$key" "${!key}"
    done > snapshot
}
led() { echo "LED $*"; }
sleep() {
    if [[ $1 == 1 ]]; then stop HOLD; fi
    if [[ $1 == 5 ]]; then
        action poll "$1"
        if [[ ${POLL_CUT:-0} == "${calls[poll]}" ]]; then stop POWER_CUT; fi
    fi
}
reset() {
    action reset || return 1
    stop RESET
}
stop() {
    echo "STATE first_read=${ota_first_read:-} fip_pending=${ota_fip_pending:-}"
    echo "STOP $1 flag=${OTA_UPDATE_FLAG:-} code=${LED_OTA_ERROR_FLAG:-} bootcmd=$bootcmd"
    exit 0
}
bm_savelog() { action log "$media $*"; }
i2c() { true; }
cmp.b() { return 1; }
cvi_update() { echo "TRACE cvi_update"; return "$CVI_STATUS"; }

setenv factory_boot 'stop SYSTEM'
setenv bootcmd 'run factory_boot'
setenv ramdisk_addr_r R
setenv ramdisk_addr_b B
setenv scriptaddr S
setenv unzip_addr U
setenv chip_type "$MODEL"
setenv UBOOT_ENV_SUPPORT_OTA_ENABLE "$PERSIST"
if [[ -f snapshot ]]; then builtin source snapshot; fi
case "$ENTRY" in
    first) builtin source ./ota.boot.cmd ;;
    bootcmd) run bootcmd ;;
    retry) setenv LED_OTA_ERROR_FLAG 0; run otacmd ;;
    invalid) setenv OTA_UPDATE_FLAG bad; run otacmd ;;
esac
echo RETURNED
