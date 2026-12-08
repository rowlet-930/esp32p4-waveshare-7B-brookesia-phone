idf_component_register(
    SRCS "main.cpp" "wifi_station.c" "settings_app.cpp" "phone_ota.c" "op_guard.c" "assets/phone_settings_font.c"
         "storage/sd_storage.c" "storage/internal_storage.c"
         "storage/storage_benchmark.cpp" "storage/flash_io_profile.c" "storage/nor_erase_batch.c"
         "storage/file_manager_fs.cpp" "storage/file_manager_app.cpp"
         "audio/music_app.cpp" "audio/music_playback.cpp" "audio/mp3_timeline.cpp" "audio/audio_session.c"
         "audio/recorder_app.cpp" "audio/voice_recording.cpp" "audio/recording_dsp.cpp" "audio/wav_pcm.cpp"
         "camera/camera_app.cpp" "camera/camera_service.cpp" "camera/camera_http.cpp"
         "camera/camera_media.cpp" "camera/avi_mjpeg.cpp"
    INCLUDE_DIRS "." "storage" "audio" "camera"
    EMBED_TXTFILES "ota_page.html" "storage/storage_page.html" "web_ui.css" "camera/camera_page.html"
)

target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=wl_erase_range" "-Wl,--wrap=wl_write"
                    "-Wl,--wrap=esp_partition_erase_range")

if(NOT CONFIG_ESP_BROOKESIA_SYSTEMS_ENABLE_SPEAKER)
    target_sources(${COMPONENT_LIB} PRIVATE
        "../components/brookesia_core/systems/speaker/assets/images/middle/speaker_image_middle_quick_settings_settings_48_48.c")
endif()

if(IDF_VERSION_MAJOR GREATER_EQUAL 6)
    idf_component_get_property(esp_hosted_lib espressif__esp_hosted COMPONENT_LIB)
    idf_component_get_property(sdmmc_driver_lib esp_driver_sdmmc COMPONENT_LIB)
    # ESP-Hosted 1.4.x used the IDF 5 umbrella driver's transitive SDMMC include.
    target_link_libraries(${esp_hosted_lib} PRIVATE ${sdmmc_driver_lib})
endif()

target_compile_options(${COMPONENT_LIB} PUBLIC -Wno-missing-field-initializers)

if(IDF_TARGET STREQUAL "esp32p4" AND IDF_VERSION_MAJOR EQUAL 5 AND
   IDF_VERSION_MINOR EQUAL 5 AND IDF_VERSION_PATCH GREATER_EQUAL 6)
    # ESP-IDF 5.5.6 backports the CSI bridge format API. Tell esp_video to
    # pass the ISP output through the bridge with matching input/output formats.
    idf_component_get_property(esp_video_lib espressif__esp_video COMPONENT_LIB)
    target_compile_definitions(${esp_video_lib} PRIVATE ESP_VIDEO_CSI_DEVICE_CONV_FORMAT=1)
endif()

function(get_component_library component_name output_var)
    idf_build_get_property(build_components BUILD_COMPONENTS)
    set(target_component "")
    foreach(component ${build_components})
        if(component MATCHES "${component_name}" OR component MATCHES "espressif__${component_name}")
            set(target_component ${component})
            break()
        endif()
    endforeach()

    if(target_component STREQUAL "")
        message(FATAL_ERROR "Component '${component_name}' not found.")
    endif()

    idf_component_get_property(component_lib ${target_component} COMPONENT_LIB)
    set(${output_var} ${component_lib} PARENT_SCOPE)
endfunction()

get_component_library("lvgl" LVGL_LIB)
target_compile_options(
    ${LVGL_LIB}
    PUBLIC
        -Wno-attributes
)

idf_build_get_property(build_components BUILD_COMPONENTS)
if("lvgl__lvgl" IN_LIST build_components)
    idf_component_get_property(LVGL_LIB lvgl__lvgl COMPONENT_LIB)
    if(TARGET ${LVGL_LIB})
        target_compile_options(${LVGL_LIB} PRIVATE -Wno-error=attributes -Wno-error=cpp)
    endif()
endif()
