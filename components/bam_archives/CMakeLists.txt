idf_component_register(
    SRCS "bam_archives.cpp" "bam_threemf.cpp"
    INCLUDE_DIRS "."
    REQUIRES bam_auth bam_storage esp_sqlite3 json mbedtls esp_rom
)
