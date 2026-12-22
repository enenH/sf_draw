cmake_minimum_required(VERSION 3.27)
project(sf_draw VERSION 0.1.0 LANGUAGES C CXX)

if(NOT ANDROID)
    message(FATAL_ERROR "sf_draw requires the Android NDK toolchain; see README.md")
endif()
# The NDK legacy toolchain sets CMAKE_SYSTEM_VERSION=1 independently of API.
set(sf_draw_api_level "${CMAKE_SYSTEM_VERSION}")
if(DEFINED ANDROID_PLATFORM_LEVEL)
    set(sf_draw_api_level "${ANDROID_PLATFORM_LEVEL}")
endif()
if(sf_draw_api_level LESS 30)
    message(FATAL_ERROR "Use ANDROID_PLATFORM=android-30 or newer")
endif()

set(SF_DRAW_IMGUI_DIR "" CACHE PATH "Optional local Dear ImGui v1.92.8 source directory")

if(SF_DRAW_IMGUI_DIR)
    get_filename_component(sf_draw_imgui_source "${SF_DRAW_IMGUI_DIR}" ABSOLUTE)
else()
    set(sf_draw_imgui_source "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui")
endif()

if(NOT EXISTS "${sf_draw_imgui_source}/imgui.h")
    message(FATAL_ERROR "SF_DRAW_IMGUI_DIR must contain imgui.h and the upstream sources")
endif()
file(STRINGS "${sf_draw_imgui_source}/imgui.h" sf_draw_imgui_version
    REGEX "^#define IMGUI_VERSION_NUM +19280$")
if(NOT sf_draw_imgui_version)
    message(FATAL_ERROR "The extracted backend requires Dear ImGui v1.92.8 (19280)")
endif()

# Vendored, static FreeType. No optional codec downloads or host libraries.
block()
    set(BUILD_SHARED_LIBS OFF)
    set(FT_DISABLE_HARFBUZZ ON)
    set(FT_DISABLE_BZIP2 ON)
    set(FT_DISABLE_BROTLI ON)
    set(FT_DISABLE_PNG ON)
    set(FT_DISABLE_ZLIB ON)
    set(SKIP_INSTALL_ALL ON)
    add_subdirectory(third_party/freetype EXCLUDE_FROM_ALL)
endblock()
set_target_properties(freetype PROPERTIES POSITION_INDEPENDENT_CODE ON)

add_library(sf_draw_imgui STATIC
    "${sf_draw_imgui_source}/imgui.cpp"
    "${sf_draw_imgui_source}/imgui_demo.cpp"
    "${sf_draw_imgui_source}/imgui_draw.cpp"
    "${sf_draw_imgui_source}/imgui_tables.cpp"
    "${sf_draw_imgui_source}/imgui_widgets.cpp"
    "${sf_draw_imgui_source}/backends/imgui_impl_opengl3.cpp"
    "${sf_draw_imgui_source}/misc/freetype/imgui_freetype.cpp"
)
target_include_directories(sf_draw_imgui PUBLIC "${sf_draw_imgui_source}")
target_compile_definitions(sf_draw_imgui
    PUBLIC ImDrawIdx=unsigned IMGUI_ENABLE_FREETYPE
    PRIVATE IMGUI_IMPL_OPENGL_ES3
)
target_link_libraries(sf_draw_imgui PUBLIC GLESv3 freetype)
set_target_properties(sf_draw_imgui PROPERTIES POSITION_INDEPENDENT_CODE ON)

