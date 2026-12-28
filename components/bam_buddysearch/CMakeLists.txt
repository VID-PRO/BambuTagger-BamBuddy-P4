idf_component_register(
    SRCS "bam_buddysearch.cpp"
    INCLUDE_DIRS "."
    REQUIRES bam_storage json esp_sqlite3 lwip mdns freertos
)
