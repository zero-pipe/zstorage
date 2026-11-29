/**
 * @file flv_vod.c
 * @brief HTTP-FLV / WS-FLV 点播（录像）回放。
 *
 * 复用 zcs_vod_flv_muxer（恢复自历史实现）+ 每会话 play lane：
 *   GET /<app>/<stream>.flv?start=<ms>&end=<ms>[&seek=<sec>]
 *   - start/end：段内相对毫秒（与 RTSP 回放 ?start= 同域）；缺省 start=0、end=片尾。
 *   - 若请求带 Upgrade: websocket，则握手后以 WS 二进制帧推送同一份 FLV 字节流。
 *
 * 生命周期与 RTSP 回放一致：源由 zcs_vod_source 打开，lane 记账 reader/lane_ref，
 * 断开时经 zcs_http_session_stop_stream → play_binding 释放，绝不提前 free。
 */
#include "session/http/session_internal.h"
#include "zcs/core/event.h"
#include "zcs/core/stream/buffer.h"
#include "zcs/core/stream/hub.h"
#include "zcs/play/sink.h"
#include "zcs/protocol/http/request_reader.h"
#include "zcs/protocol/http/route.h"
#include "zcs/protocol/http/websocket/framer.h"
#include "zcs/protocol/http/websocket/handshake.h"
#include "zcs/vod/io/source.h"
#include "zcs/vod/play/flv_muxer.h"
#include "zcs/vod/play/play_lane.h"
#include "zn/net/tcp_server.h"
#include "zn/poller/poller.h"
#include "zn/platform.h"
#include "zn/util/buf.h"
#include "zn/util/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZCS_FLV_OUT_PENDING_HW (128u * 1024u)
#define ZCS_FLV_TICK_MAX 24
#define ZCS_FLV_IDLE_FINISH_MS 3000u
#define ZCS_FLV_INIT_CAP (64u * 1024u)

/* ── 查询参数 ─────────────────────────────────────────────────────────── */

static int query_ms(const char *path, const char *key, uint64_t *out)
{
    const char *q = path ? strchr(path, '?') : NULL;
    char token[32];
    const char *p;

    if (!q || !key || !out) {
        return 0;
    }
    snprintf(token, sizeof(token), "%s=", key);
    p = strstr(q, token);
    if (!p) {
        return 0;
    }
    *out = (uint64_t)strtoull(p + strlen(token), NULL, 10);
    return 1;
}

static int query_sec_ms(const char *path, const char *key, uint64_t *out)
{
    const char *q = path ? strchr(path, '?') : NULL;
    char token[32];
    const char *p;

    if (!q || !key || !out) {
        return 0;
    }
    snprintf(token, sizeof(token), "%s=", key);
    p = strstr(q, token);
    if (!p) {
        return 0;
    }
    *out = (uint64_t)(strtod(p + strlen(token), NULL) * 1000.0 + 0.5);
    return 1;
}

/* ── 发送（HTTP 裸发 / WS 套二进制帧）────────────────────────────────── */

static int flv_send_payload(zcs_http_session *hs, const void *data, size_t len)
{
    if (!hs || !hs->tcp || !data || len == 0) {
        return -1;
    }
    if (hs->ws_mode) {
        uint8_t whdr[10];
        size_t whlen = zcs_ws_framer_server_binary_hdr(whdr, sizeof(whdr), len);

        if (whlen == 0 || zn_tcp_session_send(hs->tcp, whdr, whlen) != ZN_OK) {
            return -1;
        }
    }
    return zn_tcp_session_send(hs->tcp, data, len) == ZN_OK ? 0 : -1;
}

static int flv_mux_next(void *muxer, uint8_t *out, size_t cap, size_t *out_len)
{
    return zcs_vod_flv_muxer_next((zcs_vod_flv_muxer *)muxer, out, cap, out_len);
}