# The C++ implementation is also available for in-tree drawing development.
# It must not be linked into the same process as the dlopen module.
add_library(sf_draw_core STATIC
    src/sf_imgui_renderer.cpp
    src/sf_imgui_backend_pool.cpp
    src/draw.cpp
    src/tex.cpp
    src/gpu_tex.cpp
    src/stb_image_impl.c
)
add_library(sf_draw::core ALIAS sf_draw_core)
target_compile_features(sf_draw_core PUBLIC cxx_std_23)
target_include_directories(sf_draw_core
    PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb"
)
target_compile_options(sf_draw_core PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(sf_draw_core PUBLIC sf_draw_imgui PRIVATE android log EGL GLESv3)
set_target_properties(sf_draw_core PROPERTIES POSITION_INDEPENDENT_CODE ON)

# Always a shared library, independent of the parent's BUILD_SHARED_LIBS value.
add_library(sf_draw SHARED src/sf_draw_api.cpp src/sf_draw_overlay.cpp src/sf_draw_input.cpp)
add_library(sf_draw::sf_draw ALIAS sf_draw)
target_include_directories(sf_draw PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(sf_draw PRIVATE sf_draw::core)
target_compile_options(sf_draw PRIVATE -Wall -Wextra -Wpedantic)
set_target_properties(sf_draw PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN YES
)
set(sf_draw_version_script "${CMAKE_CURRENT_SOURCE_DIR}/src/sf_draw.map.txt")
target_link_options(sf_draw PRIVATE
    "LINKER:--no-undefined"
    "LINKER:--version-script,${sf_draw_version_script}"
    "LINKER:--no-undefined-version"
)
set_property(TARGET sf_draw APPEND PROPERTY LINK_DEPENDS "${sf_draw_version_script}")

add_executable(sf_draw_buffer_render tools/buffer_render.cpp)
target_link_libraries(sf_draw_buffer_render PRIVATE sf_draw::core android)
target_link_options(sf_draw_buffer_render PRIVATE "LINKER:--no-undefined")

# Pure C host: no link-time dependency on sf_draw, ImGui or a C++ runtime.
add_executable(sf_draw_load_test tools/load_check.c)
target_compile_features(sf_draw_load_test PRIVATE c_std_11)
target_include_directories(sf_draw_load_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_options(sf_draw_load_test PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(sf_draw_load_test PRIVATE android dl)
target_link_options(sf_draw_load_test PRIVATE "LINKER:--no-undefined")
add_dependencies(sf_draw_load_test sf_draw)
if(NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "The SF process probe requires Android ABI arm64-v8a")
endif()
enable_language(ASM)
include(cmake/sf_probe_shadowhook.cmake)

set(sf_draw_dfm_xz_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/xz-embedded")
add_library(sf_draw_dfm_xz_decoder STATIC
    ${sf_draw_dfm_xz_SOURCE_DIR}/linux/lib/xz/xz_crc32.c
    ${sf_draw_dfm_xz_SOURCE_DIR}/linux/lib/xz/xz_crc64.c
    ${sf_draw_dfm_xz_SOURCE_DIR}/linux/lib/xz/xz_dec_lzma2.c
    ${sf_draw_dfm_xz_SOURCE_DIR}/linux/lib/xz/xz_dec_stream.c
    ${sf_draw_dfm_xz_SOURCE_DIR}/linux/lib/xz/xz_dec_bcj.c
)
target_include_directories(sf_draw_dfm_xz_decoder PUBLIC
    ${sf_draw_dfm_xz_SOURCE_DIR}/linux/include/linux
    PRIVATE ${sf_draw_dfm_xz_SOURCE_DIR}/userspace
)
target_compile_definitions(sf_draw_dfm_xz_decoder PUBLIC XZ_USE_CRC64
    PRIVATE XZ_DEC_DYNALLOC XZ_DEC_ARM64)
target_compile_options(sf_draw_dfm_xz_decoder PRIVATE -fvisibility=hidden)
set_target_properties(sf_draw_dfm_xz_decoder PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
)

target_sources(sf_draw PRIVATE
    src/sf_runtime.cpp
    src/sf_queue_hook.cpp
    src/sf_hook_backend.cpp
    src/sf_queue_hook_entry.S
    src/sf_composition.cpp
    src/sf_composition_symbols.cpp
    src/sf_composition_patch.cpp
    src/sf_display_info.cpp
    src/sf_touch_input.cpp
)
target_compile_definitions(sf_draw PRIVATE DFM_SF_PAYLOAD=1)
target_link_libraries(sf_draw PRIVATE
    dfm_shadowhook sf_draw_dfm_xz_decoder android log dl
    sf_draw_driver
)
target_link_options(sf_draw PRIVATE "LINKER:-Bsymbolic")

add_library(sf_draw_driver STATIC src/driver.cpp)
set_target_properties(sf_draw_driver PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_features(sf_draw_driver PUBLIC cxx_std_23)
target_include_directories(sf_draw_driver PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(sf_draw_driver PRIVATE -Wall -Wextra -Wpedantic)

add_executable(sf_draw_loader
    tools/sf_loader.cpp
    tools/Injector.cpp
    tools/RemoteProcess.cpp
    tools/Utils.cpp
)
target_include_directories(sf_draw_loader PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(sf_draw_loader PRIVATE -Wall -Wextra -Wpedantic)
target_link_libraries(sf_draw_loader PRIVATE sf_draw_driver log dl)
target_link_options(sf_draw_loader PRIVATE "LINKER:--no-undefined")
add_dependencies(sf_draw_loader sf_draw)

add_executable(sf_draw_clock_reset
    tools/sf_clock_reset.cpp
)
target_compile_options(sf_draw_clock_reset PRIVATE
    -Wall -Wextra -Wpedantic)
target_link_libraries(sf_draw_clock_reset PRIVATE sf_draw_driver)
