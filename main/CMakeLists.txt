idf_component_register(
    SRCS "main.cpp"
    INCLUDE_DIRS "."
    REQUIRES
        esp_http_server
        esp_eth
        esp_netif
        esp_event
        esp_driver_gpio
        nvs_flash
        fatfs
        sdmmc
        json
)
