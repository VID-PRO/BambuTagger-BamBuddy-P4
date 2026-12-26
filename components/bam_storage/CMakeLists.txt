idf_component_register(
    SRCS "bam_storage.cpp"
    INCLUDE_DIRS "."
    REQUIRES esp_sqlite3 json
)
