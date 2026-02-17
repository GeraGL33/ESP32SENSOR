idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS "."
                    REQUIRES nvs_flash esp_wifi esp_netif esp_http_client esp_event lwip mbedtls json driver esp_adc esp_timer)
