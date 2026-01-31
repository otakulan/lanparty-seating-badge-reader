idf_component_register(SRCS "main.c"
                            "led.c"
                            "wifi.c"
                            "api.c"
                            "nvs_config.c"
                            "log_server.c"
                            "badge_reader.c"
                            "provisioning.c"
                       INCLUDE_DIRS "." "../include"
                       PRIV_REQUIRES esp_wifi
                                     esp_http_client
                                     esp_http_server
                                     esp_netif
                                     nvs_flash
                                     led_strip
                                     usb_host_hid
                                     wifi_provisioning
                                     json
                                     driver
                       )
