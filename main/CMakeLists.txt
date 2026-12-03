idf_component_register(
    SRCS "main.c"
         "card_app.c"
         "card_time.c"
         "card_net.c"
         "card_prov.c"
         "card_blufi.c"
         "card_form.c"
         "card_blufi_security.c"
         "demo_navigation.c"
         "ui_pixel.c"
         "ui_pixel_math.c"
         "demo_display.c"
         "demo_button.c"
         "demo_audio.c"
         "demo_battery.c"
         "demo_radio.c"
         "demo_wifi.c"
         "demo_ble.c"
         "demo_low_power.c"
    INCLUDE_DIRS "."
    REQUIRES bsp bt esp_event esp_hw_support esp_netif esp_timer esp_wifi nvs_flash esp_http_server lwip mbedtls
)

# 应用子集字体(生成产物,见 docs/development/engineering/lvgl-chinese-fonts.md)
target_sources(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../assets/fonts/app_font_16.c"
    "${CMAKE_CURRENT_LIST_DIR}/../assets/fonts/app_font_24.c"
)
