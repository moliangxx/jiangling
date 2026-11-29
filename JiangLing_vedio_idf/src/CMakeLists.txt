# S2~S4：摄像头/MJPEG、WiFi+发现广播、板间 UART 与拍照
# （改动本文件会强制 CMake 重新配置；esp32-camera 依赖见同目录 idf_component.yml）
idf_component_register(SRCS "main.c"
                            "app_state.c"
                            "camera_http.c"
                            "wifi_sta.c"
                            "peer_link.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp32-camera
                                esp_http_server
                                esp_wifi
                                esp_netif
                                esp_event
                                nvs_flash
                                esp_driver_uart
                                esp_timer
                                lwip)
