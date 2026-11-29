idf_component_register(SRCS "tablet_boot_power.c"
                       PRIV_REQUIRES hal esp_rom soc)
# Keep the hook even though nothing references it by name
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u bootloader_before_init")
