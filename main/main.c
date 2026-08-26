#include "bsp_display.h"
#include "esp_log.h"
#include "passport_app.h"

static const char *TAG = "main";

void app_main(void)
{
    ESP_LOGI(TAG, "FoloToy AI Passport · Stariver starting");
    if(bsp_display_init() != ESP_OK || !bsp_lvgl_init()) {
        ESP_LOGE(TAG, "Display/LVGL initialization failed");
        return;
    }
    bsp_display_backlight(100);
    ESP_ERROR_CHECK(passport_app_start());
}
