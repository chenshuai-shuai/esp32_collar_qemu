#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IDF_PY="${IDF_PY:-idf.py}"

find_qemu() {
    if command -v qemu-system-riscv32 >/dev/null 2>&1; then
        command -v qemu-system-riscv32
        return
    fi

    find "${HOME}/.espressif" -type f -path '*/qemu-riscv32/*/bin/qemu-system-riscv32' 2>/dev/null | sort -r | head -n 1
}

QEMU_BIN="${QEMU_BIN:-$(find_qemu)}"
if [[ -z "${QEMU_BIN}" || ! -x "${QEMU_BIN}" ]]; then
    echo "No qemu-system-riscv32 found." >&2
    echo "Install Espressif qemu-riscv32, then rerun this script." >&2
    exit 2
fi

if ! "${QEMU_BIN}" -machine help | grep -q '^esp32c3\b'; then
    echo "The qemu-system-riscv32 on PATH is not Espressif's ESP32-C3 emulator:" >&2
    echo "  ${QEMU_BIN}" >&2
    echo >&2
    echo "It must list machine 'esp32c3'. The generic distro QEMU cannot run this firmware." >&2
    exit 3
fi

export PATH="$(dirname "${QEMU_BIN}"):${PATH}"
cd "${ROOT_DIR}"

echo "Using QEMU: ${QEMU_BIN}"
echo "Building and running the exact ESP32-C3 firmware image via idf.py qemu..."
exec "${IDF_PY}" qemu --qemu-extra-args "-nographic"
