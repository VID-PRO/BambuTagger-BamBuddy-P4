cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(BambuTagger-BamBuddy-P4)

# The managed esp_sqlite3 VFS (v0.3.3) triggers -Wstringop-truncation under
# GCC 14.2, which ESP-IDF promotes to an error. Keep the warning visible but
# non-fatal for that third-party component only.
idf_component_get_property(BAM_SQLITE_LIB "chunlinboss__esp_sqlite3" COMPONENT_LIB)
if(BAM_SQLITE_LIB)
    target_compile_options(${BAM_SQLITE_LIB} PRIVATE -Wno-error=stringop-truncation)
endif()
