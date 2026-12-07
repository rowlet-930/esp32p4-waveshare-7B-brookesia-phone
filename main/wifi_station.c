#include "wifi_station.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "phone_ota.h"
#include "sdkconfig.h"

static const char *TAG = "phone_wifi";
static const char *PROFILE_NAMESPACE = "phone_wifi";
static const char *PROFILE_KEY = "station";
static const int RETRY_MS = 5000;
static const int TRIAL_MS = 25000;
static const int AUTO_PROFILE_MS = 15000;

typedef struct {
    char ssid[33];
    char password[65];
} profile_t;

typedef struct {
    profile_t profile;
    TickType_t started;
    TickType_t last_connect;
    bool configured;
    bool manual;
    bool accept_ip;
    bool connected;
} connection_t;

typedef enum { JOIN, SCAN, DISCONNECTED, GOT_IP, LOST_IP } message_type_t;

typedef struct {
    message_type_t type;
    union {
        profile_t profile;
        esp_netif_ip_info_t ip;
        uint8_t disconnect_reason;
    };
} message_t;

static QueueHandle_t inbox;
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static wifi_station_status_t status;

void wifi_station_get_status(wifi_station_status_t *out)
{
    portENTER_CRITICAL(&status_lock);
    *out = status;
    portEXIT_CRITICAL(&status_lock);
}

static void set_connection(wifi_station_state_t state, const char *ssid)
{
    portENTER_CRITICAL(&status_lock);
    status.state = state;
    memcpy(status.ssid, ssid, strlen(ssid) + 1);
    status.ip[0] = '\0';
    status.rssi = -127;
    status.save_failed = false;
    portEXIT_CRITICAL(&status_lock);
}

static bool valid_profile(const profile_t *profile)
{
    size_t ssid_len = strnlen(profile->ssid, sizeof(profile->ssid));
    size_t password_len = strnlen(profile->password, sizeof(profile->password));
    return ssid_len > 0 && ssid_len <= 32 &&
           (password_len == 0 || (password_len >= 8 && password_len <= 64));
}

static bool same_profile(const profile_t *a, const profile_t *b)
{
    return strcmp(a->ssid, b->ssid) == 0 && strcmp(a->password, b->password) == 0;
}

esp_err_t wifi_station_connect(const char *ssid, const char *password)
{
    message_t message = {.type = JOIN};
    if (strlcpy(message.profile.ssid, ssid, sizeof(message.profile.ssid)) >= sizeof(message.profile.ssid) ||
            strlcpy(message.profile.password, password, sizeof(message.profile.password)) >= sizeof(message.profile.password) ||
            !valid_profile(&message.profile)) {
        return ESP_ERR_INVALID_ARG;
    }
    return inbox && xQueueSend(inbox, &message, 0) == pdTRUE ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t wifi_station_scan(void)
{
    const message_t message = {.type = SCAN};
    return inbox && xQueueSend(inbox, &message, 0) == pdTRUE ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static profile_t load_saved_profile(void)
{
    nvs_handle_t handle;
    profile_t saved = {0};
    if (nvs_open(PROFILE_NAMESPACE, NVS_READONLY, &handle) == ESP_OK) {
        size_t size = sizeof(saved);
        esp_err_t err = nvs_get_blob(handle, PROFILE_KEY, &saved, &size);
        nvs_close(handle);
        if (err == ESP_OK && size == sizeof(saved) && valid_profile(&saved)) {
            ESP_LOGI(TAG, "Loaded saved Wi-Fi profile");
            return saved;
        }
    }
    return (profile_t){0};
}

static esp_err_t save_profile(const profile_t *profile)
{
    nvs_handle_t handle;
    ESP_RETURN_ON_ERROR(nvs_open(PROFILE_NAMESPACE, NVS_READWRITE, &handle), TAG, "Open Wi-Fi profile");
    esp_err_t err = nvs_set_blob(handle, PROFILE_KEY, profile, sizeof(*profile));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

static void on_network_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    message_t message;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        message = (message_t){.type = DISCONNECTED, .disconnect_reason = ((wifi_event_sta_disconnected_t *)data)->reason};
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        message = (message_t){.type = GOT_IP, .ip = ((ip_event_got_ip_t *)data)->ip_info};
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        message = (message_t){.type = LOST_IP};
    } else {
        return;
    }
    if (xQueueSend(inbox, &message, 0) != pdTRUE) {
        ESP_LOGW(TAG, "Network event queue is full");
    }
}

static esp_err_t init_station(void)
{
    esp_err_t nvs_err = nvs_flash_init();
    if (nvs_err == ESP_ERR_NVS_NO_FREE_PAGES || nvs_err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS requires erase (%s); erasing", esp_err_to_name(nvs_err));
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "Erase NVS");
        nvs_err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(nvs_err, TAG, "Initialize NVS");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Initialize network interface");
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_ERR_INVALID_STATE) {
        ESP_RETURN_ON_ERROR(err, TAG, "Create default event loop");
    }
    if (esp_netif_create_default_wifi_sta() == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "Initialize Hosted Wi-Fi");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "Set Wi-Fi storage");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "Set station mode");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_network_event, NULL),
                        TAG, "Register IP events");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, on_network_event, NULL),
                        TAG, "Register disconnect event");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Start station");
    err = esp_wifi_set_ps(WIFI_PS_NONE);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "Wi-Fi modem sleep disabled");
    } else {
        ESP_LOGW(TAG, "Disable Wi-Fi modem sleep failed: %s", esp_err_to_name(err));
    }
    return ESP_OK;
}

