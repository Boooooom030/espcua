idf_component_register(
    SRCS "kvm_network.c" "kvm_log.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_http_server esp_netif esp_wifi esp_event nvs_flash json log esp_timer heap c790_hdmi mipi_csi_stream usb_hid atx_control
    EMBED_TXTFILES "webui/index.html"
)
