idf_component_register(SRCS "board.c" "nova.c" "network.c" "audio.c" "services.c" "wake.c" "integrations.c" "nova_font.c" "gemini.c" INCLUDE_DIRS "."
    PRIV_REQUIRES esp_driver_gpio esp_driver_ledc esp_driver_i2c esp_driver_spi esp_driver_i2s esp_lcd
                  esp_timer esp_adc esp_hw_support esp_wifi esp_netif esp_event nvs_flash
                  esp_http_server esp_http_client json mbedtls esp_driver_usb_serial_jtag)
