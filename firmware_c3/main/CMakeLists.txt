idf_component_register(
    SRCS "main.cpp"
    REQUIRES esp_timer esp_app_format board display config net brightness http mqtt_pub evlog telemetry setup clockrtc button
)
