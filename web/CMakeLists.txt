# Cemu for the Web — Emscripten build of the Cemu core.
# Configure: emcmake cmake -S web -B build-web -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake_minimum_required(VERSION 3.21)
project(CemuWeb C CXX)

if(NOT EMSCRIPTEN)
  message(FATAL_ERROR "This project must be configured with emcmake (Emscripten)")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)
set(CEMU_ROOT "${ROOT}/Cemu")
set(CEMU_SRC  "${CEMU_ROOT}/src")
set(DEPS      "${ROOT}/deps")
set(WEB_SRC   "${CMAKE_CURRENT_SOURCE_DIR}/src")

# ---------------------------------------------------------------- flags
set(WEB_COMMON_FLAGS -pthread -msimd128 -msse4.2 -fno-strict-aliasing -fwasm-exceptions)
add_compile_options(${WEB_COMMON_FLAGS}
  --use-port=boost_headers --use-port=zlib --use-port=libpng
  -Wno-multichar -Wno-invalid-offsetof -Wno-switch -Wno-ignored-attributes
  -Wno-deprecated-enum-enum-conversion -Wno-ambiguous-reversed-operator
  -Wno-nan-infinity-disabled -Wno-unused-command-line-argument)
add_compile_definitions(
  EMULATOR_VERSION_MAJOR=2 EMULATOR_VERSION_MINOR=6 EMULATOR_VERSION_PATCH=0
  CEMU_WEB=1 BOOST_NO_EXCEPTIONS_DISABLED=1)

# ---------------------------------------------------------------- third party
set(FMT_INSTALL OFF CACHE BOOL "" FORCE)
add_subdirectory(${DEPS}/fmt ${CMAKE_BINARY_DIR}/fmt EXCLUDE_FROM_ALL)
add_subdirectory(${DEPS}/pugixml ${CMAKE_BINARY_DIR}/pugixml EXCLUDE_FROM_ALL)

set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_MULTITHREAD_SUPPORT OFF CACHE BOOL "" FORCE)
add_subdirectory(${DEPS}/zstd/build/cmake ${CMAKE_BINARY_DIR}/zstd EXCLUDE_FROM_ALL)

add_library(zarchive STATIC
  ${CEMU_ROOT}/dependencies/ZArchive/src/zarchivewriter.cpp
  ${CEMU_ROOT}/dependencies/ZArchive/src/zarchivereader.cpp
  ${CEMU_ROOT}/dependencies/ZArchive/src/sha_256.c)
target_include_directories(zarchive PUBLIC ${CEMU_ROOT}/dependencies/ZArchive/include
  PRIVATE ${DEPS}/zstd/lib)
target_link_libraries(zarchive PRIVATE libzstd_static)
target_compile_options(zarchive PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-include cstdlib>)

