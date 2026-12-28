idf_component_register(
    INCLUDE_DIRS "include"
    # pins.h includes driver/gpio.h for the GPIO_NUM_* constants, so every
    # component that includes pins.h needs that include path too. Declaring it
    # here propagates it to all of them, rather than each having to know why it
    # suddenly needs a GPIO dependency it never calls into.
    REQUIRES esp_driver_gpio
)
