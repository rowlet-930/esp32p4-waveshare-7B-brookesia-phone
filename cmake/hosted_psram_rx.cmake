# ESP-Hosted 1.4.7 keeps two growable SDIO streaming buffers in internal DMA
# memory. Large bursts can exhaust/fragment that heap even with ample PSRAM.
# Generate a project-local overlay so managed dependencies stay reproducible.
if(IDF_TARGET STREQUAL "esp32p4" AND CONFIG_ESP_HOSTED_SDIO_OPTIMIZATION_RX_STREAMING_MODE)
    idf_component_get_property(hosted_lib espressif__esp_hosted COMPONENT_LIB)
    idf_component_get_property(hosted_dir espressif__esp_hosted COMPONENT_DIR)
    set(hosted_sdio "${hosted_dir}/host/drivers/transport/sdio/sdio_drv.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${hosted_sdio}")
    file(READ "${hosted_sdio}" hosted_text)
    string(REPLACE "\r\n" "\n" hosted_text "${hosted_text}")

    set(old_alloc "\t\t*buf = (uint8_t *)MEM_ALLOC(len);\n\t\tassert(*buf);")
    set(new_alloc [=[
        // P4 SDMMC can DMA to PSRAM. Use 128-byte cache-line alignment;
        // the streaming block-only transfer already pads capacity to 512 B.
        *buf = heap_caps_aligned_alloc(128, len,
                    MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT);
        if (!*buf) {
            *buf = (uint8_t *)MEM_ALLOC(len);
        }
        assert(*buf);
]=])
    string(FIND "${hosted_text}" "${old_alloc}" alloc_at)
    if(alloc_at EQUAL -1)
        message(FATAL_ERROR "ESP-Hosted streaming allocator changed; review the P4 PSRAM overlay.")
    endif()
    string(REPLACE "${old_alloc}" "${new_alloc}" hosted_text "${hosted_text}")

    # An invalid stream tail must return the packet block allocated just above.
    set(old_tail "ESP_LOGE(TAG, \"packet size too big for remaining stream data\");\n\t\t\treturn ESP_FAIL;")
    set(new_tail "ESP_LOGE(TAG, \"packet size too big for remaining stream data\");\n\t\t\tsdio_buffer_free(pkt_rxbuff);\n\t\t\treturn ESP_FAIL;")
    string(FIND "${hosted_text}" "${old_tail}" tail_at)
    if(tail_at EQUAL -1)
        message(FATAL_ERROR "ESP-Hosted stream validation changed; review packet-buffer cleanup.")
    endif()
    string(REPLACE "${old_tail}" "${new_tail}" hosted_text "${hosted_text}")
    string(REPLACE "#include \"string.h\"" "#include \"string.h\"\n#include \"esp_heap_caps.h\"" hosted_text "${hosted_text}")

    set(hosted_overlay "${CMAKE_CURRENT_BINARY_DIR}/hosted_sdio_psram.c")
    file(WRITE "${hosted_overlay}" "${hosted_text}")
    get_target_property(hosted_sources ${hosted_lib} SOURCES)
    if(NOT hosted_sdio IN_LIST hosted_sources)
        message(FATAL_ERROR "ESP-Hosted SDIO source list changed; review the P4 PSRAM overlay.")
    endif()
    list(REMOVE_ITEM hosted_sources "${hosted_sdio}")
    set_property(TARGET ${hosted_lib} PROPERTY SOURCES "${hosted_sources};${hosted_overlay}")
endif()
