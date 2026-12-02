# Minimal ESP-IDF project for rebuilding the esp_lcd driver with the
# espressif/esp-idf#19070 ghosting fix baked in (patches/README.md).
#
# The build compiles the esp_lcd component (via REQUIRES in main/) and
# drops its static library at <build-dir>/esp-idf/esp_lcd/libesp_lcd.a —
# the artifact swapped into
# ~/.platformio/packages/framework-arduinoespressif32-esp32s3-libs/lib/
# by patches/build_patched_esp_lcd.sh (and by the release workflow).
#
# Build with the espressif/idf:v5.5.5 docker image (this exact version:
# the patch context below matches it and the board ships its prebuilt
# objects); patches/build_patched_esp_lcd.sh does that for you.
cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(esp_lcd_19070_minproj)
