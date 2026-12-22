cmake_minimum_required(VERSION 3.16)

project(${ULP_APP_NAME})

add_executable(${ULP_APP_NAME}
    "${CMAKE_CURRENT_LIST_DIR}/../ulp_safety.c")

include(IDFULPProject)

ulp_apply_default_options(${ULP_APP_NAME})

target_sources(${ULP_APP_NAME} PRIVATE
    "${IDF_PATH}/components/ulp/lp_core/lp_core/start.S"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/vector.S"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/port/${IDF_TARGET}/vector_table.S"
    "${IDF_PATH}/components/ulp/lp_core/shared/ulp_lp_core_memory_shared.c"
    "${IDF_PATH}/components/ulp/lp_core/shared/ulp_lp_core_lp_uart_shared.c"
    "${IDF_PATH}/components/esp_driver_uart/src/uart_wakeup.c"
    "${IDF_PATH}/components/ulp/lp_core/shared/ulp_lp_core_lp_timer_shared.c"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/lp_core_startup.c"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/lp_core_utils.c"
    "${IDF_PATH}/components/hal/uart_hal_iram.c"
    "${IDF_PATH}/components/hal/uart_hal.c"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/lp_core_uart.c"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/lp_core_print.c"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/lp_core_panic.c"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/lp_core_interrupt.c"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/lp_core_i2c.c"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/lp_core_spi.c"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/lp_core_ubsan.c"
    "${IDF_PATH}/components/ulp/lp_core/shared/ulp_lp_core_lp_adc_shared.c"
    "${IDF_PATH}/components/ulp/lp_core/shared/ulp_lp_core_lp_vad_shared.c"
    "${IDF_PATH}/components/ulp/lp_core/shared/ulp_lp_core_critical_section_shared.c")

if(CONFIG_SOC_TOUCH_SENSOR_SUPPORTED)
    target_sources(${ULP_APP_NAME} PRIVATE
        "${IDF_PATH}/components/ulp/lp_core/lp_core/lp_core_touch.c")
endif()

get_filename_component(sdkconfig_dir ${SDKCONFIG_HEADER} DIRECTORY)

target_include_directories(${ULP_APP_NAME} PRIVATE
    ${COMPONENT_INCLUDES}
    ${sdkconfig_dir}
    "${IDF_PATH}/components/riscv/include"
    "${IDF_PATH}/components/ulp/lp_core/lp_core/include"
    "${IDF_PATH}/components/ulp/lp_core/shared/include")

target_compile_definitions(${ULP_APP_NAME} PRIVATE IS_ULP_COCPU)

target_link_options(${ULP_APP_NAME} PRIVATE
    SHELL:-T ${CMAKE_CURRENT_LIST_DIR}/lp_core_riscv.ld
    SHELL:-T ${IDF_PATH}/components/soc/${IDF_TARGET}/ld/${IDF_TARGET}.peripherals.ld)

if(CONFIG_ESP_ROM_HAS_LP_ROM)
    target_link_options(${ULP_APP_NAME} PRIVATE
        SHELL:-T ${IDF_PATH}/components/esp_rom/${IDF_TARGET}/ld/${IDF_TARGET}lp.rom.ld
        SHELL:-T ${IDF_PATH}/components/esp_rom/${IDF_TARGET}/ld/${IDF_TARGET}lp.rom.newlib.ld
        SHELL:-T ${IDF_PATH}/components/esp_rom/${IDF_TARGET}/ld/${IDF_TARGET}lp.rom.version.ld
        SHELL:-T ${IDF_PATH}/components/esp_rom/${IDF_TARGET}/ld/${IDF_TARGET}lp.rom.api.ld)
endif()

ulp_add_build_binary_targets(${ULP_APP_NAME})
