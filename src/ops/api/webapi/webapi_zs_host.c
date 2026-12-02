/**
 * @file webapi_zs_host.c
 * @brief 把 zstorage 的 /index/api/zstorage/* 路由挂到 libzms 的 WebAPI 分派钩子。
 *
 * libzms 完成鉴权后、内置路由之前回调本文件；这里解析 query 并复用原有
 * webapi_zs_record.c / webapi_zs_playback.c 处理器（业务行为不变）。
 */
#include "host/webapi_host.h"
#include "zcs/egress/recorder/zs_record_task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int hex_nibble(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/** 与 zms 内置 WebAPI 一致：query value 做 %XX / '+' 解码后再交给业务。 */
static void host_copy_decoded(char *dst, size_t cap, const char *val, size_t vlen)
{
    size_t i, n = 0;

    if (cap == 0)
        return;
    for (i = 0; i < vlen && n + 1 < cap; ++i) {
        if (val[i] == '%' && i + 2 < vlen) {
            int hi = hex_nibble(val[i + 1]);
            int lo = hex_nibble(val[i + 2]);

            if (hi >= 0 && lo >= 0) {
                dst[n++] = (char)((hi << 4) | lo);
                i += 2;
                continue;
            }
        }
        dst[n++] = val[i] == '+' ? ' ' : val[i];
    }
    dst[n] = '\0';
}

/* zms 解析后的字段不透过 SDK 边界；这里只解析 zs_* 路由需要的键。 */
static void host_parse_query(const char *query, zms_webapi_query_map *q)
{
    const char *p;

    if (!query)
        return;
    for (p = query; p && *p; p = strchr(p, '&') ? strchr(p, '&') + 1 : NULL) {
        const char *eq = strchr(p, '=');
        const char *key;
        const char *val;
        size_t klen, vlen;
        char *dst = NULL;
        size_t cap = 0;

        if (!eq)
            continue;
        key = p;
        klen = (size_t)(eq - p);
        val = eq + 1;
        vlen = strlen(val);
#define BIND(k, field)                                                                             \
    if (klen == strlen(k) && strncmp(key, k, klen) == 0) {                                        \
        dst = q->field;                                                                            \
        cap = sizeof(q->field);                                                                    \
    }
        BIND("channel", channel)
        else BIND("url", url) else BIND("start", start) else BIND("end", end) else BIND("slot", slot) else BIND("slots", slots) else BIND("app", app) else BIND("stream", stream) else BIND("vhost", vhost)
#undef BIND
        if (dst && cap > 0) {
            host_copy_decoded(dst, cap, val, vlen);
        }
    }
}

/* 由 webapi_zs_record.c / webapi_zs_playback.c 提供 */
size_t webapi_handle_zs_record_start(const zms_webapi_query_map *q, char *body, size_t body_cap,
                                     int *http_status);
size_t webapi_handle_zs_record_stop(const zms_webapi_query_map *q, char *body, size_t body_cap,
                                    int *http_status);
size_t webapi_handle_zs_record_query(const zms_webapi_query_map *q, char *body, size_t body_cap,
                                     int *http_status);
size_t webapi_handle_zs_record_delete(const zms_webapi_query_map *q, char *body, size_t body_cap,
                                      int *http_status);
size_t webapi_handle_zs_node_status(char *body, size_t body_cap, int *http_status);
size_t webapi_handle_zs_playback_start(const zms_webapi_query_map *q, char *body, size_t body_cap,
                                       int *http_status);
size_t webapi_handle_zs_playback_stop(const zms_webapi_query_map *q, char *body, size_t body_cap,
                                      int *http_status);

static size_t zs_host_dispatch(void *user, const char *method, const char *path, const char *query,
                               int *http_status, char *body, size_t body_cap)
{
    zms_webapi_query_map q;
    size_t n = 0;

    (void)method;
    (void)user;
    if (strncmp(path, "/index/api/zstorage/", 20) != 0)
        return 0;
    memset(&q, 0, sizeof(q));
    host_parse_query(query, &q);
    path += 20;

    if (strcmp(path, "record/start") == 0)
        n = webapi_handle_zs_record_start(&q, body, body_cap, http_status);
    else if (strcmp(path, "record/stop") == 0)
        n = webapi_handle_zs_record_stop(&q, body, body_cap, http_status);
    else if (strcmp(path, "record/query") == 0)
        n = webapi_handle_zs_record_query(&q, body, body_cap, http_status);
    else if (strcmp(path, "record/delete") == 0)
        n = webapi_handle_zs_record_delete(&q, body, body_cap, http_status);
    else if (strcmp(path, "node/status") == 0)
        n = webapi_handle_zs_node_status(body, body_cap, http_status);
    else if (strcmp(path, "playback/start") == 0)
        n = webapi_handle_zs_playback_start(&q, body, body_cap, http_status);
    else if (strcmp(path, "playback/stop") == 0)
        n = webapi_handle_zs_playback_stop(&q, body, body_cap, http_status);
    return n;
}

void zcs_webapi_host_dispatch_install(void)
{
    zms_web_api_set_host_dispatch(zs_host_dispatch, NULL);
}
