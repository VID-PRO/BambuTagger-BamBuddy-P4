idf_component_register(
    SRCS "bam_finance.cpp"
    INCLUDE_DIRS "."
    REQUIRES bam_auth bam_storage esp_sqlite3 json
)