static esp_err_t configure_profile(const profile_t *profile)
{
    wifi_config_t config = {
        .sta = {
            .threshold.authmode = profile->password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
            .sae_pwe_h2e = WPA3_SAE_PWE_BOTH,
        },
    };
    memcpy(config.sta.ssid, profile->ssid, strlen(profile->ssid));
    memcpy(config.sta.password, profile->password, strlen(profile->password));
    return esp_wifi_set_config(WIFI_IF_STA, &config);
}

static void select_profile(connection_t *connection, const profile_t *profile, bool manual)
{
    const profile_t selected = *profile;
    esp_wifi_disconnect();
    const bool configured = valid_profile(&selected) && configure_profile(&selected) == ESP_OK;
    const TickType_t now = xTaskGetTickCount();
    *connection = (connection_t){
        .profile = selected,
        .started = now,
        // Allow the disconnect event from the previous link to clear before connecting.
        .last_connect = now - pdMS_TO_TICKS(RETRY_MS - 250),
        .configured = configured,
        .manual = manual,
    };
    set_connection(configured ? (manual ? WIFI_STATION_CONNECTING : WIFI_STATION_RETRYING) :
                   selected.ssid[0] ? WIFI_STATION_FAILED : WIFI_STATION_IDLE, selected.ssid);
}

static const profile_t *automatic_profile(const profile_t *saved, const profile_t *fallback,
                                          const connection_t *connection)
{
    if (!valid_profile(saved)) {
        return fallback;
    }
    if (!connection->manual && valid_profile(fallback) &&
            same_profile(&connection->profile, saved)) {
        return fallback;
    }
    return saved;
}

static void scan_networks(void)
{
    portENTER_CRITICAL(&status_lock);
    status.scanning = true;
    portEXIT_CRITICAL(&status_lock);

    wifi_ap_record_t records[WIFI_STATION_SCAN_LIMIT];
    wifi_station_network_t networks[WIFI_STATION_SCAN_LIMIT] = {0};
    uint16_t count = WIFI_STATION_SCAN_LIMIT;
    size_t found = 0;
    esp_err_t err = esp_wifi_scan_start(NULL, true);
    if (err == ESP_OK) {
        err = esp_wifi_scan_get_ap_records(&count, records);
    }
    if (err == ESP_OK) {
        for (uint16_t i = 0; i < count; ++i) {
            if (records[i].ssid[0] == '\0') {
                continue;
            }
            bool secured = records[i].authmode != WIFI_AUTH_OPEN;
            bool duplicate = false;
            for (size_t j = 0; j < found; ++j) {
                if (networks[j].secured == secured && strcmp(networks[j].ssid, (const char *)records[i].ssid) == 0) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                memcpy(networks[found].ssid, records[i].ssid, sizeof(networks[found].ssid) - 1);
                networks[found].rssi = records[i].rssi;
                networks[found++].secured = secured;
            }
        }
    }

    portENTER_CRITICAL(&status_lock);
    memcpy(status.networks, networks, found * sizeof(*networks));
    status.network_count = found;
    status.scanning = false;
    status.scan_result = err;
    ++status.scan_revision;
    portEXIT_CRITICAL(&status_lock);
    ESP_LOGI(TAG, "Scan %s, %u networks", esp_err_to_name(err), (unsigned)found);
}

static bool record_connected(const profile_t *profile, const esp_netif_ip_info_t *info, bool save,
                             bool *save_failed)
{
    wifi_ap_record_t ap;
    const bool have_ap = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
    if (have_ap && strncmp((const char *)ap.ssid, profile->ssid, sizeof(profile->ssid)) != 0) {
        return false;
    }
    const esp_err_t save_result = save ? save_profile(profile) : ESP_OK;
    *save_failed = save_result != ESP_OK;
    char ip[sizeof(status.ip)];
    snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info->ip));

    portENTER_CRITICAL(&status_lock);
    status.state = WIFI_STATION_CONNECTED;
    memcpy(status.ip, ip, strlen(ip) + 1);
    status.rssi = have_ap ? ap.rssi : -127;
    status.save_failed = *save_failed;
    portEXIT_CRITICAL(&status_lock);
    ESP_LOGI(TAG, "Connected to %s, IP %s, gateway " IPSTR, profile->ssid, ip, IP2STR(&info->gw));
    if (save && save_result == ESP_OK) {
        ESP_LOGI(TAG, "Saved Wi-Fi profile");
    } else if (*save_failed) {
        ESP_LOGE(TAG, "Save Wi-Fi profile failed: %s", esp_err_to_name(save_result));
    }
    return true;
}

