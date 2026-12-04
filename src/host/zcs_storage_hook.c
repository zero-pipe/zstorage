/**
 * @file zcs_storage_hook.c
 * @brief 云存储业务 webhook 实现：本地组装 JSON，再交给 libzms 的通用投递队列。
 */
#include "host/zcs_storage_hook.h"

#include "host/zcs_webapi.h"
#include "zcs/egress/recorder/zcs_record_task.h"
#include "zms/core/event.h"
#include "zms/ops/api/webhook/webhook_client.h"
#include "zb/os/sync.h"
#include "zn/util/timer.h"
#include "zn/util/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static zcs_settings g_cfg;
static unsigned g_http_port;
static unsigned g_rtsp_port;
static zn_poller_timer *g_timer;
static int64_t g_hook_index;
static zb_mutex *g_idx_mu;

static uint64_t next_hook_index(void)
{
    uint64_t idx;

    if (!g_idx_mu)
        g_idx_mu = zb_mutex_create(0);
    if (!g_idx_mu)
        return 0;
    zb_mutex_lock(g_idx_mu);
    idx = (uint64_t)++g_hook_index;
    zb_mutex_unlock(g_idx_mu);
    return idx;
}

static void json_escape(const char *src, char *dst, size_t cap)
{
    size_t n = 0;

    if (!dst || cap == 0)
        return;
    for (; src && *src && n + 1 < cap; ++src) {
        unsigned char c = (unsigned char)*src;

        if (c == '"' || c == '\\') {
            if (n + 2 >= cap)
                break;
            dst[n++] = '\\';
            dst[n++] = (char)c;
        } else if (c < 0x20) {
            if (n + 6 >= cap)
                break;
            n += (size_t)snprintf(dst + n, cap - n, "\\u%04x", c);
        } else {
            dst[n++] = (char)c;
        }
    }
    dst[n] = '\0';
}

static int append_common(char *body, size_t cap, size_t *off)
{
    char id[128];
    uint64_t idx = next_hook_index();

    json_escape(g_cfg.storage_server_id, id, sizeof(id));
    return zcs_json_append(body, cap, off, "\"mediaServerId\":\"%s\",\"hook_index\":%llu", id,
                          (unsigned long long)idx);
}

static int build_storage_info(char *body, size_t cap)
{
    char ip[128];
    char secret[256];
    uint32_t slots = 0;
    uint32_t free_slots = 0;
    uint64_t used_bytes = 0;
    uint64_t cap_bytes = 0;
    size_t off = 0;

    zcs_record_node_status(&slots, &free_slots, &used_bytes, &cap_bytes);
    json_escape(g_cfg.extern_ip[0] ? g_cfg.extern_ip : "127.0.0.1", ip, sizeof(ip));
    json_escape(g_cfg.api_secret, secret, sizeof(secret));
    if (zcs_json_append(body, cap, &off,
                       "{\"version\":\"%s\",\"type\":\"zcs_server\",\"ip\":\"%s\",\"hookIp\":\"%s\","
                       "\"streamIp\":\"%s\",\"secret\":\"%s\",\"httpPort\":%u,\"rtspPort\":%u,"
                       "\"capacityGb\":%llu,\"usedGb\":%llu,\"slots\":%u,\"freeSlots\":%u,",
                       ZCS_VERSION_STRING, ip, ip, ip, secret, g_http_port, g_rtsp_port,
                       (unsigned long long)(cap_bytes / (1024ull * 1024ull * 1024ull)),
                       (unsigned long long)(used_bytes / (1024ull * 1024ull * 1024ull)), slots,
                       free_slots) != 0) {
        return -1;
    }
    if (append_common(body, cap, &off) != 0 || zcs_json_append(body, cap, &off, "}") != 0) {
        return -1;
    }
    return 0;
}

static void post_storage_info(const char *url)
{
    char body[2048];

    if (!url || !url[0])
        return;
    if (build_storage_info(body, sizeof(body)) != 0)
        return;
    (void)zms_webhook_post_json(url, body);
}

static uint64_t keepalive_tick(void *user)
{
    int interval = g_cfg.keepalive_interval_sec > 0 ? g_cfg.keepalive_interval_sec : 30;

    (void)user;
    if (!g_cfg.hook_enable || !g_cfg.on_storage_keepalive[0])
        return 0;
    post_storage_info(g_cfg.on_storage_keepalive);
    return (uint64_t)interval * 1000u;
}

void zcs_storage_hook_configure(const zcs_settings *s)
{
    if (s)
        g_cfg = *s;
}

void zcs_storage_hook_start(unsigned http_port, unsigned rtsp_port)
{
    zn_poller *poller;

    g_http_port = http_port ? http_port : g_cfg.http_port;
    g_rtsp_port = rtsp_port ? rtsp_port : g_cfg.rtsp_port;
    if (!g_cfg.hook_enable)
        return;
    post_storage_info(g_cfg.on_storage_started);
    if (!g_cfg.on_storage_keepalive[0])
        return;
    poller = zms_media_events_poller();
    if (!poller)
        return;
    g_timer = zn_poller_do_delay(poller,
                                 (uint64_t)(g_cfg.keepalive_interval_sec > 0
                                                ? g_cfg.keepalive_interval_sec
                                                : 30) *
                                     1000u,
                                 keepalive_tick, NULL);
    zn_info("[zs-hook] storage keepalive started -> %s interval=%ds",
            g_cfg.on_storage_keepalive,
            g_cfg.keepalive_interval_sec > 0 ? g_cfg.keepalive_interval_sec : 30);
}

void zcs_storage_hook_stop(void)
{
    if (g_timer) {
        zn_poller_timer_cancel(g_timer);
        g_timer = NULL;
    }
}

void zcs_storage_hook_on_record_object(const char *channel, int format, const char *locator,
                                      int64_t start_ms, int64_t end_ms, int64_t file_size,
                                      int status)
{
    char body[1024];
    char esc_ch[256];
    char esc_loc[768];
    size_t off = 0;

    if (!g_cfg.hook_enable || !g_cfg.on_record_object[0] || !channel)
        return;
    json_escape(channel, esc_ch, sizeof(esc_ch));
    json_escape(locator ? locator : "", esc_loc, sizeof(esc_loc));
    if (zcs_json_append(body, sizeof(body), &off,
                       "{\"channel\":\"%s\",\"format\":%d,\"locator\":\"%s\","
                       "\"startTime\":%lld,\"endTime\":%lld,\"durationMs\":%lld,"
                       "\"fileSize\":%lld,\"status\":%d,",
                       esc_ch, format, esc_loc, (long long)start_ms, (long long)end_ms,
                       (long long)(end_ms - start_ms), (long long)file_size, status) != 0) {
        return;
    }
    if (append_common(body, sizeof(body), &off) != 0 ||
        zcs_json_append(body, sizeof(body), &off, "}") != 0) {
        return;
    }
    (void)zms_webhook_post_json(g_cfg.on_record_object, body);
}
