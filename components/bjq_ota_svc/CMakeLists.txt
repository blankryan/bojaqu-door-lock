idf_component_register(SRCS "src/bjq_ota_svc.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bjq_lock_core
                       PRIV_REQUIRES bjq_lock_hal bjq_mfrc522 app_update esp_https_ota
                                     esp_http_client esp_event esp_timer freertos log
                                     mbedtls esp_system)
