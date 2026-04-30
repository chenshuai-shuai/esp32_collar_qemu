/*
 * QEMU-only network bring-up for the ESP32-C3 firmware.
 *
 * Espressif QEMU does not emulate Wi-Fi RF/PHY, so wifi_service.c (which uses
 * esp_wifi_*) cannot associate to an AP. The QEMU "esp32c3" machine instead
 * exposes an OpenCores 10/100 Ethernet NIC ("-nic user,model=open_eth"),
 * which esp_eth can drive via esp_eth_mac_new_openeth() + DP83848 PHY.
 *
 * This file is the *shim* that, when CONFIG_COLLAR_QEMU_OPENETH=y, replaces
 * the real Wi-Fi service with an Ethernet-backed netif. It exports the exact
 * same 6 public symbols as wifi_service.c so the rest of the firmware
 * (app_manager, dialog stack, conversation client) compiles unchanged. It
 * also publishes the same KERNEL_TOPIC_WIFI_STATE messages so conv_cli's
 * "wifi_ready" flag flips on once we have an IP.
 *
 * Real hardware builds (CONFIG_COLLAR_QEMU_OPENETH=n) skip this file entirely
 * and use wifi_service.c instead.
 */

#include "sdkconfig.h"

#if CONFIG_COLLAR_QEMU_OPENETH

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_err.h"
#include "esp_eth.h"
#include "esp_eth_mac_openeth.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"

#include "lwip/inet.h"

#include "kernel/kernel_msgbus.h"
#include "services/wifi_service.h"

/*
 * Use the same log tag as the real wifi_service.c ("wifi_svc"). The shared
 * log policy in platform_hal/log_control.c whitelists "wifi_svc" at INFO
 * while pushing "*" to WARN; by reusing that tag the QEMU netif lifecycle
 * (start / link up / got IP / failed) prints under exactly the same
 * filter rules as the real-hardware Wi-Fi service. The "(QEMU OpenETH)"
 * marker stays in every message body so logs are still distinguishable.
 */
static const char *TAG = "wifi_svc";

typedef struct {
    bool initialized;
    bool eth_started;
    bool got_ip;
    char ip[16];
    esp_eth_handle_t eth_handle;
    esp_eth_mac_t *mac;
    esp_eth_phy_t *phy;
    esp_eth_netif_glue_handle_t glue;
    esp_netif_t *eth_netif;
} qemu_net_state_t;

static qemu_net_state_t s_net;

static esp_err_t qemu_net_publish_state(kernel_wifi_state_t state)
{
    const kernel_msg_t msg = {
        .topic = KERNEL_TOPIC_WIFI_STATE,
        .source = KERNEL_SOURCE_SERVICE,
        .value = (uint32_t)state,
        .timestamp_us = esp_timer_get_time(),
    };
    return kernel_msgbus_publish(&msg, pdMS_TO_TICKS(10));
}

static void qemu_net_format_ip(esp_ip4_addr_t ip, char *out, size_t out_len)
{
    if (out_len == 0U) return;
    inet_ntoa_r(ip.addr, out, out_len);
}

static void qemu_net_eth_event_handler(void *arg, esp_event_base_t event_base,
                                       int32_t event_id, void *event_data)
{
    (void)arg; (void)event_data;
    if (event_base != ETH_EVENT) return;

    switch (event_id) {
    case ETHERNET_EVENT_CONNECTED:
        ESP_LOGI(TAG, "Ethernet link up (QEMU open_eth)");
        (void)qemu_net_publish_state(KERNEL_WIFI_STATE_CONNECTED);
        break;
    case ETHERNET_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "Ethernet link down");
        s_net.got_ip = false;
        s_net.ip[0] = '\0';
        (void)qemu_net_publish_state(KERNEL_WIFI_STATE_DISCONNECTED);
        break;
    case ETHERNET_EVENT_START:
        ESP_LOGI(TAG, "Ethernet driver started");
        (void)qemu_net_publish_state(KERNEL_WIFI_STATE_CONNECTING);
        break;
    case ETHERNET_EVENT_STOP:
        ESP_LOGW(TAG, "Ethernet driver stopped");
        (void)qemu_net_publish_state(KERNEL_WIFI_STATE_DISCONNECTED);
        break;
    default:
        break;
    }
}

static void qemu_net_ip_event_handler(void *arg, esp_event_base_t event_base,
                                      int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base != IP_EVENT || event_id != IP_EVENT_ETH_GOT_IP) return;
    const ip_event_got_ip_t *event = (const ip_event_got_ip_t *)event_data;
    s_net.got_ip = true;
    qemu_net_format_ip(event->ip_info.ip, s_net.ip, sizeof(s_net.ip));
    ESP_LOGI(TAG, "Ethernet got IP: %s (QEMU NAT, default GW reachable)", s_net.ip);
    (void)qemu_net_publish_state(KERNEL_WIFI_STATE_GOT_IP);
}

/*
 * Mirror real wifi_service_start() failure semantics: if any step fails we
 * publish KERNEL_WIFI_STATE_FAILED so cloud_service / conversation_client
 * leave their "wait_wifi" idle state and surface an error path identical to
 * real hardware. Without this, an OpenETH bring-up failure would silently
 * stall the dialog stack in QEMU.
 */
