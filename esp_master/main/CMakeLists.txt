idf_component_register(SRCS "esp_master.c"
                    INCLUDE_DIRS "."
                    REQUIRES nvs_flash esp_wifi esp_netif lwip esp_http_server esp_timer
                    PRIV_REQUIRES esp_timer)