/* 结束并关闭：先停流释放 lane/reader（幂等），再关 TCP。 */
static void flv_finish(zcs_http_session *hs)
{
    if (!hs) {
        return;
    }
    if (hs->tcp) {
        zn_tcp_session_flush(hs->tcp);
    }
    zcs_http_session_stop_stream(hs);
    if (hs->tcp) {
        zn_tcp_session_close(hs->tcp);
    }
}

void zcs_http_session_stream_flush(zcs_http_session *hs)
{
    zn_poller *pol;
    int i;
    int idle = 0;

    if (!hs || !hs->tcp || !hs->vod_muxer) {
        return;
    }
    if (hs->state != ZCS_HTTP_SESSION_STATE_STREAMING &&
        hs->state != ZCS_HTTP_SESSION_STATE_WS_STREAMING) {
        return;
    }
    pol = zn_tcp_session_poller(hs->tcp);
    if (hs->vod_lane) {
        zcs_vod_play_lane_demux_fill(hs->vod_lane, 32);
    }
    for (i = 0; i < ZCS_FLV_TICK_MAX; ++i) {
        zn_buf *buf = NULL;
        size_t n = 0;
        int r;

        if (zn_tcp_session_out_pending(hs->tcp) > ZCS_FLV_OUT_PENDING_HW) {
            break;
        }
        zn_tcp_session_flush(hs->tcp);
        r = zcs_sink_pull(flv_mux_next, hs->vod_muxer, pol, ZCS_FLV_INIT_CAP, ZCS_HTTP_SEND_BUF_MAX,
                          &buf, &n);
        if (r > 0) {
            int ws = flv_send_payload(hs, zn_buf_data(buf), n);

            zn_buf_unref(buf);
            if (ws != 0) {
                flv_finish(hs);
                return;
            }
            hs->flv_last_data_ms = zn_monotonic_ms();
            idle = 0;
        } else if (r < 0) {
            /* muxer 错误或缓冲超上限：结束会话，避免空转。 */
            flv_finish(hs);
            return;
        } else {
            idle = 1;
            break;
        }
    }
    zn_tcp_session_flush(hs->tcp);

    if (zcs_vod_flv_muxer_end_reached((const zcs_vod_flv_muxer *)hs->vod_muxer)) {
        flv_finish(hs);
        return;
    }
    if (idle && hs->vod_lane) {
        zcs_vod_buffer_reader *rd = zcs_vod_play_lane_buffer_reader(hs->vod_lane);
        uint64_t now = zn_monotonic_ms();

        if (rd && zcs_vod_buffer_reader_lag(rd) == 0 &&
            now - hs->flv_last_data_ms > ZCS_FLV_IDLE_FINISH_MS) {
            flv_finish(hs);
        }
    }
}

/* ── 启动一次 FLV 回放 ───────────────────────────────────────────────── */

