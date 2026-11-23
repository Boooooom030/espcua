idf_component_register(
    SRCS "atx_control.c"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_driver_gpio freertos esp_timer log
)
