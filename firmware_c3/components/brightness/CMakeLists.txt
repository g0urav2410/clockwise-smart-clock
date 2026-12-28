idf_component_register(
    SRCS "brightness.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_timer config display
)
