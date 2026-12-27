idf_component_register(
    SRCS "bam_projects.cpp"
    INCLUDE_DIRS "."
    REQUIRES bam_auth bam_archives bam_queue bam_storage esp_sqlite3 json
)
