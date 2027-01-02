idf_component_register(SRCS "main.c" "audio.c" "net.c" "ui.c" "tools.c" "adpcm.c"
                       PRIV_REQUIRES espressif__esp-sr espressif__esp_websocket_client esp_adc esp_lcd esp_partition esp_timer esp_driver_usb_serial_jtag clockface
                                     driver esp_psram codec_board esp_wifi esp_netif esp_event nvs_flash json mbedtls
                       INCLUDE_DIRS ".")
