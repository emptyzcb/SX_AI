set(requires
    driver
    esp_driver_i2s
    esp_timer
    nvs_flash
    lwip
    esp_wifi
    esp_netif
    esp-tls
    esp_http_server
    esp_http_client
    json
    mbedtls
    bt
#   minimp3   # 音乐播放已禁用, 释放内存给对话
    )

idf_component_register(SRCS
                       main.cc
                       bsp_board.cc
                       audio_manager.cc
                       wifi_manager.cc
                       websocket_client.cc
                       keyWeakUp.cc
                       config_server.cc
                       device_id_manager.cc
                       ble_adv.cc
                       multimodal_client.cc
#                      music_player.cc   # 音乐播放已禁用
                       INCLUDE_DIRS
                       "."
                       REQUIRES ${requires}
                       )

