idf_component_register(
    SRCS "bam_library.cpp"
    INCLUDE_DIRS "."
    REQUIRES bam_auth bam_archives bam_storage esp_sqlite3 json mbedtls fatfs
)
