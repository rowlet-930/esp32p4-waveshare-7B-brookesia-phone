#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { WIFI_STATION_SCAN_LIMIT = 16 };

typedef enum {
    WIFI_STATION_IDLE,
    WIFI_STATION_CONNECTING,
    WIFI_STATION_CONNECTED,
    WIFI_STATION_RETRYING,
    WIFI_STATION_FAILED,
    WIFI_STATION_UNAVAILABLE,
} wifi_station_state_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secured;
} wifi_station_network_t;

typedef struct {
    wifi_station_state_t state;
    char ssid[33];
    char ip[16];
    int8_t rssi;
    bool save_failed;
    bool scanning;
    esp_err_t scan_result;
    unsigned scan_revision;
    size_t network_count;
    wifi_station_network_t networks[WIFI_STATION_SCAN_LIMIT];
} wifi_station_status_t;

void wifi_station_start(void);
void wifi_station_get_status(wifi_station_status_t *status);
esp_err_t wifi_station_scan(void);
esp_err_t wifi_station_connect(const char *ssid, const char *password);

#ifdef __cplusplus
}
#endif
