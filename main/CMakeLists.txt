idf_component_register(SRCS "main.c" "max30003.c" "ecg_analysis.c"
                            "ecg_detector.c" "ecg_clock.c" "ecg_serial.c" "ecg_ble.c" "ecg_sd.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_driver_gpio esp_driver_spi esp_timer bt nvs_flash fatfs)
