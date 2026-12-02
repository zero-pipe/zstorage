cmake_minimum_required(VERSION 3.14)
project(zcs C)

# zstorage 收口版（2026-12）：流媒体/协议/会话全部由安装版 libzms 提供，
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

# 安装版 libzms（cmake --install zmedia-server --prefix <dir>）
set(ZMS_PREFIX "" CACHE PATH "Prefix of installed zmedia-server (libzms.a + include/zms)")
if (NOT ZMS_PREFIX)
    message(FATAL_ERROR "ZMS_PREFIX is required; install zmedia-server and pass -DZMS_PREFIX=<prefix>")
endif ()
if (NOT EXISTS "${ZMS_PREFIX}/include/zms/sdk/streaming.h")
    message(FATAL_ERROR "Invalid ZMS_PREFIX: ${ZMS_PREFIX}/include/zms/sdk/streaming.h not found")
endif ()
find_library(ZMS_LIBRARY zms PATHS "${ZMS_PREFIX}/lib" "${ZMS_PREFIX}/lib64" REQUIRED)
find_library(ZNET_LIBRARY znet PATHS "${ZMS_PREFIX}/lib" REQUIRED)
# zms.a 的 WebRTC 目标引用 zice（ice_agent_*）；新安装包已随 zms 一并安装。
find_library(ZICE_LIBRARY zice PATHS "${ZMS_PREFIX}/lib" REQUIRED)

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/build.local.cmake OPTIONAL)
if (ZCS_BUILD_TESTS)
    include(CTest)
    enable_testing()
endif ()

# 保留 vendored 3rdpart：静态 zms.lib 的传递符号（znet/zbase/libmpeg/…/zmedia_core）
# 由这里提供。它们与 zms 构建时的 vendored 副本字节一致（收口前已比对）。
set(ZCS_KIT "${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/zmedia")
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
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/zbase)
add_subdirectory(3rdpart/znet)
foreach(_kit libcore libmpeg libflv libhls librtp libsdp libmov libmkv libdash)
    add_subdirectory(${ZCS_KIT}/${_kit})
endforeach()
foreach(_zcs_3p libflv libdash libhls libmkv libmpeg librtp libsdp libmov)
    if(TARGET ${_zcs_3p})
        if(MSVC)
            target_compile_options(${_zcs_3p} PRIVATE /wd4018 /wd4996 /wd4244)
        else()
            target_compile_options(${_zcs_3p} PRIVATE -w)
        endif()
    endif()
endforeach()

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/zcs_sources.cmake)

# 业务层：只引用 zms 公共头 + 本地业务头。
set(ZCS_LAYER_DEFS "")
list(APPEND ZCS_LAYER_DEFS
    "ZCS_VERSION_STRING=\"${ZCS_VERSION_MAJOR}.${ZCS_VERSION_MINOR}.${ZCS_VERSION_PATCH}\"")
add_library(zcs_business OBJECT ${ZCS_BUSINESS_SOURCES})
target_include_directories(zcs_business PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${ZMS_PREFIX}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/sqlite3
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/zbase/include
    ${CMAKE_CURRENT_SOURCE_DIR}/3rdpart/znet/include
    ${ZCS_KIT}/libmov/source
    ${ZCS_KIT}/libmov/include)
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
        ${ZMS_PREFIX}/include
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(zcs PUBLIC ${ZMS_LIBRARY} ${ZNET_LIBRARY} ${ZICE_LIBRARY}
    zbase libmpeg libflv libhls librtp libsdp libmov libmkv libdash zmedia_core)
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
