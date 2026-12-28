idf_component_register(
    SRCS "mqtt_pub.cpp"
    INCLUDE_DIRS "include"
    REQUIRES mqtt json esp_app_format app_update config net clockrtc brightness
)