file(GLOB IH264D_SRC ${CEMU_ROOT}/dependencies/ih264d/common/*.c ${CEMU_ROOT}/dependencies/ih264d/decoder/*.c)
add_library(ih264d STATIC ${IH264D_SRC} ${WEB_SRC}/platform/ih264d_function_selector_web.c)
target_include_directories(ih264d PUBLIC ${CEMU_ROOT}/dependencies/ih264d/common ${CEMU_ROOT}/dependencies/ih264d/decoder
  PRIVATE ${CEMU_ROOT}/dependencies/ih264d/common/x86)

set(IMGUI_DIR ${CEMU_ROOT}/dependencies/imgui)
add_library(imgui STATIC ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp
  ${IMGUI_DIR}/imgui_tables.cpp ${IMGUI_DIR}/imgui_widgets.cpp)
target_include_directories(imgui PUBLIC ${IMGUI_DIR})

set(OPENSSL_DIR ${DEPS}/openssl)
add_library(openssl_crypto STATIC IMPORTED)
set_target_properties(openssl_crypto PROPERTIES IMPORTED_LOCATION ${OPENSSL_DIR}/libcrypto.a
  INTERFACE_INCLUDE_DIRECTORIES ${OPENSSL_DIR}/include)
add_library(openssl_ssl STATIC IMPORTED)
set_target_properties(openssl_ssl PROPERTIES IMPORTED_LOCATION ${OPENSSL_DIR}/libssl.a
  INTERFACE_INCLUDE_DIRECTORIES ${OPENSSL_DIR}/include)

# libcurl: HTTP + HTTPS (OpenSSL), backed at runtime by WebNet's WebSocket TCP/UDP/DNS bridge.
set(OPENSSL_ROOT_DIR ${OPENSSL_DIR} CACHE PATH "" FORCE)
set(OPENSSL_INCLUDE_DIR ${OPENSSL_DIR}/include CACHE PATH "" FORCE)
set(OPENSSL_CRYPTO_LIBRARY ${OPENSSL_DIR}/libcrypto.a CACHE FILEPATH "" FORCE)
set(OPENSSL_SSL_LIBRARY ${OPENSSL_DIR}/libssl.a CACHE FILEPATH "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
set(BUILD_LIBCURL_DOCS OFF CACHE BOOL "" FORCE)
set(BUILD_MISC_DOCS OFF CACHE BOOL "" FORCE)
set(ENABLE_CURL_MANUAL OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
set(HTTP_ONLY ON CACHE BOOL "" FORCE)
set(CURL_USE_OPENSSL ON CACHE BOOL "" FORCE)
set(CURL_CA_BUNDLE "none" CACHE STRING "" FORCE)
set(CURL_CA_PATH "none" CACHE STRING "" FORCE)
set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
set(CURL_ZLIB OFF CACHE BOOL "" FORCE)
set(CURL_BROTLI OFF CACHE BOOL "" FORCE)
set(CURL_ZSTD OFF CACHE BOOL "" FORCE)
set(USE_NGHTTP2 OFF CACHE BOOL "" FORCE)
set(USE_LIBIDN2 OFF CACHE BOOL "" FORCE)
set(ENABLE_THREADED_RESOLVER OFF CACHE BOOL "" FORCE)
set(CURL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
add_subdirectory(${DEPS}/curl ${CMAKE_BINARY_DIR}/curl EXCLUDE_FROM_ALL)

# ---------------------------------------------------------------- Cemu sources
include(cmake/cemu_sources.cmake)

set(CEMU_ALL_SRC ${SRC_CAFE} ${SRC_COMMON} ${SRC_UTIL} ${SRC_CEMU} ${SRC_CONFIG}
  ${SRC_INPUT} ${SRC_AUDIO} ${SRC_RESOURCE}
  ${CEMU_SRC}/Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompilerEmitGLSL.cpp
  ${CEMU_SRC}/Cafe/HW/Latte/LegacyShaderDecompiler/LatteDecompilerEmitGLSLAttrDecoder.cpp
  ${CEMU_SRC}/imgui/imgui_extension.cpp
  ${CEMU_SRC}/imgui/imgui_impl_null.cpp)

# Remove things that cannot exist in a browser (native JIT backends, sockets, native APIs)
list(FILTER CEMU_ALL_SRC EXCLUDE REGEX "Recompiler/BackendX64/")
list(APPEND CEMU_ALL_SRC ${CEMU_SRC}/Cafe/HW/Espresso/Recompiler/BackendWasm/BackendWasm.cpp)
list(FILTER CEMU_ALL_SRC EXCLUDE REGEX "Cemu/DiscordPresence/")
list(FILTER CEMU_ALL_SRC EXCLUDE REGEX "imgui_impl_null")

# Web platform layer (replacements for Win32/POSIX specific files + stubs)
file(GLOB_RECURSE WEB_PLATFORM_SRC ${WEB_SRC}/platform/*.cpp)
list(FILTER WEB_PLATFORM_SRC EXCLUDE REGEX "HttpFS\.cpp$|WebNet\.cpp$")

add_library(cemu_core OBJECT ${CEMU_ALL_SRC} ${WEB_PLATFORM_SRC}
  ${WEB_SRC}/web_bridges.cpp
  ${CEMU_SRC}/util/SystemInfo/SystemInfoStub.cpp
  ${CEMU_SRC}/Common/unix/platform.cpp
  ${CEMU_SRC}/Common/unix/FileStream_unix.cpp
  ${CEMU_SRC}/resource/CafeDefaultFont.cpp
  ${WEB_SRC}/generated/fontawesome_embed.cpp)
target_include_directories(cemu_core PUBLIC
  ${WEB_SRC}/include
  ${CEMU_SRC}
  ${CEMU_SRC}/Cafe
  ${CEMU_SRC}/gui
  ${CEMU_SRC}/gui/interface
  ${CEMU_SRC}/input
  ${CEMU_ROOT}/dependencies/Vulkan-Headers/include
  ${DEPS}/rapidjson/include
  ${DEPS}/glm
  ${DEPS}/zstd/lib)
target_compile_options(cemu_core PRIVATE -flto=thin)
target_precompile_headers(cemu_core PRIVATE ${CEMU_SRC}/Common/precompiled.h)
target_link_libraries(cemu_core PUBLIC fmt::fmt pugixml::pugixml zarchive libzstd_static ih264d imgui openssl_ssl openssl_crypto CURL::libcurl_static)

set(CEMU_LINK_FLAGS ${WEB_COMMON_FLAGS} -flto=thin
  --use-port=boost_headers --use-port=zlib --use-port=libpng
  -sINITIAL_MEMORY=2483027968 -sALLOW_MEMORY_GROWTH=1 -sMAXIMUM_MEMORY=4294901760
  "-sPTHREAD_POOL_SIZE=Math.min(16,Math.max(8,typeof(navigator)!='undefined'&&navigator.hardwareConcurrency?navigator.hardwareConcurrency+4:10))"
  -sPROXY_TO_PTHREAD=1 -sSTACK_SIZE=1MB -sDEFAULT_PTHREAD_STACK_SIZE=512KB
  -sEXIT_RUNTIME=0 -sASSERTIONS=0 -sSTACK_OVERFLOW_CHECK=0 -sALLOW_TABLE_GROWTH=1
  )

# node build for headless testing: direct host filesystem access
add_executable(cemu_node ${WEB_SRC}/main_web.cpp)
target_link_libraries(cemu_node PRIVATE cemu_core)
target_compile_options(cemu_node PRIVATE -flto=thin)
target_precompile_headers(cemu_node REUSE_FROM cemu_core)
target_link_options(cemu_node PRIVATE ${CEMU_LINK_FLAGS} -sNODERAWFS=1 -sENVIRONMENT=node -sJSPI=1 --post-js ${WEB_SRC}/wasmjit_share.js --profiling-funcs)
set_target_properties(cemu_node PROPERTIES SUFFIX ".js")

# browser build
# HttpFS needs WasmFS internals (file.h, backend.h)
add_library(cemu_httpfs STATIC ${WEB_SRC}/platform/HttpFS.cpp)
target_include_directories(cemu_httpfs PRIVATE ${ROOT}/emsdk/upstream/emscripten/system/lib/wasmfs ${DEPS}/rapidjson/include)
# WebNet: POSIX sockets + DNS multiplexed over the browser WebSocket bridge (/ws-net)
add_library(cemu_webnet OBJECT ${WEB_SRC}/platform/WebNet.cpp)
# WebGPU renderer (emdawnwebgpu port, JSPI for async device setup / frame yield)
add_library(cemu_webgpu STATIC ${WEB_SRC}/renderer/WebGPURenderer.cpp)
target_link_libraries(cemu_webgpu PRIVATE cemu_core)
target_compile_options(cemu_webgpu PRIVATE -flto=thin -include Common/precompiled.h --use-port=emdawnwebgpu --use-port=zlib)
add_executable(cemu_web ${WEB_SRC}/main_web.cpp $<TARGET_OBJECTS:cemu_webnet>)
target_link_libraries(cemu_web PRIVATE cemu_core cemu_httpfs cemu_webgpu)
target_compile_definitions(cemu_web PRIVATE CEMU_WEB_WASMFS=1 CEMU_WEB_WEBGPU=1)
target_compile_options(cemu_web PRIVATE -flto=thin -include Common/precompiled.h)
target_link_options(cemu_web PRIVATE ${CEMU_LINK_FLAGS}
  -sWASMFS=1 -sFORCE_FILESYSTEM=1 -sEXPORTED_RUNTIME_METHODS=callMain,ENV,HEAPU8,HEAP32
  "-sDEFAULT_LIBRARY_FUNCS_TO_INCLUDE=$stringToNewUTF8,$UTF8ToString,$GL"
  -sMODULARIZE=1 -sEXPORT_NAME=CemuModule -sENVIRONMENT=web,worker -sINVOKE_RUN=0
  --use-port=emdawnwebgpu -sJSPI=1 -sOFFSCREENCANVAS_SUPPORT=1 "-sOFFSCREENCANVASES_TO_PTHREAD=''" --post-js ${WEB_SRC}/wasmjit_share.js)
set_target_properties(cemu_web PROPERTIES SUFFIX ".js")

# Standalone minimal zstd block decompressor (~45 KB, no pthreads) for Web Shell .wua inspection
set(ZSTD_WEB_SRCS
  ${WEB_SRC}/zstd_web.c
  ${DEPS}/zstd/lib/common/debug.c
  ${DEPS}/zstd/lib/common/entropy_common.c
  ${DEPS}/zstd/lib/common/error_private.c
  ${DEPS}/zstd/lib/common/fse_decompress.c
  ${DEPS}/zstd/lib/common/xxhash.c
  ${DEPS}/zstd/lib/common/zstd_common.c
  ${DEPS}/zstd/lib/decompress/huf_decompress.c
  ${DEPS}/zstd/lib/decompress/zstd_ddict.c
  ${DEPS}/zstd/lib/decompress/zstd_decompress.c
  ${DEPS}/zstd/lib/decompress/zstd_decompress_block.c)
add_custom_command(
  OUTPUT ${CMAKE_BINARY_DIR}/zstd_web.wasm
  COMMAND ${CMAKE_C_COMPILER} -Os
    -I${DEPS}/zstd/lib -I${DEPS}/zstd/lib/common
    -DZSTD_DISABLE_ASM=1 -DZSTD_LEGACY_SUPPORT=0 -DZSTD_STATIC_LINKING_ONLY=1
    -sSTANDALONE_WASM=1 --no-entry
    -sINITIAL_MEMORY=1048576 -sALLOW_MEMORY_GROWTH=0
    -Wl,--export=zstd_in_buf -Wl,--export=zstd_out_buf -Wl,--export=zstd_decompress_block
    ${ZSTD_WEB_SRCS} -o ${CMAKE_BINARY_DIR}/zstd_web.wasm
  DEPENDS ${ZSTD_WEB_SRCS}
  COMMENT "Building standalone zstd_web.wasm for .wua metadata inspection"
  VERBATIM)
add_custom_target(zstd_web ALL DEPENDS ${CMAKE_BINARY_DIR}/zstd_web.wasm)
add_dependencies(cemu_web zstd_web)
