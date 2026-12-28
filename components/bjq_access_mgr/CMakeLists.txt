idf_component_register(SRCS "src/bjq_access_mgr.c"
                       INCLUDE_DIRS "include"
                       REQUIRES bjq_lock_core
                       PRIV_REQUIRES bjq_lock_hal bjq_mfrc522 bjq_desfire nvs_flash mbedtls esp_event esp_timer freertos log)
