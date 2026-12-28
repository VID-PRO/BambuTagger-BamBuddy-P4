idf_component_register(
    SRCS "bam_wled_search.cpp"
    INCLUDE_DIRS "."
    REQUIRES bam_storage json esp_sqlite3 lwip freertos esp_timer
)
