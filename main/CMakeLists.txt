idf_component_register(
    PRIV_REQUIRES bt
    SRCS "glove_wifi.c" "blufi_security.c" "main.c" "serial_stream.c" "local_tts.c" "max98357a_audio.c" "http_transport.c" "validation_upload.c" "imu_acquisition.c" "imu_calibration.c" "mpu6050.c" "icm20948.c" "tca9548a.c" "glove_recording.c" "glove_link.c" "glove_sync.c"
    INCLUDE_DIRS "."
    REQUIRES esp_wifi esp_event esp_netif nvs_flash esp_http_client esp_timer esp_driver_gpio esp_driver_uart esp_driver_i2c esp_driver_i2s esp_partition esp_tts espressif__cjson mbedtls
)
set(GLOVE_MODEL_CA_FILE "" CACHE FILEPATH "PEM trust anchor for the model HTTPS endpoint")
if(GLOVE_MODEL_CA_FILE)
    configure_file("${GLOVE_MODEL_CA_FILE}" "${CMAKE_CURRENT_BINARY_DIR}/glove_model_ca.pem" COPYONLY)
    target_add_binary_data(${COMPONENT_LIB} "${CMAKE_CURRENT_BINARY_DIR}/glove_model_ca.pem" TEXT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE GLOVE_MODEL_PRIVATE_CA=1)
endif()
if(GLOVE_VALIDATE_CAPTURE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE GLOVE_VALIDATE_CAPTURE=1)
endif()
if(NOT DEFINED GLOVE_HAND)
    set(GLOVE_HAND "left")
endif()
if(GLOVE_HAND STREQUAL "right")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE GLOVE_HAND_RIGHT=1 CONFIG_GLOVE_HAND_LEFT=0 CONFIG_GLOVE_HAND_RIGHT=1)
elseif(GLOVE_HAND STREQUAL "left")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE CONFIG_GLOVE_HAND_LEFT=1 CONFIG_GLOVE_HAND_RIGHT=0)
else()
    message(FATAL_ERROR "GLOVE_HAND must be left or right")
endif()
