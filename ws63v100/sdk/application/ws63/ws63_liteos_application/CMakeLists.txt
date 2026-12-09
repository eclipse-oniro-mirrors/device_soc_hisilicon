#===============================================================================
# @brief    cmake file
# Copyright (c) 2026 HiSilicon (Shanghai) Technologies CO., LIMITED.
#===============================================================================
set(COMPONENT_NAME "ws63_liteos_app")

set(SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/main.c
    ${CMAKE_CURRENT_SOURCE_DIR}/reset_vector.S
    ${CMAKE_CURRENT_SOURCE_DIR}/clock_init.c
    # Blackbox layout mirrors hi3861v100: adapter impl and the
    # crash-partition parse layer (blackbox_syserr.c) sit at the app root;
    # the debug shell lives in test/blackbox_shell.c (verification only,
    # gated by BBOX_SHELL_ENABLE below). Production builds do not
    # depend on test/.
    ${CMAKE_CURRENT_SOURCE_DIR}/blackbox_adapter_impl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/blackbox_syserr.c
)

set(PUBLIC_HEADER
    ${CMAKE_CURRENT_SOURCE_DIR}
)

set(PRIVATE_HEADER
    # syserr.h (adapter interface header) lives at the app root and is
    # covered by PUBLIC_HEADER above.
    # Blackbox framework interface headers are referenced directly from the
    # upstream base/hiviewdfx/blackbox_lite (no copies). The relative path
    # walks up 8 levels to the OH/SDK tree root (both the in-tree CI build
    # and the open-source SDK package contain base/ and commonlibrary/;
    # hm_build.sh sdk_temp packaging includes them as well).
    # Upstream include chain: blackbox.h -> hiview_log.h -> ohos_types.h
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
# Fallback: if target_config.py changes and the regex misses, do not break
# the build - fall back to a fixed placeholder string.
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
# ---- blackbox debug shell (optional, verification only) ----
# test/blackbox_shell.c provides crash/log/clear/raw/dump commands over the
# debug UART. OFF for release builds: nothing is compiled and no shell
# source is added. The shell owns the UART0 RX callback, mutually
# exclusive with AT input on the debug port.
set(BBOX_SHELL_ENABLE OFF)
if(BBOX_SHELL_ENABLE)
    list(APPEND SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/test/blackbox_shell.c)
    list(APPEND PRIVATE_DEFINES BBOX_SHELL_ENABLE)
endif()

set(PUBLIC_DEFINES
)

# use this when you want to add ccflags like -include xxx
set(COMPONENT_PUBLIC_CCFLAGS
)

# Keep frame pointers so the kernel exception handler can walk a precise
# call chain (fp-based backtrace) in the crash dump; without this the
# fallback is a stack-content scan that may repeat frames.
set(COMPONENT_CCFLAGS
    -fno-omit-frame-pointer
)

set(WHOLE_LINK
    true
)

set(MAIN_COMPONENT
    true
)

build_component()
