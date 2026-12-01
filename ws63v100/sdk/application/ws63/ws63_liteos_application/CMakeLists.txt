#===============================================================================
# @brief    cmake file
# Copyright (c) 2026 HiSilicon (Shanghai) Technologies CO., LIMITED.
#===============================================================================
set(COMPONENT_NAME "ws63_liteos_app")

set(SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/main.c
    ${CMAKE_CURRENT_SOURCE_DIR}/reset_vector.S
    ${CMAKE_CURRENT_SOURCE_DIR}/clock_init.c
    # Blackbox layout mirrors hi3861v100: the framework adapter impl sits at
    # the app root; the rest (crash-partition parsing + chip-side prototypes
    # + debug shell) is merged into test/blackbox_syserr.c per review
    # feedback. Always built - the fault-log transfer is production
    # capability, exactly like 3861; the debug shell inside is gated by
    # BBOX_SHELL_ENABLE below.
    ${CMAKE_CURRENT_SOURCE_DIR}/blackbox_adapter_impl.c
    ${CMAKE_CURRENT_SOURCE_DIR}/test/blackbox_syserr.c
)

set(PUBLIC_HEADER
    ${CMAKE_CURRENT_SOURCE_DIR}
)

set(PRIVATE_HEADER
    # test/syserr.h is the adapter's interface header (syserr_info_t +
    # syserr_get/syserr_clr, shared by the app-root impl and the merged file).
    ${CMAKE_CURRENT_SOURCE_DIR}/test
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
# ---- blackbox debug shell (optional) ----
# The shell commands in blackbox_syserr.c are gated by this macro inside the
# file itself. OFF for release builds: the section compiles to nothing and
# log reading goes over the AT channel, mirroring hi3861v100. Set to ON only
# for verification builds - the shell owns the UART0 RX callback, mutually
# exclusive with AT input on the debug port.
set(BBOX_SHELL_ENABLE OFF)
if(BBOX_SHELL_ENABLE)
    list(APPEND PRIVATE_DEFINES BBOX_SHELL_ENABLE)
endif()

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
