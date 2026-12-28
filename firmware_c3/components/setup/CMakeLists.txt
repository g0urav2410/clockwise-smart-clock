idf_component_register(
    SRCS "setup.cpp"
    INCLUDE_DIRS "include" "."
    REQUIRES esp_http_server esp_http_client esp_wifi esp_netif lwip json esp_timer config evlog display clockrtc
)
