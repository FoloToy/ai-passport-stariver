idf_component_register(
    SRCS "main.c"
         "fonts/lv_font_stariver_16.c"
         "siliconflow_asr.c"
         "passport_app.c"
        "passport_wifi.c"
        "stariver_client.c"
        "stariver_result.c"
        "ui_pixel.c"
         "ui_pixel_math.c"
    INCLUDE_DIRS "."
    REQUIRES bsp esp_wifi esp_event esp_netif nvs_flash esp_http_server
             esp_http_client mbedtls json lwip spi_flash esp_partition
)
