#===============================================================================
# @brief    cmake file
# Copyright (c) 2020 HiSilicon (Shanghai) Technologies CO., LIMITED.
#===============================================================================


set(COMPONENT_NAME "radar_at")

set(SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/at/at_radar.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/at_radar_cmd_register.c
)

set(PUBLIC_HEADER
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

set(PRIVATE_HEADER
    ${CMAKE_CURRENT_SOURCE_DIR}/at
    ${ROOT_DIR}/middleware/utils/at/at
    ${ROOT_DIR}/middleware/utils/at/at/include
    ${ROOT_DIR}/middleware/utils/at/at/src
)

set(PRIVATE_DEFINES
    LOSCFG_BASE_CORE_USE_MULTI_LIST
)

# hdc_lite UART0 takeover switch: when the nearlink product patch is
# enabled (GN arg enable_product_config_patch=true -> this env var),
# AT_COMMAND is withheld so main.c compiles without the SDK AT engine.
# Default (env unset) keeps the stock SDK AT behavior.
if(NOT $ENV{ENABLE_PRODUCT_CONFIG_PATCH})
set(PUBLIC_DEFINES
    AT_COMMAND
)
endif()

# use this when you want to add ccflags like -include xxx
set(COMPONENT_PUBLIC_CCFLAGS
)

set(COMPONENT_CCFLAGS
)

set(WHOLE_LINK
    true
)

set(MAIN_COMPONENT
    false
)

build_component()

install_sdk(${CMAKE_CURRENT_SOURCE_DIR}/at "*.h")
install_sdk(${CMAKE_CURRENT_SOURCE_DIR}/src "*.h")
