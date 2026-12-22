include_guard(GLOBAL)
# Local ShadowHook v2.0.1 subset; dependency notices are embedded below.
get_filename_component(dfm_shadowhook_upstream_SOURCE_DIR
    "${CMAKE_CURRENT_LIST_DIR}/../third_party/shadowhook" ABSOLUTE)

set(_dfm_shadowhook_root
    "${dfm_shadowhook_upstream_SOURCE_DIR}/shadowhook/src/main/cpp")
file(GLOB _dfm_shadowhook_sources CONFIGURE_DEPENDS
    "${_dfm_shadowhook_root}/*.c"
    "${_dfm_shadowhook_root}/arch/arm64/*.c"
    "${_dfm_shadowhook_root}/arch/arm64/*.S"
    "${_dfm_shadowhook_root}/common/*.c"
    "${_dfm_shadowhook_root}/third_party/*/*.c"
)
add_library(dfm_shadowhook STATIC ${_dfm_shadowhook_sources})
set_target_properties(dfm_shadowhook PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
)
target_include_directories(dfm_shadowhook PUBLIC
    "${_dfm_shadowhook_root}"
    "${_dfm_shadowhook_root}/include"
    "${_dfm_shadowhook_root}/arch/arm64"
    "${_dfm_shadowhook_root}/common"
    "${_dfm_shadowhook_root}/third_party/xdl"
    "${_dfm_shadowhook_root}/third_party/bsd"
    "${_dfm_shadowhook_root}/third_party/lss"
)
target_compile_options(dfm_shadowhook PRIVATE
    -ffunction-sections -fdata-sections -fvisibility=hidden
    -mbranch-protection=standard
)
# Only this translation unit defines the raw writer. sh_inst.c and the other
# callers retain sh_util_write_inst, supplied by sf_hook_backend.cpp.
set_source_files_properties("${_dfm_shadowhook_root}/common/sh_util.c" PROPERTIES
    COMPILE_DEFINITIONS "sh_util_write_inst=dfm_shadowhook_write_inst_raw"
)
target_link_libraries(dfm_shadowhook PUBLIC log dl)
target_link_options(dfm_shadowhook INTERFACE
    "LINKER:--gc-sections"
    "LINKER:--exclude-libs,libdfm_shadowhook.a"
)

file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/licenses")
configure_file("${dfm_shadowhook_upstream_SOURCE_DIR}/LICENSE"
               "${CMAKE_CURRENT_BINARY_DIR}/licenses/shadowhook-LICENSE" COPYONLY)

# The release is a single packed ELF, so retain every dependency notice inside
# the payload as well as providing a readable copy beside the build artifacts.
set(_dfm_shadowhook_notices "DFM ShadowHook dependency notices\n")
set(_dfm_shadowhook_notice_files
    "${dfm_shadowhook_upstream_SOURCE_DIR}/LICENSE"
    "${_dfm_shadowhook_root}/third_party/xdl/LICENSE"
    "${_dfm_shadowhook_root}/third_party/lss/LICENSE"
    "${_dfm_shadowhook_root}/third_party/bsd/tree.h"
    "${_dfm_shadowhook_root}/third_party/bsd/queue.h"
)
foreach(_dfm_shadowhook_notice_file IN LISTS _dfm_shadowhook_notice_files)
    file(READ "${_dfm_shadowhook_notice_file}" _dfm_shadowhook_notice)
    string(REPLACE "\r\n" "\n" _dfm_shadowhook_notice "${_dfm_shadowhook_notice}")
    file(RELATIVE_PATH _dfm_shadowhook_notice_name
        "${dfm_shadowhook_upstream_SOURCE_DIR}" "${_dfm_shadowhook_notice_file}")
    if(_dfm_shadowhook_notice_file MATCHES "/bsd/(tree|queue)\\.h$")
        string(FIND "${_dfm_shadowhook_notice}" "/*" _dfm_shadowhook_notice_begin)
        string(FIND "${_dfm_shadowhook_notice}" "*/" _dfm_shadowhook_notice_end)
        if(NOT _dfm_shadowhook_notice_begin EQUAL 0 OR _dfm_shadowhook_notice_end LESS 0)
            message(FATAL_ERROR "Missing leading BSD notice: ${_dfm_shadowhook_notice_file}")
        endif()
        math(EXPR _dfm_shadowhook_notice_length "${_dfm_shadowhook_notice_end} + 2")
        string(SUBSTRING "${_dfm_shadowhook_notice}" 0 ${_dfm_shadowhook_notice_length}
            _dfm_shadowhook_notice)
    endif()
    string(APPEND _dfm_shadowhook_notices
        "\n===== ${_dfm_shadowhook_notice_name} =====\n\n${_dfm_shadowhook_notice}\n")
endforeach()
string(FIND "${_dfm_shadowhook_notices}" ")DFMSH_NOTICE\"" _dfm_shadowhook_delimiter)
if(NOT _dfm_shadowhook_delimiter EQUAL -1)
    message(FATAL_ERROR "ShadowHook notice collides with its C++ raw-string delimiter")
endif()

set(DFM_SHADOWHOOK_NOTICES_INCLUDE_DIR
    "${CMAKE_CURRENT_BINARY_DIR}/generated/dfm_shadowhook")
file(MAKE_DIRECTORY "${DFM_SHADOWHOOK_NOTICES_INCLUDE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/licenses/dfm_shadowhook")
file(CONFIGURE
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/licenses/dfm_shadowhook/NOTICES.txt"
    CONTENT "${_dfm_shadowhook_notices}" @ONLY NEWLINE_STYLE UNIX)
file(CONFIGURE
    OUTPUT "${DFM_SHADOWHOOK_NOTICES_INCLUDE_DIR}/dfm_shadowhook_notices.h"
    CONTENT "#pragma once\n\n// Generated from pinned upstream license texts; retained in the packed release.\nnamespace {\n__attribute__((used, retain)) const char kDfmShadowHookNotices[] = R\"DFMSH_NOTICE(${_dfm_shadowhook_notices})DFMSH_NOTICE\";\n}\n"
    @ONLY NEWLINE_STYLE UNIX)
target_include_directories(dfm_shadowhook PUBLIC "${DFM_SHADOWHOOK_NOTICES_INCLUDE_DIR}")
