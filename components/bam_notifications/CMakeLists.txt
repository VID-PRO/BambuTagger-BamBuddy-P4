idf_component_register(
    SRCS "bam_notifications.cpp"
    INCLUDE_DIRS "."
    REQUIRES bam_auth bam_storage esp_sqlite3 json
    EMBED_TXTFILES "notification_defaults.json"
)
