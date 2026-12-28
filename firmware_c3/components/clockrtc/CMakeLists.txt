idf_component_register(
    SRCS "clockrtc.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_i2c board evlog
)
