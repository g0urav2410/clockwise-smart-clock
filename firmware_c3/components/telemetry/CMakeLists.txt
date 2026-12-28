idf_component_register(
    SRCS "telemetry.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_tsens app_update
)
