idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES esp_system esp_event nvs_flash freertos esp_driver_gpio c790_hdmi mipi_csi_stream usb_hid atx_control kvm_network
)
