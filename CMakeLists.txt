# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# QEMU-only fork of esp_wifi_collar: keeps the same firmware logic but
# replaces Wi-Fi with OpenCores Ethernet so it can run inside Espressif QEMU
# (no RF/PHY emulation). Real-hardware development must use the original
# project at ../esp_wifi_collar/. Do NOT flash this binary to a real device.
project(esp_wifi_collar_qemu)

