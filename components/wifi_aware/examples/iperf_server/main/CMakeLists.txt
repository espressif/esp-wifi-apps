set(srcs "iperf_server.c"
         "example_wifi_aware.c")

# The re-pair BOOT button only makes sense when pairing credentials are
# persisted, so it is compiled only when that option is enabled.
if(CONFIG_EXAMPLE_NAN_PAIRING_PERSISTENT_STORAGE)
    list(APPEND srcs "pair_button.c")
endif()

idf_component_register(SRCS ${srcs}
                    INCLUDE_DIRS ".")
