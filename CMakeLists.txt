cmake_minimum_required(VERSION 3.14)
project(zcs C)

# zcs_server 收口版（2026-12）：流媒体/协议/会话全部由 zmedia-server（源码内联）提供，
# 本工程只保留云存储业务（槽位/PS录制/回放/平台API）与平台对接。
if (WIN32)
    add_compile_definitions(WIN32_LEAN_AND_MEAN)
endif ()
if(MSVC)
    add_compile_options(/utf-8 /wd4819)
endif()

set(ZCS_VERSION_MAJOR 0)
set(ZCS_VERSION_MINOR 5)
set(ZCS_VERSION_PATCH 0)

option(ZCS_BUILD_SHARED "Build shared ZCS library" OFF)
option(ZCS_BUILD_TESTS "Build ZCS automated tests" OFF)
option(ZN_BUILD_EXAMPLES "Build ZCS demo executables" ON)
option(ZCS_BUILD_FUZZ "Build fuzz targets" OFF)

# 方案B：以 add_subdirectory 内联 zmedia-server 源码（三方库模块依赖）。
# 改完 zmedia-server 源码后，zcs_server 重新构建即生效，无需 install / 拷贝。
set(ZMS_SOURCE_DIR "" CACHE PATH "Path to zmedia-server source tree (default: 3rdpart/zmedia-server submodule)")
if (NOT ZMS_SOURCE_DIR)
    # 优先用 submodule（3rdpart/zmedia-server）；未初始化时回退到同级 ../zmedia-server（本地开发）。
    if (EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/zmedia-server/include/zms/sdk/streaming.h")
        set(ZMS_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/zmedia-server")
    else ()
        get_filename_component(_zms_sibling "${CMAKE_CURRENT_SOURCE_DIR}/../zmedia-server" ABSOLUTE)
        if (EXISTS "${_zms_sibling}/include/zms/sdk/streaming.h")
            set(ZMS_SOURCE_DIR "${_zms_sibling}")
        endif ()
        unset(_zms_sibling)
    endif ()
endif ()
if (NOT ZMS_SOURCE_DIR OR NOT EXISTS "${ZMS_SOURCE_DIR}/include/zms/sdk/streaming.h")
    message(FATAL_ERROR
        "zmedia-server source not found. Run 'git submodule update --init --recursive', "
        "or pass -DZMS_SOURCE_DIR=<path>.")
endif ()

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/build.local.cmake OPTIONAL)
if (ZCS_BUILD_TESTS)
    include(CTest)
    enable_testing()
endif ()

# vendored SQLite amalgamation：固定版本，避免各平台/CI 依赖系统 sqlite。
add_library(sqlite3 STATIC ${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/sqlite3/sqlite3.c)
target_include_directories(sqlite3 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/sqlite3)
target_compile_definitions(sqlite3 PRIVATE
    SQLITE_THREADSAFE=1
    SQLITE_DEFAULT_WAL_SYNCHRONOUS=1
    SQLITE_OMIT_LOAD_EXTENSION
    SQLITE_DQS=0)
if (MSVC)
    target_compile_options(sqlite3 PRIVATE /w)
else ()
    target_compile_options(sqlite3 PRIVATE -w)
endif ()

# 内联 zmedia-server：以子工程构建 zms 及其传递依赖（znet/zbase/lib*/zmedia_core）。
# zcs_server 只用 RTSP，关闭 WebRTC/SRT；作为子工程时跳过 zms 的安装/示例/测试。
set(ZMS_AS_SUBPROJECT  ON  CACHE BOOL "" FORCE)
set(ZMS_ENABLE_WEBRTC  OFF CACHE BOOL "" FORCE)
set(ZMS_ENABLE_SRT     OFF CACHE BOOL "" FORCE)
set(ZMS_BUILD_TESTS    OFF CACHE BOOL "" FORCE)
set(ZMS_BUILD_FUZZ     OFF CACHE BOOL "" FORCE)
add_subdirectory(${ZMS_SOURCE_DIR} ${CMAKE_BINARY_DIR}/_zmedia-server)

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/zcs_sources.cmake)

# 业务层：只引用 zms 公共头 + 本地业务头。
set(ZCS_LAYER_DEFS "")
list(APPEND ZCS_LAYER_DEFS
    "ZCS_VERSION_STRING=\"${ZCS_VERSION_MAJOR}.${ZCS_VERSION_MINOR}.${ZCS_VERSION_PATCH}\"")
add_library(zcs_business OBJECT ${ZCS_BUSINESS_SOURCES})
target_include_directories(zcs_business PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/sqlite3)
# 经 zms 目标继承 include（zms/zn/zb/mov-*）与平台宏（OS_WINDOWS 等，zbase PUBLIC 导出）。
target_link_libraries(zcs_business PRIVATE zms)
target_compile_definitions(zcs_business PRIVATE ${ZCS_LAYER_DEFS})
if (MSVC)
    target_compile_definitions(zcs_business PRIVATE _CRT_SECURE_NO_WARNINGS)
endif ()
set_target_properties(zcs_business PROPERTIES C_STANDARD 99 C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON)

if (ZCS_BUILD_SHARED)
    add_library(zcs SHARED $<TARGET_OBJECTS:zcs_business>)
    target_compile_definitions(zcs PRIVATE ZCS_EXPORTS)
else ()
    add_library(zcs STATIC $<TARGET_OBJECTS:zcs_business>)
endif ()
target_include_directories(zcs
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
        ${ZMS_SOURCE_DIR}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
# zms 以 PUBLIC 传递 znet/zbase/lib*/zmedia_core；LinkOnly 的 zmedia_core 也会随静态链接带上。
target_link_libraries(zcs PUBLIC zms)
target_link_libraries(zcs PRIVATE sqlite3)
if(WIN32)
    target_link_libraries(zcs PRIVATE ws2_32)
endif()
target_compile_definitions(zcs PUBLIC
    "ZCS_VERSION_STRING=\"${ZCS_VERSION_MAJOR}.${ZCS_VERSION_MINOR}.${ZCS_VERSION_PATCH}\"")
set_target_properties(zcs PROPERTIES OUTPUT_NAME zcs C_STANDARD 99 C_STANDARD_REQUIRED ON
    POSITION_INDEPENDENT_CODE ON)

if (ZN_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif ()
if (ZCS_BUILD_TESTS)
    add_subdirectory(tests)
endif ()
if (ZCS_BUILD_FUZZ)
    add_subdirectory(fuzz)
endif ()

install(TARGETS zcs
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)
install(DIRECTORY include/zcs DESTINATION include FILES_MATCHING PATTERN "*.h")
