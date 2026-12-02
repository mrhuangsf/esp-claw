idf_component_register(
    SRCS "src/lua_module_espnow.c"
    INCLUDE_DIRS "src"
    REQUIRES cap_lua esp_wifi freertos
)
