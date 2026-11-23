idf_component_register(
    SRCS "mipi_csi_stream.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_driver_cam esp_driver_jpeg esp_driver_isp soc freertos heap esp_hw_support esp_mm log esp_timer c790_hdmi
)
