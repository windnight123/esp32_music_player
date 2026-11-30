/*
 * wifi_manager.c - Wi-Fi Station 连接与断线重连
 */
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "nvs_flash.h"

#include "app_config.h"
#include "wifi_manager.h"

static const char *TAG = "wifi";

#define BIT_CONNECTED    BIT0
#define BIT_DISCONNECTED BIT1
#define BIT_STOP         BIT2

static EventGroupHandle_t s_eg;
static esp_netif_t       *s_netif;
static volatile bool      s_connected;
static volatile int       s_attempt;
static char               s_ip[16] = "0.0.0.0";

static esp_err_t nvs_init_once(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS needs erase (%s), re-initializing", esp_err_to_name(err));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "nvs_flash_erase failed");
        err = nvs_flash_init();
    }
    return err;
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "STA started, connecting to \"%s\" ...", APP_WIFI_SSID);
        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_connect failed: %s", esp_err_to_name(err));
            xEventGroupSetBits(s_eg, BIT_DISCONNECTED);
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *ev = (wifi_event_sta_disconnected_t *)data;
        s_connected = false;
        xEventGroupClearBits(s_eg, BIT_CONNECTED);
        xEventGroupSetBits(s_eg, BIT_DISCONNECTED);
        ESP_LOGW(TAG, "disconnected (reason=%d), retry task will reconnect",
                 ev ? ev->reason : -1);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_connected = true;
        s_attempt   = 0;
        xEventGroupClearBits(s_eg, BIT_DISCONNECTED);
        xEventGroupSetBits(s_eg, BIT_CONNECTED);
        ESP_LOGI(TAG, "got IP: %s, RSSI=%d dBm", s_ip, wifi_manager_get_rssi());
    }
}

static uint32_t backoff_ms(int attempt)
{
    uint32_t d = APP_WIFI_RECONNECT_MIN_MS;
    for (int i = 0; i < attempt && d < APP_WIFI_RECONNECT_MAX_MS; i++) {
        d <<= 1;
    }
    if (d > APP_WIFI_RECONNECT_MAX_MS) {
        d = APP_WIFI_RECONNECT_MAX_MS;
    }
    return d;
}

static void wifi_reconnect_task(void *arg)
{
    (void)arg;

    for (;;) {
        EventBits_t bits = xEventGroupWaitBits(s_eg, BIT_DISCONNECTED | BIT_STOP,
                                               pdTRUE, pdFALSE, portMAX_DELAY);
        if (bits & BIT_STOP) {
            break;
        }
        if (s_connected) {
            continue;
        }

        uint32_t wait = backoff_ms(s_attempt);
        ESP_LOGI(TAG, "reconnecting in %u ms (attempt %d)", (unsigned)wait, s_attempt + 1);
        vTaskDelay(pdMS_TO_TICKS(wait));

        esp_err_t err = esp_wifi_connect();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "reconnect call failed: %s", esp_err_to_name(err));
        }
        s_attempt++;
    }

    ESP_LOGI(TAG, "reconnect task stopped");
    vTaskDelete(NULL);
}

esp_err_t wifi_manager_init(void)
{
    if (s_eg != NULL) {
        return ESP_OK;  /* 已初始化 */
    }

    s_eg = xEventGroupCreate();
    if (s_eg == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_RETURN_ON_ERROR(nvs_init_once(), TAG, "NVS init failed");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");

    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(err, TAG, "event loop create failed");
    }

    s_netif = esp_netif_create_default_wifi_sta();
    if (s_netif == NULL) {
        ESP_LOGE(TAG, "esp_netif_create_default_wifi_sta failed");
        return ESP_FAIL;
    }
    esp_netif_set_hostname(s_netif, "esp32-music");

    wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "esp_wifi_init failed");

    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                   wifi_event_handler, NULL),
                        TAG, "register WIFI_EVENT failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                   wifi_event_handler, NULL),
                        TAG, "register IP_EVENT failed");

    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG,
                        "esp_wifi_set_storage failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set STA mode failed");

    wifi_config_t wifi_cfg = {0};
    size_t ssid_len = strlen(APP_WIFI_SSID);
    size_t pass_len = strlen(APP_WIFI_PASSWORD);
    if (ssid_len == 0 || ssid_len > sizeof(wifi_cfg.sta.ssid)) {
        ESP_LOGE(TAG, "APP_WIFI_SSID invalid (len=%u)", (unsigned)ssid_len);
        return ESP_ERR_INVALID_ARG;
    }
    if (pass_len > sizeof(wifi_cfg.sta.password)) {
        ESP_LOGE(TAG, "APP_WIFI_PASSWORD too long (%u)", (unsigned)pass_len);
        return ESP_ERR_INVALID_ARG;
    }
    memcpy(wifi_cfg.sta.ssid, APP_WIFI_SSID, ssid_len);
    memcpy(wifi_cfg.sta.password, APP_WIFI_PASSWORD, pass_len);
    /* 本地热点场景：阈值放宽到 OPEN，避免 WPA2/WPA3 混合热点被拒；
     * PMF capable 但非必需，兼容未启用 PMF 的 Windows 热点。 */
    wifi_cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    wifi_cfg.sta.pmf_cfg.capable    = true;
    wifi_cfg.sta.pmf_cfg.required   = false;
    wifi_cfg.sta.sae_pwe_h2e        = WPA3_SAE_PWE_BOTH;

    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wifi_cfg), TAG,
                        "esp_wifi_set_config failed");

    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");

    /* 保持默认 11b/g/n/ax 能力；不强制 11b/g，避免关闭 11n 导致吞吐/关联异常。 */

    /* 流式音频对延迟敏感，关闭 Wi-Fi 省电（必须在 start 之后调用）。 */
    esp_err_t ps_err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (ps_err != ESP_OK) {
        ESP_LOGW(TAG, "disable Wi-Fi PS failed: %s", esp_err_to_name(ps_err));
    }

    BaseType_t ok = xTaskCreatePinnedToCore(wifi_reconnect_task, "wifi_reconn",
                                            APP_STACK_WIFI, NULL, APP_PRIO_WIFI,
                                            NULL, APP_CORE_0);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "create reconnect task failed");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Wi-Fi init done, target SSID=\"%s\"", APP_WIFI_SSID);
    return ESP_OK;
}

esp_err_t wifi_manager_wait_connected(uint32_t timeout_ms)
{
    if (s_eg == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    EventBits_t bits = xEventGroupWaitBits(s_eg, BIT_CONNECTED, pdFALSE, pdTRUE,
                                           pdMS_TO_TICKS(timeout_ms));
    if (bits & BIT_CONNECTED) {
        return ESP_OK;
    }
    return ESP_ERR_TIMEOUT;
}

bool wifi_manager_is_connected(void)
{
    return s_connected;
}

const char *wifi_manager_get_ip(void)
{
    return s_ip;
}

int8_t wifi_manager_get_rssi(void)
{
    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        return ap.rssi;
    }
    return 0;
}