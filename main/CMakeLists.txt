# IDF v6 evaluates component CMakeLists during a pre-scan that runs before
# sdkconfig and -D cache variables exist. Conditional idf_component_register
# arguments are unsafe there: the pre-scan permanently records whichever
# branch it saw (observed: extras SRCS registered but extras REQUIRES
# dropped, because CONFIG_PM_EXTRAS_ENABLE was empty at that point).
# Therefore everything is registered unconditionally. Each extras source is
# wrapped in #if CONFIG_PM_EXTRAS_ENABLE and compiles to an empty TU in the
# core build, so no extras code or driver archive is linked into the image.
set(pm_srcs
    "main.c"
    "storage.c"
    "wifi_mgr.c"
    "ws_link.c"
    "http_exec.c"
    "extras/prov_web.c"
    "extras/gpio_evt.c"
    "extras/health_led.c"
    "extras/ntp_sync.c"
)

set(pm_reqs
    nvs_flash esp_wifi esp_netif esp_event esp_timer
    esp_http_client esp_websocket_client cjson mbedtls lwip
    esp_http_server esp_driver_gpio led_strip
)

idf_component_register(
    SRCS ${pm_srcs}
    INCLUDE_DIRS "." "extras"
    REQUIRES ${pm_reqs}
)
