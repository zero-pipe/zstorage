# zcs_server 业务层源码（收口后只保留云存储业务逻辑，其余全由安装版 libzms 提供）。

set(ZCS_BUSINESS_SOURCES
    # 槽位池 / PS 写入 / 时钟 / 配置 / 回放定位
    src/config/zcs_settings.c
    src/storage/zcs_clock.c
    src/storage/zcs_slot.c
    src/storage/zcs_pool.c
    src/storage/zcs_writer.c
    src/storage/zcs_db.c
    src/storage/zcs_config.c
    # PS 录制器与录制任务
    src/egress/recorder/egress_zcs_recorder.c
    src/egress/recorder/egress_zcs_record_task.c
    src/egress/recorder/zcs_sink.c
    # .zslot 回放 demuxer
    src/media/container/zslot/zslot_demuxer.c
    # 平台 API（录制/回放）
    src/host/zcs_webapi.c
    src/host/zcs_storage_hook.c
    src/host/zcs_hls_route.c
    src/ops/api/webapi/webapi_zcs_record.c
    src/ops/api/webapi/webapi_zcs_playback.c
    src/ops/api/webapi/webapi_zcs_host.c
    # 回放 FLV/WS-FLV 路由由安装版 libzms 原生提供（zcs_server 不再复制会话实现）
    # 组合根（server / hook 装配）
    src/ops/server/zcs_server.c
)