static void flv_vod_start(zcs_http_session *hs, zcs_media_source *src,
                          const zcs_http_request *req, const char *app, const char *stream)
{
    zn_poller *pol;
    zcs_vod_play_lane *lane;
    zcs_vod_flv_muxer *muxer;
    zcs_vod_buffer_reader *rd;
    uint64_t start_ms = 0;
    uint64_t end_ms = 0;
    uint64_t dur_ms;
    uint64_t play_ms;
    const uint8_t *vcfg = NULL, *acfg = NULL;
    size_t vlen = 0, alen = 0;
    int ws;
    const char *ws_key;
    uint8_t flv_hdr[64];
    size_t flv_hdr_len = 0;
    char hdr[384];
    int n;

    pol = zn_tcp_session_poller(hs->tcp);
    if (!pol) {
        zcs_http_response_send_error(hs, 503, "Service Unavailable");
        return;
    }
    ws = zcs_http_req_is_ws_upgrade(req);
    ws_key = ws ? zcs_http_req_header(req, "Sec-WebSocket-Key") : NULL;
    if (ws && (!ws_key || !ws_key[0])) {
        zcs_http_response_send_error(hs, 400, "Bad Request");
        return;
    }
    if (!zcs_http_session_authorize_play(hs, ws ? "ws-flv" : "http-flv", src)) {
        zcs_http_response_send_error(hs, 403, "Forbidden");
        return;
    }

    /* 起点：start(ms) 优先；否则兼容 seek/t（秒）。终点：end(ms)，缺省为片尾。 */
    if (!query_ms(req->path, "start", &start_ms)) {
        if (!query_sec_ms(req->path, "seek", &start_ms)) {
            (void)query_sec_ms(req->path, "t", &start_ms);
        }
    }

    lane = zcs_vod_play_lane_open(src, pol);
    if (!lane) {
        zn_warn("HTTP-FLV vod lane open failed: app=%s stream=%s", app, stream);
        zcs_http_response_send_error(hs, 404, "Not Found");
        return;
    }
    dur_ms = zcs_vod_source_duration_ms(src);
    if (dur_ms > 0 && start_ms > dur_ms) {
        start_ms = dur_ms;
    }
    play_ms = start_ms > 0 ? zcs_vod_play_lane_seek_ms(lane, start_ms)
                           : zcs_vod_play_lane_prepare(lane, 0);
    zcs_vod_play_lane_prefill(lane);

    if (query_ms(req->path, "end", &end_ms) && dur_ms > 0 && end_ms > dur_ms) {
        end_ms = dur_ms;
    }
    if (end_ms == 0) {
        end_ms = dur_ms; /* 未指定则播到片尾 */
    }
    if (end_ms > 0 && end_ms <= play_ms) {
        /* 边界异常（结束早于起点）：至少给一个短窗口，避免 0 长。 */
        end_ms = dur_ms > play_ms ? dur_ms : play_ms + 1000u;
    }

    rd = zcs_vod_play_lane_buffer_reader(lane);
    muxer = zcs_vod_flv_muxer_create_reader(src, rd);
    if (!muxer) {
        zcs_vod_play_lane_close(lane);
        zcs_http_response_send_error(hs, 500, "Internal Server Error");
        return;
    }
    vcfg = zcs_vod_play_lane_video_config(lane, &vlen);
    acfg = zcs_vod_play_lane_audio_config(lane, &alen);
    zcs_vod_flv_muxer_configure(muxer, vcfg, vlen, acfg, alen, dur_ms);
    zcs_vod_flv_muxer_set_http_realtime_pace(muxer, 1);
    zcs_vod_flv_muxer_set_end_ms(muxer, end_ms);
    zcs_vod_flv_muxer_seek(muxer, play_ms > UINT32_MAX ? UINT32_MAX : (uint32_t)play_ms);
    zcs_vod_flv_muxer_bind_poller(muxer, pol);
    zcs_vod_flv_muxer_bind_source(muxer, src);

    /* 绑定会话（teardown 由 play_binding 统一释放 lane/reader）。 */
    hs->source = src;
    hs->vod_lane = lane;
    hs->vod_muxer = muxer;
    hs->flv_end_ms = end_ms;
    hs->flv_last_data_ms = zn_monotonic_ms();
    hs->play_event = ws ? "ws-flv" : "http-flv";
    zcs_media_source_reader_add(src);
    hs->reader_attached = 1;
    hs->play_start_ms = zn_monotonic_ms();
    zcs_media_event_play(src, hs->play_event);

    /* FLV 文件头。 */
    if (zcs_vod_flv_muxer_start(muxer, src->has_audio, src->has_video, flv_hdr, sizeof(flv_hdr),
                                &flv_hdr_len) != ZN_OK ||
        flv_hdr_len == 0) {
        flv_finish(hs);
        return;
    }

    if (ws) {
        char accept[40];
        char wshdr[256];

        if (zcs_ws_handshake_accept(ws_key, accept, sizeof(accept)) != 0) {
            flv_finish(hs);
            return;
        }
        n = (int)zcs_ws_handshake_response(wshdr, sizeof(wshdr), accept);
        if (n <= 0) {
            flv_finish(hs);
            return;
        }
        hs->ws_mode = 1;
        if (zn_tcp_session_send(hs->tcp, wshdr, (size_t)n) != ZN_OK) {
            flv_finish(hs);
            return;
        }
    } else {
        n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 200 OK\r\n"
                     "Connection: close\r\n"
                     "Content-Type: video/x-flv\r\n"
                     "Access-Control-Allow-Origin: *\r\n"
                     "Accept-Ranges: none\r\n"
                     "X-Vod-Duration-Ms: %llu\r\n"
                     "X-Vod-Seek-Query: start=<ms>|end=<ms>\r\n\r\n",
                     (unsigned long long)dur_ms);
        if (n <= 0 || zn_tcp_session_send(hs->tcp, hdr, (size_t)n) != ZN_OK) {
            flv_finish(hs);
            return;
        }
    }

    hs->state = ws ? ZCS_HTTP_SESSION_STATE_WS_STREAMING : ZCS_HTTP_SESSION_STATE_STREAMING;
    if (flv_send_payload(hs, flv_hdr, flv_hdr_len) != 0) {
        flv_finish(hs);
        return;
    }
    zn_info("HTTP-FLV vod play: app=%s stream=%s ws=%d seek=%llu end=%llu dur=%llu",
            app, stream, ws, (unsigned long long)play_ms, (unsigned long long)end_ms,
            (unsigned long long)dur_ms);
    zcs_http_session_stream_flush(hs);
}

