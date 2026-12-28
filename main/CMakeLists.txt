idf_component_register(
    SRCS "main.cpp" "http_api.cpp" "ws_hub.cpp" "sweepers.cpp"
    INCLUDE_DIRS "."
    REQUIRES
        bam_storage
        bam_auth
        bam_domain
        bam_maintenance
        bam_archives
        bam_queue
        bam_library
        bam_projects
        bam_finance
        bam_notifications
        bam_buddysearch
        esp_http_server
        esp_eth
        esp_netif
        esp_event
        esp_driver_gpio
        nvs_flash
        fatfs
        sdmmc
        lwip
        json
)
