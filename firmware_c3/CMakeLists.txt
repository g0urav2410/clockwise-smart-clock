cmake_minimum_required(VERSION 3.16)

# The firmware version, and the single place it is written.
#
# ESP-IDF stamps this into the app descriptor, which is what esp_app_get_
# description()->version returns and therefore what /api/info reports and the
# app displays. Without it, IDF falls back to `git describe`, and the clock
# announced itself as "flashed-pre-mqtt-178-gb35a015-d" -- a build artefact, not
# a version anyone can compare against a release.
#
# Keep this in step with the ESP8266 build's FW_VERSION when the two converge.
set(PROJECT_VER "0.4.0-dev")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(clockwise_c3)
