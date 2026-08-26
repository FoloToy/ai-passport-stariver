#pragma once

#include "esp_err.h"
#include <stdbool.h>

typedef enum {
    PASSPORT_WIFI_CONNECTING,
    PASSPORT_WIFI_ONLINE,
    PASSPORT_WIFI_SETUP,
    PASSPORT_WIFI_FAILED,
} passport_wifi_state_t;

typedef void (*passport_wifi_status_cb_t)(passport_wifi_state_t state, void *user);

/* Blocks while connecting. Starts the setup AP when credentials are absent or fail. */
esp_err_t passport_wifi_connect(passport_wifi_status_cb_t cb, void *user);
bool passport_wifi_is_online(void);
bool passport_wifi_is_setup_mode(void);
const char *passport_wifi_stariver_token(void);
const char *passport_wifi_siliconflow_api_key(void);

/* Erases Wi-Fi and service credentials, then restarts into setup mode. */
void passport_wifi_reset_credentials(void);
