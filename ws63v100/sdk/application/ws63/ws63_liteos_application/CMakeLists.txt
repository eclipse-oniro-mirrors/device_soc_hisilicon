#===============================================================================
# @brief    cmake file
# Copyright (c) 2026 HiSilicon (Shanghai) Technologies CO., LIMITED.
#===============================================================================
set(COMPONENT_NAME "ws63_liteos_app")

set(SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/main.c
    ${CMAKE_CURRENT_SOURCE_DIR}/reset_vector.S
    ${CMAKE_CURRENT_SOURCE_DIR}/clock_init.c

    # blackbox：框架适配 + syserr 解析层。调试 shell 默认不编译——在
    # PRIVATE_DEFINES 中加 BBOX_SHELL_ENABLE 启用（见 blackbox_shell.c 头注释，
    # shell 会占用调试串口 rx 回调，发布形态建议用 AT 通道，3861 同款做法）
    ${CMAKE_CURRENT_SOURCE_DIR}/blackbox/blackbox_shell.c
    ${CMAKE_CURRENT_SOURCE_DIR}/blackbox/syserr.c
    ${CMAKE_CURRENT_SOURCE_DIR}/blackbox/blackbox_adapter_impl.c
)

set(PUBLIC_HEADER
    ${CMAKE_CURRENT_SOURCE_DIR}
)

set(PRIVATE_HEADER
    ${CMAKE_CURRENT_SOURCE_DIR}/blackbox
    # blackbox 框架接口头直接引用上游 base/hiviewdfx/blackbox_lite（不拷贝），
    # 相对路径从本目录回溯 8 级到 OH/SDK 树根（树内 CI 构建与开源 SDK 包均存在
    # base/、commonlibrary/ 目录，hm_build.sh 的 sdk_temp 打包亦包含二者）。
    # 上游 blackbox.h 依赖链：blackbox.h → hiview_log.h → ohos_types.h
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../../../base/hiviewdfx/blackbox_lite/interfaces/native/innerkits
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../../../base/hiviewdfx/hilog_lite/interfaces/native/kits/hilog_lite
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../../../../commonlibrary/utils_lite/include
)

# ---- blackbox log version (the "Ver:" line) ----
# Build-time version in the spirit of 3861's compile-time kernel_ver: SDK
# version is read from target_config.py (single source of truth) and the git
# short hash of this source tree is appended, so locally modified builds stay
# distinguishable without maintaining a version string by hand.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../../../build/config/target_config/ws63/target_config.py"
    BBOX_SDK_VER_LINES REGEX "SDK_VERSION=")
# 兜底：target_config.py 变动导致正则落空时不让构建报错，回落到固定占位串
set(BBOX_SDK_VER "0.0.0")
if(BBOX_SDK_VER_LINES)
    list(GET BBOX_SDK_VER_LINES 0 BBOX_SDK_VER_LINE)
    string(REGEX MATCH "[0-9]+[.][0-9]+[.][0-9]+" BBOX_SDK_VER "${BBOX_SDK_VER_LINE}")
endif()
if(BBOX_SDK_VER STREQUAL "")
    set(BBOX_SDK_VER "0.0.0")
endif()
execute_process(
    COMMAND git rev-parse --short HEAD
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
    OUTPUT_VARIABLE BBOX_GIT_HASH
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
)
if(BBOX_GIT_HASH STREQUAL "")
    set(BBOX_LOG_VERSION_DEF "BBOX_LOG_VERSION=\"${BBOX_SDK_VER}\"")
else()
    set(BBOX_LOG_VERSION_DEF "BBOX_LOG_VERSION=\"${BBOX_SDK_VER}+${BBOX_GIT_HASH}\"")
endif()

set(PRIVATE_DEFINES
    ${BBOX_LOG_VERSION_DEF}
)

set(PUBLIC_DEFINES
)

# use this when you want to add ccflags like -include xxx
set(COMPONENT_PUBLIC_CCFLAGS
)

set(COMPONENT_CCFLAGS
)

set(WHOLE_LINK
    true
)

set(MAIN_COMPONENT
    true
)

build_component()
