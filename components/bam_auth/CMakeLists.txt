idf_component_register(
    SRCS "bam_auth.cpp" "bam_auth_admin.cpp" "bam_auth_totp.cpp"
    INCLUDE_DIRS "."
    REQUIRES bam_storage esp_sqlite3 json mbedtls esp_hw_support esp_timer
    EMBED_TXTFILES "default_groups.json" "permissions.json"
)
