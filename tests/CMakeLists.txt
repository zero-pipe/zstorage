# ZCS automated tests (收口后)。
#
# 公共流媒体栈单测已由 zmedia-server（libzms）承担；这里只保留云存储业务
# （槽位/时钟/配置/回放定位）与宿主集成门禁。

function(zcs_add_test name)
    add_executable(${name} ${name}.c)
    target_include_directories(${name} PRIVATE ${PROJECT_SOURCE_DIR}/src)
    target_link_libraries(${name} PRIVATE zcs znet zmedia_core)
    if(MSVC)
        target_compile_definitions(${name} PRIVATE _CRT_SECURE_NO_WARNINGS)
    endif()
    add_test(NAME ${name} COMMAND ${name})
endfunction()

# 云存储业务单测
zcs_add_test(test_zcs_server_slot)
zcs_add_test(test_zcs_server_pool)
zcs_add_test(test_zcs_clock)
zcs_add_test(test_zcs_db)
zcs_add_test(test_zcs_sink_gc)
zcs_add_test(test_zcs_settings)

# 错误码风格检查（docs/stream-pipeline.md 第 7.1 节）：
# zn_err_t 函数不得 return -1（-1 == ZN_ERR_NOMEM）。
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME check_errno_style
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/check_errno_style.py
                     ${PROJECT_SOURCE_DIR}/src)
    add_test(NAME check_server_init
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/check_server_init.py
                     ${PROJECT_SOURCE_DIR}/src/ops/server/zcs_server.c)
endif()

# 端到端冒烟：起真实服务 → 推流 → FLV/HLS/WebAPI。
# 仅在有 ffmpeg 时执行推流部分；无 ffmpeg 时该部分 SKIP（不判失败）。
# 需要本机端口可用，故打 integration 标签：本地用
#   ctest -L integration        单独跑
#   ctest -LE integration       跳过（CI 单元测试作业默认跳过）
if(ZN_BUILD_EXAMPLES AND Python3_Interpreter_FOUND)
    add_test(NAME smoke_e2e
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/smoke_e2e.py)
    set_tests_properties(smoke_e2e PROPERTIES
        LABELS "integration"
        TIMEOUT 120
        ENVIRONMENT "ZCS_SERVER_BIN=$<TARGET_FILE:zcs-cli>")
    add_test(NAME zcs_record_playback_e2e
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/zcs_record_playback_e2e.py)
    set_tests_properties(zcs_record_playback_e2e PROPERTIES
        LABELS "integration"
        TIMEOUT 180
        ENVIRONMENT "ZCS_SERVER_BIN=$<TARGET_FILE:zcs-cli>;FFMPEG=E:/13_zero/tools/ffmpeg/bin/ffmpeg.exe;FFPROBE=E:/13_zero/tools/ffmpeg/bin/ffprobe.exe")
    add_test(NAME zcs_crash_recovery_e2e
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/zcs_crash_recovery_e2e.py)
    set_tests_properties(zcs_crash_recovery_e2e PROPERTIES
        LABELS "integration"
        TIMEOUT 240
        ENVIRONMENT "ZCS_SERVER_BIN=$<TARGET_FILE:zcs-cli>;FFMPEG=E:/13_zero/tools/ffmpeg/bin/ffmpeg.exe")
    add_test(NAME zcs_formats_e2e
             COMMAND ${Python3_EXECUTABLE}
                     ${PROJECT_SOURCE_DIR}/tests/zcs_formats_e2e.py)
    set_tests_properties(zcs_formats_e2e PROPERTIES
        LABELS "integration"
        TIMEOUT 240
        ENVIRONMENT "ZCS_SERVER_BIN=$<TARGET_FILE:zcs-cli>;FFMPEG=E:/13_zero/tools/ffmpeg/bin/ffmpeg.exe;FFPROBE=E:/13_zero/tools/ffmpeg/bin/ffprobe.exe")
endif()
