/* ESP32 network backend — Wi-Fi STA bring-up.
 *
 * Brings the data-plane network up so the transport can connect: initialize the
 * TCP/IP stack (esp_netif) and the default event loop, start Wi-Fi in station
 * mode with the configured SSID/password, and block until an IP is assigned
 * (or time out). This is intentionally separate from the transport — see
 * sudonit/hal/net.h.
 *
 * Security: the Wi-Fi password is never logged. Only the SSID and a (set)/(unset)
 * marker are printed; the obtained IP is logged on success.
 */
#include "sudonit/hal/net.h"

#include <string.h>

#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#include "sudonit/log.h"

static const char *TAG = "net_esp";

/* Connection lifecycle, signalled from the Wi-Fi/IP event handler. */
#define NET_CONNECTED_BIT BIT0
#define NET_FAILED_BIT    BIT1
#define NET_MAX_RETRY     5
#define NET_TIMEOUT_MS    15000

static EventGroupHandle_t s_net_events;
static int s_retries;
static esp_netif_t *s_netif;
static int s_inited;           /* one-time stack/driver init done */
static volatile int s_started; /* Wi-Fi should be up; read by the event task */

static void net_event_handler(void *arg, esp_event_base_t base, int32_t id,
                              void *data) {
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_net_events, NET_CONNECTED_BIT);
        if (!s_started) {
            return; /* we are the ones stopping it */
        }
        if (s_retries < NET_MAX_RETRY) {
            ++s_retries;
            SD_LOGW(TAG, "Wi-Fi disconnected; retry %d/%d", s_retries, NET_MAX_RETRY);
            esp_wifi_connect();
        } else {
            xEventGroupSetBits(s_net_events, NET_FAILED_BIT);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        SD_LOGI(TAG, "got IP " IPSTR, IP2STR(&event->ip_info.ip));
        s_retries = 0;
        xEventGroupSetBits(s_net_events, NET_CONNECTED_BIT);
    }
}

/* One-time setup of the TCP/IP stack and the Wi-Fi driver. Safe to call again
 * after a partial failure: each step tolerates having been done already. */
static sd_err_t net_init_once(void) {
    if (s_inited) {
        return SD_OK;
    }
    if (!s_net_events && !(s_net_events = xEventGroupCreate())) {
        return SD_ERR_NO_MEM;
    }
    if (esp_netif_init() != ESP_OK) {
        return SD_ERR_IO;
    }
    esp_err_t e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) { /* INVALID_STATE: exists */
        return SD_ERR_IO;
    }
    if (!s_netif && !(s_netif = esp_netif_create_default_wifi_sta())) {
        return SD_ERR_IO;
    }
    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&init_cfg) != ESP_OK) {
        return SD_ERR_IO;
    }
    if (esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, net_event_handler,
                                   NULL) != ESP_OK ||
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, net_event_handler,
                                   NULL) != ESP_OK) {
        return SD_ERR_IO;
    }
    s_inited = 1;
    return SD_OK;
}

sd_err_t sd_net_start(const sd_config_t *cfg) {
    if (!cfg) {
        return SD_ERR_INVALID;
    }
    if (cfg->wifi_ssid[0] == '\0') {
        SD_LOGE(TAG, "no Wi-Fi SSID configured — provision before starting network");
        return SD_ERR_INVALID;
    }
    if (s_started) {
        if (xEventGroupGetBits(s_net_events) & NET_CONNECTED_BIT) {
            return SD_OK;
        }
        sd_net_stop(); /* link was lost for good: start over */
    }

    SD_LOGI(TAG, "starting Wi-Fi STA: ssid=%s password=%s", cfg->wifi_ssid,
            cfg->wifi_password[0] ? "(set)" : "(unset)");

    sd_err_t err = net_init_once();
    if (err != SD_OK) {
        return err;
    }

    wifi_config_t wifi_cfg;
    memset(&wifi_cfg, 0, sizeof(wifi_cfg));
    /* config.h caps ssid<=32 and password<=63 (plus NUL), matching 802.11 and
     * the wifi_config_t field sizes, so these copies cannot overflow. */
    strncpy((char *)wifi_cfg.sta.ssid, cfg->wifi_ssid, sizeof(wifi_cfg.sta.ssid) - 1);
    strncpy((char *)wifi_cfg.sta.password, cfg->wifi_password,
            sizeof(wifi_cfg.sta.password) - 1);

    xEventGroupClearBits(s_net_events, NET_CONNECTED_BIT | NET_FAILED_BIT);
    s_retries = 0;
    s_started = 1;
    if (esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK ||
        esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg) != ESP_OK ||
        esp_wifi_start() != ESP_OK) {
        sd_net_stop();
        return SD_ERR_IO;
    }

    /* Block until connected, failed, or timed out. */
    EventBits_t bits = xEventGroupWaitBits(
        s_net_events, NET_CONNECTED_BIT | NET_FAILED_BIT, pdFALSE, pdFALSE,
        pdMS_TO_TICKS(NET_TIMEOUT_MS));

    if (bits & NET_CONNECTED_BIT) {
        return SD_OK;
    }
    SD_LOGE(TAG, "Wi-Fi did not connect (%s)",
            (bits & NET_FAILED_BIT) ? "auth/assoc failed" : "timeout");
    sd_net_stop(); /* so the next sd_net_start really tries again */
    return SD_ERR_IO;
}

void sd_net_stop(void) {
    if (!s_started) {
        return;
    }
    s_started = 0; /* first: the disconnect below must not trigger a reconnect */
    esp_wifi_disconnect();
    esp_wifi_stop();
    xEventGroupClearBits(s_net_events, NET_CONNECTED_BIT);
}

const char *sd_net_backend(void) {
    return "esp32";
}
