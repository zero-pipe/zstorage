/**
 * @file webapi_zcs_playback.c
 * @brief 云存储槽位回放：start / stop。
 *
 * 回放只走 RTSP，且只在 CS 桌面客户端使用。本接口只登记并打开 VOD 源、返回
 * app/stream 等元信息，**不产生任何 URL**（rtsp URL 由 zweb-server 拼装）；web 端
 * 没有回放入口。fMP4 回放不启用（平台只录 PS）。
 *
 * 槽位数据区是标准 MPEG-PS，file_reader 已按 .zslot 容器解析（含关键帧索引 seek）。
 * 这里只是把它注册成一个 VOD 媒体源，出流交给既有 egress，播放器按返回的
 * app/stream 拉 RTSP。
 *
 * 路径（A 族控制面，分组前缀 zcs_server/）：
 *   /index/api/zcs_server/playback/start  slot=<id> [channel=<key>] [start=<ms>] [app=] [stream=]
 *   /index/api/zcs_server/playback/stop   app= stream=
 *
 * 拖动进度条由客户端 stop + start(start=<段内偏移>) 重建会话，不提供运行中 seek：
 * 正在出流的会话 reader 由各自 poller 驱动，跨线程改其 demux/fifo 不安全。
 */
#include "host/zcs_webapi.h"
#include "zms/ops/api/webapi/webapi.h"
#include "zms/vod/io/source.h"
#include "zms/core/event.h"
#include "zms/core/stream/hub.h"
#include "zcs/egress/recorder/zcs_record_task.h"
#include "zcs/storage/zcs_db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 查找回放 VOD 源，兼容规范名（open 时流名会被规范化加后缀）。
static zms_media_source *zcs_find_playback_src(const zcs_query *q, const char *app)
{
    zms_media_source *src;

    src = zms_media_source_find_api_ex(ZMS_SCHEMA_RTMP, q->vhost, app, q->stream);
    if (src) {
        return src;
    }
    {
        char canon[ZMS_STREAM_MAX];

        canon[0] = '\0';
        zms_vod_canonical_stream(q->stream, canon, sizeof(canon));
        if (canon[0] && strcmp(canon, q->stream) != 0) {
            src = zms_media_source_find_api_ex(ZMS_SCHEMA_RTMP, q->vhost, app, canon);
        }
    }
    return src;
}

size_t webapi_handle_zcs_playback_start(const zcs_query *q, char *body, size_t body_cap,
                                       int *http_status)
{
    zms_media_source *src;
    char path[1024];
    char stream[ZMS_STREAM_MAX];
    const char *app;
    const char *slot_src;
    uint32_t slot = 0;
    int64_t object_id = 0;
    int format = 1;
    uint64_t start_ms = 0;
    uint64_t dur;

    *http_status = 200;
    slot_src = q->slot[0] ? q->slot : q->slots;
    if (q->object[0]) {
        object_id = (int64_t)strtoll(q->object, NULL, 10);
    }
    if (!q->object[0] && !slot_src[0]) {
        return zcs_respond_json(ZMS_API_INVALID_ARGS, "missing slot/object", NULL, body, body_cap);
    }
    if (slot_src[0]) {
        slot = (uint32_t)strtoul(slot_src, NULL, 10);
    }
    app = q->app[0] ? q->app : "playback";
    if (q->stream[0]) {
        snprintf(stream, sizeof(stream), "%s", q->stream);
    } else if (q->channel[0]) {
        snprintf(stream, sizeof(stream), "%s_%s", q->channel,
                 object_id > 0 ? q->object : slot_src);
    } else {
        snprintf(stream, sizeof(stream), "ps_%s", object_id > 0 ? q->object : slot_src);
    }
    if (object_id > 0) {
        if (zcs_record_object_locate(object_id, &format, path, sizeof(path)) != 0) {
            return zcs_respond_json(ZMS_API_NOT_FOUND, "object not found", NULL, body, body_cap);
        }
        if (format == ZCS_FMT_FMP4) {
            /* 回放只走 RTSP；fMP4 回放不启用（平台只录 PS），不产生任何 URL。 */
            return zcs_respond_json(ZMS_API_OTHER_FAILED,
                                   "fMP4 回放未启用：平台只录 PS，CS 回放只走 RTSP",
                                   NULL, body, body_cap);
        }
    } else if (zcs_record_slot_path(slot, path, sizeof(path)) != 0) {
        return zcs_respond_json(ZMS_API_NOT_FOUND, "slot not found", NULL, body, body_cap);
    }
    src = zms_vod_source_open_vhost(q->vhost, app, stream, path, zms_media_events_poller());
    if (!src) {
        return zcs_respond_json(ZMS_API_OTHER_FAILED, "open object failed", NULL, body, body_cap);
    }
    if (q->start[0]) {
        start_ms = (uint64_t)strtoull(q->start, NULL, 10);
    }
    /*
     * 只记录起始偏移，不在此 seek 共享 publisher：回放走纯 RTSP，偏移由会话的
     * play lane 在它自己的 poller 上 seek（避免控制面线程与媒体面泵并发动同一份
     * demux/fifo）。RTSP 首 PLAY 从 URL 的 ?start= 或这里的兜底取偏移。
     */
    zms_vod_source_set_initial_seek_ms(src, start_ms);
    dur = zms_vod_source_duration_ms(src);
    return (size_t)snprintf(body, body_cap,
                            "{\"code\":0,\"msg\":\"success\",\"data\":{\"app\":\"%s\","
                            "\"stream\":\"%s\",\"slot\":%u,\"object\":%lld,\"format\":%d,"
                            "\"start\":%llu,\"duration\":%llu}}",
                            app, stream, slot, (long long)object_id, format,
                            (unsigned long long)start_ms, (unsigned long long)dur);
}

size_t webapi_handle_zcs_playback_stop(const zcs_query *q, char *body, size_t body_cap,
                                      int *http_status)
{
    zms_media_source *src;
    const char *app;

    *http_status = 200;
    app = q->app[0] ? q->app : "playback";
    if (!q->stream[0]) {
        return zcs_respond_json(ZMS_API_INVALID_ARGS, "missing stream", NULL, body, body_cap);
    }
    src = zcs_find_playback_src(q, app);
    if (src && zms_media_source_is_vod(src)) {
        zms_vod_source_stop(src);
    }
    return zcs_respond_json(ZMS_API_SUCCESS, "success", NULL, body, body_cap);
}
