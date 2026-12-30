cmake_minimum_required(VERSION 3.16)

# ATS Gateway for the Waveshare ESP32-S3-RS485-CAN (see README.md).
# components/ats_core/ is found automatically.
set(IDF_TARGET "esp32s3" CACHE STRING "ESP-IDF target")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)

# version.txt is the one human-managed semantic version. Set before project() so ESP-IDF embeds it in
# esp_app_desc_t (logged at boot).
file(READ "${CMAKE_CURRENT_LIST_DIR}/version.txt" ATS_BASE_VER)
string(STRIP "${ATS_BASE_VER}" ATS_BASE_VER)
if(NOT ATS_BASE_VER MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
    message(FATAL_ERROR
        "version.txt must contain exactly MAJOR.MINOR.PATCH (found '${ATS_BASE_VER}')")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/version.txt")
string(TIMESTAMP ATS_BUILD_STAMP "%Y%m%d.%H%M")
set(PROJECT_VER "${ATS_BASE_VER}+${ATS_BUILD_STAMP}")

project(ats_gateway)
