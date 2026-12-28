idf_component_register(
    SRCS "http.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_server json app_update spi_flash esp_wifi config net display brightness mqtt_pub evlog telemetry clockrtc
)
