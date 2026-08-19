set(srcs "src/wa_sd.c" "src/wa_init.c" "src/wa_peer.c")

# Pairing support lives entirely in wa_pairing.c; only build it when enabled.
if(CONFIG_ESP_WIFI_NAN_PAIRING)
    list(APPEND srcs "src/wa_pairing.c")
endif()

idf_component_register(
    SRCS ${srcs}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    PRIV_REQUIRES esp_wifi esp_netif esp_event
)
