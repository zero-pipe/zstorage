/**
 * @file zcs_webapi.h
 * @brief zcs_server 自己的 WebAPI 查询/JSON 助手。
 *
 * 只依赖 C 标准库，不引用 libzms 的私有 webapi 头；宿主钩子收到的原始 query
 * 由这里解析，响应体也由这里组装，保证业务层与 zms 内部结构解耦。
 */
#ifndef ZCS_HOST_ZCS_WEBAPI_H
#define ZCS_HOST_ZCS_WEBAPI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 解析后的 query 参数视图（字段为 NUL 结尾的定长缓冲）。 */
typedef struct zcs_query {
    char channel[128];
    char url[1024];
    char start[32];
    char end[32];
    char slot[32];
    char slots[256];
    char app[64];
    char stream[128];
    char vhost[64];
    char format[16];
    char object[32];
    char objects[256];
} zcs_query;

/** 解析 a=b&c=d 形式的原始 query；字段内做 %XX / '+' 解码。 */
void zcs_query_parse(const char *raw, zcs_query *q);

/** 通用 JSON 响应：{"code":code,"msg":msg}；extra 非空时并入（须为合法 JSON 片段）。 */
size_t zcs_respond_json(int code, const char *msg, const char *extra, char *body, size_t body_cap);

/** 向 body 追加格式化片段；溢出返回 -1，成功返回 0 并更新 *off。 */
int zcs_json_append(char *body, size_t body_cap, size_t *off, const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif /* ZCS_HOST_ZCS_WEBAPI_H */
