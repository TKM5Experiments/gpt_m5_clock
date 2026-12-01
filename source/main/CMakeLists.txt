idf_component_register(SRCS "clock.c" "clock_network.c" "weather_data.c" "esp_lcd_st7121.c" "esp_lcd_st7123.c" INCLUDE_DIRS "." REQUIRES esp_driver_usb_serial_jtag esp_lcd esp_driver_gpio esp_driver_i2c esp_hw_support esp_mm esp_psram esp_timer nvs_flash esp_hosted esp_wifi esp_netif esp_event esp_http_client mbedtls cjson)

option(CLOCK_LANDSCAPE "Build the landscape clock layout" OFF)
if(CLOCK_LANDSCAPE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CLOCK_LANDSCAPE=1)
endif()
