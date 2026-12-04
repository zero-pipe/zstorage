/**
 * @file webapi_zcs_host.c
 * @brief 把 zcs_server 的 /index/api/zcs_server/* 路由挂到 libzms 的 WebAPI 分派钩子。
 *
 * libzms 完成鉴权后、内置路由之前回调本文件；这里解析 query 并复用原有
 * webapi_zcs_record.c / webapi_zcs_playback.c 处理器（业务行为不变）。
 * query/JSON 助手在本地 zcs_webapi，不依赖 zms 私有 webapi 结构。
 */
#include "host/zcs_webapi.h"
#include "zms/ops/api/webapi/webapi.h"

#include <string.h>

/* 由 webapi_zcs_record.c / webapi_zcs_playback.c 提供 */
size_t webapi_handle_zcs_record_start(const zcs_query *q, char *body, size_t body_cap,
                                     int *http_status);
size_t webapi_handle_zcs_record_stop(const zcs_query *q, char *body, size_t body_cap,
                                    int *http_status);
size_t webapi_handle_zcs_record_list(char *body, size_t body_cap, int *http_status);
size_t webapi_handle_zcs_record_query(const zcs_query *q, char *body, size_t body_cap,
                                     int *http_status);
size_t webapi_handle_zcs_record_delete(const zcs_query *q, char *body, size_t body_cap,
                                      int *http_status);
size_t webapi_handle_zcs_node_status(char *body, size_t body_cap, int *http_status);
size_t webapi_handle_zcs_playback_start(const zcs_query *q, char *body, size_t body_cap,
                                       int *http_status);
size_t webapi_handle_zcs_playback_stop(const zcs_query *q, char *body, size_t body_cap,
                                      int *http_status);

static size_t zcs_host_dispatch(void *user, const char *method, const char *path, const char *query,
                               int *http_status, char *body, size_t body_cap)
{
    zcs_query q;
    size_t n = 0;

    (void)method;
    (void)user;
    if (strncmp(path, "/index/api/zcs_server/", 20) != 0)
        return 0;
    zcs_query_parse(query, &q);
    path += 20;

    if (strcmp(path, "record/start") == 0)
        n = webapi_handle_zcs_record_start(&q, body, body_cap, http_status);
    else if (strcmp(path, "record/stop") == 0)
        n = webapi_handle_zcs_record_stop(&q, body, body_cap, http_status);
    else if (strcmp(path, "record/list") == 0)
        n = webapi_handle_zcs_record_list(body, body_cap, http_status);
    else if (strcmp(path, "record/query") == 0)
        n = webapi_handle_zcs_record_query(&q, body, body_cap, http_status);
    else if (strcmp(path, "record/delete") == 0)
        n = webapi_handle_zcs_record_delete(&q, body, body_cap, http_status);
    else if (strcmp(path, "node/status") == 0)
        n = webapi_handle_zcs_node_status(body, body_cap, http_status);
    else if (strcmp(path, "playback/start") == 0)
        n = webapi_handle_zcs_playback_start(&q, body, body_cap, http_status);
    else if (strcmp(path, "playback/stop") == 0)
        n = webapi_handle_zcs_playback_stop(&q, body, body_cap, http_status);
    return n;
}

void zcs_webapi_host_dispatch_install(void)
{
    zms_web_api_set_host_dispatch(zcs_host_dispatch, NULL);
}
