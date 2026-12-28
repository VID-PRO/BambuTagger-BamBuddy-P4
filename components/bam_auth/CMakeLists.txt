idf_component_register(
    SRCS "bam_auth.cpp" "bam_auth_admin.cpp" "bam_auth_totp.cpp" "bam_auth_tokens.cpp" "bam_auth_crypto.cpp"
         "bam_auth_email.cpp" "bam_auth_oidc.cpp" "bam_qr.cpp"
    INCLUDE_DIRS "."
    REQUIRES bam_storage esp_sqlite3 json mbedtls lwip esp_hw_support esp_timer esp_rom
    EMBED_TXTFILES "default_groups.json" "permissions.json"
)
