idf_component_register(
    SRCS "c790.c"
    INCLUDE_DIRS "include"
    REQUIRES driver freertos esp_driver_i2c log esp_common
)