static void on_time_synced(struct timeval *tv)
{
    const time_t now = tv->tv_sec;
    struct tm local_time;
    char formatted[32];
    if (localtime_r(&now, &local_time) &&
            strftime(formatted, sizeof(formatted), "%Y-%m-%d %H:%M:%S %z", &local_time)) {
        ESP_LOGI(TAG, "Time synchronized: %s", formatted);
    }
}

static void start_time_sync(void)
{
    static bool initialized;
    esp_err_t err;
    if (initialized) {
        err = esp_netif_sntp_start();
    } else {
        esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG("ntp.aliyun.com");
        config.wait_for_sync = false;
        config.sync_cb = on_time_synced;
        err = esp_netif_sntp_init(&config);
        initialized = err == ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Start time synchronization failed: %s", esp_err_to_name(err));
    }
}

static void station_task(void *arg)
{
    esp_err_t err = init_station();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi startup failed: %s", esp_err_to_name(err));
        set_connection(WIFI_STATION_UNAVAILABLE, "");
        vTaskDelete(NULL);
        return;
    }

    profile_t saved = load_saved_profile();
    const profile_t fallback = {.ssid = CONFIG_PHONE_WIFI_SSID, .password = CONFIG_PHONE_WIFI_PASSWORD};
    connection_t connection;
    select_profile(&connection, valid_profile(&saved) ? &saved : &fallback, false);
    const TickType_t retry_interval = pdMS_TO_TICKS(RETRY_MS);
    TickType_t last_rssi = 0;
    bool save_pending = false;

    for (;;) {
        message_t message;
        if (xQueueReceive(inbox, &message, pdMS_TO_TICKS(250)) == pdTRUE) {
            switch (message.type) {
            case JOIN:
                if (!message.profile.password[0]) {
                    if (strcmp(message.profile.ssid, saved.ssid) == 0) {
                        message.profile = saved;
                    } else if (strcmp(message.profile.ssid, fallback.ssid) == 0) {
                        message.profile = fallback;
                    }
                }
                select_profile(&connection, &message.profile, true);
                break;
            case SCAN:
                scan_networks();
                break;
            case DISCONNECTED:
                if (connection.accept_ip) {
                    ESP_LOGW(TAG, "Disconnected (reason %u), retrying", (unsigned)message.disconnect_reason);
                    connection.last_connect = xTaskGetTickCount();
                    if (connection.connected) {
                        connection.started = connection.last_connect;
                    }
                    connection.connected = false;
                    connection.accept_ip = false;
                    set_connection(connection.manual ? WIFI_STATION_CONNECTING : WIFI_STATION_RETRYING,
                                   connection.profile.ssid);
                }
                break;
            case GOT_IP:
                if (connection.accept_ip) {
                    const bool remember = connection.manual || !valid_profile(&saved) ||
                                          (save_pending && same_profile(&connection.profile, &saved));
                    bool save_failed;
                    if (record_connected(&connection.profile, &message.ip, remember, &save_failed)) {
                        if (remember) {
                            saved = connection.profile;
                            save_pending = save_failed;
                        }
                        if (!connection.connected) {
                            start_time_sync();
                        }
                        phone_ota_on_connected();
                        connection.manual = false;
                        connection.connected = true;
                        last_rssi = xTaskGetTickCount();
                    }
                }
                break;
            case LOST_IP:
                if (connection.connected) {
                    select_profile(&connection, &connection.profile, false);
                }
                break;
            }
        }

        TickType_t now = xTaskGetTickCount();
        const TickType_t profile_timeout = pdMS_TO_TICKS(connection.manual ? TRIAL_MS : AUTO_PROFILE_MS);
        if (!connection.connected && connection.profile.ssid[0] && now - connection.started >= profile_timeout) {
            const profile_t *next = automatic_profile(&saved, &fallback, &connection);
            ESP_LOGW(TAG, "Timed out connecting to %s", connection.profile.ssid);
            if (!valid_profile(next)) {
                esp_wifi_disconnect();
                set_connection(WIFI_STATION_FAILED, connection.profile.ssid);
                connection = (connection_t){0};
            } else {
                select_profile(&connection, next, false);
                now = xTaskGetTickCount();
            }
        }
        if (connection.configured && !connection.accept_ip && now - connection.last_connect >= retry_interval) {
            connection.last_connect = now;
            err = esp_wifi_connect();
            connection.accept_ip = err == ESP_OK;
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Connect request failed: %s", esp_err_to_name(err));
            }
        }
        if (connection.connected && now - last_rssi >= retry_interval) {
            last_rssi = now;
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                portENTER_CRITICAL(&status_lock);
                status.rssi = ap.rssi;
                portEXIT_CRITICAL(&status_lock);
            }
        }
    }
}

void wifi_station_start(void)
{
    inbox = xQueueCreate(12, sizeof(message_t));
    if (inbox == NULL || xTaskCreate(station_task, "wifi_station", 8192, NULL, 4, NULL) != pdPASS) {
        if (inbox != NULL) {
            vQueueDelete(inbox);
            inbox = NULL;
        }
        set_connection(WIFI_STATION_UNAVAILABLE, "");
        ESP_LOGE(TAG, "Create Wi-Fi task failed");
    }
}