/* ── 路由 ─────────────────────────────────────────────────────────────── */

static zcs_media_source *flv_find_src(const zcs_http_request *req, const char *app,
                                      const char *stream)
{
    char vhost[ZCS_VHOST_MAX];

    zcs_http_request_vhost(req, vhost, sizeof(vhost));
    return zcs_media_source_find_for_play_ex(ZCS_SCHEMA_RTSP, vhost, app, stream);
}

static int flv_route_match(const zcs_http_request *req)
{
    char app[ZCS_APP_MAX];
    char stream[ZCS_STREAM_MAX];
    uint64_t seek = 0;
    zcs_media_source *src;

    if (!req || !req->path[0]) {
        return 0;
    }
    /* 管理 API 与根路径不接管。 */
    if (strncmp(req->path, "/index", 6) == 0) {
        return 0;
    }
    zcs_http_route_parse_flv_path(req->path, app, stream, &seek);
    if (!app[0] || !stream[0]) {
        return 0;
    }
    src = flv_find_src(req, app, stream);
    /* 仅接管 VOD（点播/回放）源；直播 FLV 不在本期范围。 */
    return src && zcs_media_source_is_vod(src);
}

static void flv_route_handle(zcs_http_session *hs, const zcs_http_request *req)
{
    char app[ZCS_APP_MAX];
    char stream[ZCS_STREAM_MAX];
    uint64_t seek = 0;
    zcs_media_source *src;

    if (!hs || !req) {
        return;
    }
    if (strcmp(req->method, "GET") != 0) {
        zcs_http_response_send_error(hs, 405, "Method Not Allowed");
        return;
    }
    zcs_http_route_parse_flv_path(req->path, app, stream, &seek);
    if (!app[0] || !stream[0]) {
        zcs_http_response_send_error(hs, 400, "Bad Request");
        return;
    }
    src = flv_find_src(req, app, stream);
    if (!src || !zcs_media_source_is_vod(src)) {
        zcs_http_response_send_error(hs, 404, "Not Found");
        return;
    }
    if (hs->state == ZCS_HTTP_SESSION_STATE_STREAMING ||
        hs->state == ZCS_HTTP_SESSION_STATE_WS_STREAMING ||
        hs->state == ZCS_HTTP_SESSION_STATE_FILE_SENDING ||
        hs->state == ZCS_HTTP_SESSION_STATE_HLS_SENDING) {
        zcs_http_session_stop_stream(hs);
    }
    flv_vod_start(hs, src, req, app, stream);
}

static const zcs_http_route_ops k_flv_vod_route = {
    .name = "flv-vod",
    .match = flv_route_match,
    .handle = flv_route_handle,
};

void zcs_http_flv_routes_register(void)
{
    zcs_http_route_register(&k_flv_vod_route);
}
