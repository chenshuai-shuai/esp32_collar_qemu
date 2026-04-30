# esp_wifi_collar_qemu — QEMU-only fork

This directory is a **virtual-machine-only** copy of `../esp_wifi_collar/`.
Its only purpose is to bring the firmware up inside Espressif QEMU
(`qemu-system-riscv32 -M esp32c3 ...`) so the conversation/dialog stack
can be exercised end-to-end without real hardware.

> Do **not** flash binaries built from this directory onto a physical
> ESP32-C3 board. Real-hardware development continues in the sibling
> `esp_wifi_collar/` project. Both projects intentionally diverge only on
> the QEMU bring-up surface listed below.

## What is different from the real-hardware project

1. **`main/Kconfig.projbuild`** — adds two QEMU-only switches (default `n`
   for safety even here):
   - `CONFIG_COLLAR_QEMU_BYPASS_ADC2_CALIBRATION`
   - `CONFIG_COLLAR_QEMU_OPENETH`
2. **`components/services/wifi_service.c`** — wrapped in
   `#if !CONFIG_COLLAR_QEMU_OPENETH ... #endif` so the original Wi-Fi service
   compiles only when the OpenETH shim is disabled.
3. **`components/services/wifi_service_openeth.c`** *(new file)* — provides the
   exact same 6 `wifi_service_*` public symbols, but bring-up is via the
   OpenCores Ethernet MAC + DP83848 PHY. It also publishes the same
   `KERNEL_TOPIC_WIFI_STATE` messages, so `conv_cli`'s `wifi_ready` flag
   flips on once DHCP gives us an IP (10.0.2.15 in QEMU user-mode networking).
4. **`components/services/CMakeLists.txt`** — adds `wifi_service_openeth.c`
   and the `esp_eth` requirement.
5. **`sdkconfig.qemu`** — turns on the two QEMU switches plus
   `CONFIG_ETH_USE_OPENETH=y`. Real-hardware project has *no* such file.
6. **`CMakeLists.txt`** — `project(esp_wifi_collar_qemu)` to keep build
   outputs and IDF artifacts visibly separated from the real project.

Nothing else in the firmware (`app_manager`, `dialog_*`, conversation client,
audio pipeline, …) is changed. New features must be developed in the real
project and copied here when QEMU bring-up is needed.

## Build

```
cd /home/csubuntu/Desktop/work/esp32/code/ESP32/esp_wifi_collar_qemu
export PATH="$HOME/.espressif/tools/qemu-riscv32/esp_develop_9.0.0_20240606/qemu/bin:$PATH"
idf.py -B build-qemu -DSDKCONFIG=sdkconfig.qemu reconfigure
idf.py -B build-qemu -DSDKCONFIG=sdkconfig.qemu build
```

## Run inside QEMU

```
idf.py -B build-qemu -DSDKCONFIG=sdkconfig.qemu qemu \
  --qemu-extra-args "-nographic -nic user,model=open_eth,hostfwd=tcp::5050-:5050"
```

Expected log progression:

- `main_task: Calling app_main()` (ADC2 startup constructor bypassed)
- `wifi_svc_qemu: QEMU OpenETH bring-up complete; waiting for DHCP lease...`
- `wifi_svc_qemu: Ethernet got IP: 10.0.2.15`
- `conv_cli: status: state=IDLE configured=1 wifi=1 ...`
- After an `ESP:CONV_START` console command the conv client moves to
  `CONNECTING` and opens the nghttp2 stream out via QEMU NAT.

## Syncing changes from the real project

Workflow when there is a fix in `../esp_wifi_collar/` that should also apply
under QEMU:

```
rsync -av --delete \
  --exclude '.git/' --exclude 'build/' --exclude 'build-qemu/' \
  --exclude 'sdkconfig' --exclude 'sdkconfig.qemu' \
  --exclude 'CMakeLists.txt' \
  --exclude 'main/Kconfig.projbuild' \
  --exclude 'components/services/wifi_service.c' \
  --exclude 'components/services/wifi_service_openeth.c' \
  --exclude 'components/services/CMakeLists.txt' \
  --exclude 'QEMU_README.md' \
  ../esp_wifi_collar/  ./
```

The excludes preserve every QEMU-only divergence listed above. Anything
else (dialog code, conversation client, audio, BSP, …) is overwritten
from the real project so the QEMU project never lags behind.
