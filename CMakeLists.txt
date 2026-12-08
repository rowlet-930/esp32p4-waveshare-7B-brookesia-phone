cmake_minimum_required(VERSION 3.5)

set(CMAKE_OBJECT_PATH_MAX 512)

if(NOT DEFINED SDKCONFIG AND EXISTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.local")
    set(SDKCONFIG "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.local")
endif()

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

option(PHONE_LCD_PARTIAL_BUFFER_PSRAM "Prefer PSRAM for the MIPI DSI partial LVGL draw buffer" ON)
project(esp_brookesia_demo VERSION 1.0.1)

include("${CMAKE_CURRENT_LIST_DIR}/cmake/hosted_psram_rx.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/nor_erase_batch.cmake")

if(PHONE_LCD_PARTIAL_BUFFER_PSRAM)
    # Override only the partial buffer allocation without modifying the managed component.
    idf_component_get_property(adapter_lib espressif__esp_lvgl_adapter COMPONENT_LIB)
    idf_component_get_property(adapter_dir espressif__esp_lvgl_adapter COMPONENT_DIR)
    set(manager "${adapter_dir}/src/display/display_manager.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${manager}")
    file(READ "${manager}" manager_source)
    set(original "void *buf = display_manager_alloc_draw_buffer(cfg->draw_buf_pixels * color_size, false);")
    string(FIND "${manager_source}" "${original}" partial_alloc)
    if(partial_alloc EQUAL -1)
        message(FATAL_ERROR "The LVGL adapter's partial buffer allocation changed. Review the PSRAM trial.")
    endif()
    string(REPLACE "${original}" [=[
const size_t draw_bytes = cfg->draw_buf_pixels * color_size;
        void *buf = NULL;
        if (profile->interface == ESP_LV_ADAPTER_PANEL_IF_MIPI_DSI) {
            buf = display_manager_alloc_draw_buffer(draw_bytes, true);
            if (buf) {
                ESP_LOGI(TAG, "Partial draw buffer in PSRAM: %zu bytes", draw_bytes);
            }
        }
        if (!buf) {
            buf = display_manager_alloc_draw_buffer(draw_bytes, false);
        }
]=] manager_source "${manager_source}")
    set(trial_source "${CMAKE_CURRENT_BINARY_DIR}/display_manager_psram_trial.c")
    file(WRITE "${trial_source}" "${manager_source}")
    get_target_property(adapter_sources ${adapter_lib} SOURCES)
    if(NOT manager IN_LIST adapter_sources)
        message(FATAL_ERROR "The LVGL adapter source list changed. Review the PSRAM trial.")
    endif()
    list(REMOVE_ITEM adapter_sources "${manager}")
    set_property(TARGET ${adapter_lib} PROPERTY SOURCES "${adapter_sources};${trial_source}")
endif()
