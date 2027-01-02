idf_component_register(SRCS "main.c" "audio.c" "adpcm.c" "net.c" "ui.c" "tools.c" "sdcard.c" "motion.c" "story.c" "msg.c"
                       PRIV_REQUIRES espressif__esp-sr espressif__esp_websocket_client esp_lcd fatfs sdmmc esp_driver_sdmmc esp_driver_ledc esp_driver_usb_serial_jtag esp_partition esp_timer clockface
                                     driver esp_psram codec_board esp_wifi esp_http_server esp_netif esp_event nvs_flash json mbedtls
                       INCLUDE_DIRS ".")
