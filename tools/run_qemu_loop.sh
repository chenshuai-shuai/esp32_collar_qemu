#!/usr/bin/env bash
# Run the QEMU image with user-mode networking and capture log.
#
# Drives the dialog loop end-to-end: wifi_ready -> CONV_START -> uplink ->
# audio_complete/turn_max -> CONV_STOP -> EndConversation -> repeat, for
# QEMU_USER_ROUNDS_TARGET sessions (currently 10). The wrapper now waits
# for the firmware to actually finish those 10 sessions instead of using
# a fixed wall-clock timeout that would chop the run mid-session.
#
# Usage:
#   tools/run_qemu_loop.sh                     # default: wait for "ALL N rounds done"
#   tools/run_qemu_loop.sh until-done          # explicit
#   tools/run_qemu_loop.sh until-done <max_s>  # safety hard-cap (default 1800s)
#   tools/run_qemu_loop.sh forever             # never auto-kill QEMU (Ctrl-C to stop)
#   tools/run_qemu_loop.sh <duration_seconds>  # legacy: kill after N seconds
#   any mode:  add a trailing path to override the log file location.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${ROOT}/build-qemu"

MODE="until-done"
HARD_CAP="${QEMU_LOOP_HARD_CAP_S:-1800}"   # 30 min safety cap
LOG="/tmp/qemu_loop.log"

# Parse args (very small, positional).
if [ $# -ge 1 ]; then
    case "$1" in
        until-done)
            MODE="until-done"
            if [ $# -ge 2 ] && [[ "$2" =~ ^[0-9]+$ ]]; then
                HARD_CAP="$2"
                shift
            fi
            shift
            ;;
        forever)
            MODE="forever"
            shift
            ;;
        ''|*[!0-9]*)
            ;;
        *)
            MODE="duration"
            DURATION="$1"
            shift
            ;;
    esac
fi
if [ $# -ge 1 ] && [ -n "$1" ]; then
    LOG="$1"
fi

# Pick the newest qemu-system-riscv32 we can find. We sort by the date
# embedded in the path so that 9.2.2_20260417 (esp-develop release that
# fixes the esp32c3 systimer/INTC vCPU-wedge wedged in 9.0.0_20240606)
# always wins over any older sibling install. Set QEMU_BIN to override.
QEMU="${QEMU_BIN:-$(find "$HOME/.espressif/tools/qemu-riscv32" -name qemu-system-riscv32 -executable 2>/dev/null | sort -r | head -1)}"
[ -x "${QEMU}" ] || { echo "qemu-system-riscv32 not found"; exit 2; }
case "$("${QEMU}" --version 2>/dev/null | head -1)" in
    *esp_develop_9.0.0_20240606*)
        echo "WARNING: using ${QEMU}"
        echo "         this build has the esp32c3 systimer/INTC bug that wedges"
        echo "         the vCPU 12-25s into the run. Install esp-develop-9.2.2-20260417 or later"
        echo "         (see docs/QEMU_SINGLE_SESSION_10_ROUNDS_PLAN.md Step 1)."
        ;;
esac

cd "${BUILD}"
rm -f "${LOG}"

# Re-merge qemu_flash.bin from the latest app/bootloader/partition images
# whenever the application binary is newer than the merged flash blob.
# Without this step, idf.py build only rewrites esp_wifi_collar_qemu.bin
# and QEMU silently keeps booting the old qemu_flash.bin (we wasted two
# 50-round QEMU runs on 2026-04-30 chasing a "fix" that wasn't actually
# loaded). DO NOT remove this guard.
if [ ! -f qemu_flash.bin ] || [ esp_wifi_collar_qemu.bin -nt qemu_flash.bin ]; then
    echo "qemu_flash.bin out of date -> re-merging from latest binaries"
    python -m esptool --chip esp32c3 merge_bin \
        --output qemu_flash.bin \
        --fill-flash-size 2MB \
        --flash_mode dio --flash_size 2MB --flash_freq 80m \
        0x0      bootloader/bootloader.bin \
        0x8000   partition_table/partition-table.bin \
        0x10000  esp_wifi_collar_qemu.bin >/dev/null