#define QEMU_NET_FAIL(reason_fmt, ...) do {                                    \
        ESP_LOGE(TAG, "wifi_service_start failed: " reason_fmt, ##__VA_ARGS__);\
        (void)qemu_net_publish_state(KERNEL_WIFI_STATE_FAILED);                \
    } while (0)

esp_err_t wifi_service_start(void)
{
    if (s_net.initialized) return ESP_OK;

    (void)qemu_net_publish_state(KERNEL_WIFI_STATE_STARTING);

    esp_err_t ret = esp_netif_init();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        QEMU_NET_FAIL("esp_netif_init=0x%x", ret);
        return ret;
    }

    ret = esp_event_loop_create_default();
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        QEMU_NET_FAIL("esp_event_loop_create_default=0x%x", ret);
        return ret;
    }

    /* Default Ethernet netif (DHCP client enabled by default). QEMU's
     * user-mode networking hands us 10.0.2.15/24 with NAT to the host. */
    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    s_net.eth_netif = esp_netif_new(&netif_cfg);
    if (s_net.eth_netif == NULL) {
        QEMU_NET_FAIL("esp_netif_new returned NULL");
        return ESP_FAIL;
    }

    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    /* Match esp-idf example: tighten autoneg for QEMU. */
    phy_config.autonego_timeout_ms = 100;
    /* DP83848 SMI default address inside QEMU's openeth model is 1. */
    phy_config.phy_addr = 1;
    phy_config.reset_gpio_num = -1;

    s_net.mac = esp_eth_mac_new_openeth(&mac_config);
    if (s_net.mac == NULL) {
        QEMU_NET_FAIL("esp_eth_mac_new_openeth returned NULL");
        return ESP_FAIL;
    }
    s_net.phy = esp_eth_phy_new_dp83848(&phy_config);
    if (s_net.phy == NULL) {
        QEMU_NET_FAIL("esp_eth_phy_new_dp83848 returned NULL");
        return ESP_FAIL;
    }

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(s_net.mac, s_net.phy);
    ret = esp_eth_driver_install(&eth_cfg, &s_net.eth_handle);
    if (ret != ESP_OK) {
        QEMU_NET_FAIL("esp_eth_driver_install=0x%x", ret);
        return ret;
    }

    s_net.glue = esp_eth_new_netif_glue(s_net.eth_handle);
    ret = esp_netif_attach(s_net.eth_netif, s_net.glue);
    if (ret != ESP_OK) {
        QEMU_NET_FAIL("esp_netif_attach=0x%x", ret);
        return ret;
    }

    ret = esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID,
                                     &qemu_net_eth_event_handler, NULL);
    if (ret != ESP_OK) {
        QEMU_NET_FAIL("register ETH_EVENT handler=0x%x", ret);
        return ret;
    }
    ret = esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP,
                                     &qemu_net_ip_event_handler, NULL);
    if (ret != ESP_OK) {
        QEMU_NET_FAIL("register IP_EVENT_ETH_GOT_IP handler=0x%x", ret);
        return ret;
    }

    ret = esp_eth_start(s_net.eth_handle);
    if (ret != ESP_OK) {
        QEMU_NET_FAIL("esp_eth_start=0x%x", ret);
        return ret;
    }
    s_net.eth_started = true;
    s_net.initialized = true;

    ESP_LOGI(TAG, "QEMU OpenETH bring-up complete; waiting for DHCP lease...");
    return ESP_OK;
}

esp_err_t wifi_service_request_reprovision(void)
{
    /* No portal/SoftAP under QEMU; ignore. */
    ESP_LOGI(TAG, "reprovision request ignored (QEMU OpenETH has no portal)");
    return ESP_OK;
}

esp_err_t wifi_service_set_realtime_mode(bool enabled)
{
    /* No power-save knobs apply on the OpenETH virtual NIC; just log. */
    ESP_LOGI(TAG, "Realtime mode -> %s (no-op on QEMU OpenETH)", enabled ? "on" : "off");
    return ESP_OK;
}

void wifi_service_log_status(void)
{
    if (!s_net.initialized) {
        ESP_LOGI(TAG, "Wi-Fi(QEMU OpenETH) status: initialized=no");
        return;
    }
    ESP_LOGI(TAG, "Wi-Fi(QEMU OpenETH) status: state=%s ip=%s",
             s_net.got_ip ? "got_ip" : (s_net.eth_started ? "connecting" : "idle"),
             s_net.ip[0] ? s_net.ip : "-");
}

bool wifi_service_sta_ready(void)
{
    return s_net.initialized && s_net.got_ip;
}

const char *wifi_service_sta_ip(void)
{
    if (!s_net.initialized || !s_net.got_ip || s_net.ip[0] == '\0') return "";
    return s_net.ip;
}

size_t wifi_service_sta_ip_copy(char *out, size_t out_len)
{
    if (out == NULL || out_len == 0U) return 0U;
    if (!s_net.initialized || !s_net.got_ip || s_net.ip[0] == '\0') {
        out[0] = '\0';
        return 0U;
    }
    return strlcpy(out, s_net.ip, out_len);
}

#endif /* CONFIG_COLLAR_QEMU_OPENETH */