fi
case "${MODE}" in
    until-done) echo "Running QEMU until 'ALL N rounds done' (hard cap ${HARD_CAP}s), log -> ${LOG}";;
    forever)    echo "Running QEMU forever (Ctrl-C to stop), log -> ${LOG}";;
    duration)   echo "Running QEMU for ${DURATION}s, log -> ${LOG}";;
esac

# Important: -serial file:LOG keeps QEMU's serial chardev independent of the
# wrapper's stdio. Earlier we used -serial mon:stdio + redirect; that
# multiplexes monitor + serial onto a single host pipe and back-pressures
# the vCPU thread the moment the firmware logs heavily, causing what looks
# like a full-system freeze (HB heartbeat dies along with everything else).
# DO NOT switch back to mon:stdio in this script.
"${QEMU}" \
    -nographic \
    -machine esp32c3 \
    -drive file=qemu_flash.bin,if=mtd,format=raw \
    -drive file=qemu_efuse.bin,if=none,format=raw,id=efuse \
    -global driver=nvram.esp32c3.efuse,property=drive,value=efuse \
    -nic user,model=open_eth,id=u1 \
    -serial "file:${LOG}" \
    > /dev/null 2>&1 &
QPID=$!

cleanup() {
    kill -TERM "${QPID}" 2>/dev/null || true
    sleep 2
    kill -KILL "${QPID}" 2>/dev/null || true
}
trap cleanup INT TERM

case "${MODE}" in
    until-done)
        START=$(date +%s)
        DONE_PATTERN='ALL [0-9]+ rounds done'
        while true; do
            if ! kill -0 "${QPID}" 2>/dev/null; then
                echo "QEMU exited unexpectedly after $(( $(date +%s) - START ))s"
                break
            fi
            if [ -s "${LOG}" ] && grep -Eq "${DONE_PATTERN}" "${LOG}"; then
                ELAPSED=$(( $(date +%s) - START ))
                echo "Detected '${DONE_PATTERN}' at +${ELAPSED}s; stopping QEMU."
                break
            fi
            ELAPSED=$(( $(date +%s) - START ))
            if [ "${ELAPSED}" -ge "${HARD_CAP}" ]; then
                echo "WARNING: hard cap ${HARD_CAP}s reached without 'ALL N rounds done'; stopping QEMU."
                break
            fi
            sleep 1
        done
        cleanup
        ;;
    forever)
        wait "${QPID}" || true
        ;;
    duration)
        sleep "${DURATION}" || true
        cleanup
        ;;
esac

echo
echo "=== QEMU run summary (last $(wc -l <"${LOG}") lines total) ==="
echo "  log: ${LOG}"
echo "--- milestones ---"
grep -nE "wifi_svc:|qemu_user:|dlg_orch:|conv-state|peer SETTINGS|nghttp2 stream opened|nghttp2 stream closed|EndConversation|audio_complete|server_ended|abort|>>> CONV_START|>>> CONV_STOP|safety-net|ALL .* rounds done" "${LOG}" | head -200 || true
echo "--- counts ---"
printf '  CONV_START seen   = %s\n' "$(grep -c '>>> CONV_START' "${LOG}" || true)"
printf '  CONV_STOP seen    = %s\n' "$(grep -c '>>> CONV_STOP' "${LOG}" || true)"
printf '  peer SETTINGS     = %s\n' "$(grep -c 'peer SETTINGS' "${LOG}" || true)"
printf '  audio_complete    = %s\n' "$(grep -c 'audio_complete' "${LOG}" || true)"
printf '  end-rpc OK        = %s\n' "$(grep -c 'end-rpc result: OK' "${LOG}" || true)"
printf '  end-rpc FAIL      = %s\n' "$(grep -c 'end-rpc result: FAIL' "${LOG}" || true)"
printf '  safety-net End    = %s\n' "$(grep -c 'safety-net EndConversation' "${LOG}" || true)"
printf '  uplink wire chunks= %s\n' "$(grep -c 'uplink wire' "${LOG}" || true)"
printf '  ALL-rounds-done   = %s\n' "$(grep -Ec 'ALL [0-9]+ rounds done' "${LOG}" || true)"
echo "--- tail ---"
tail -20 "${LOG}"
