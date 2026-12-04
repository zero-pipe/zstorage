/**
 * @file zcs_storage_hook.h
 * @brief 云存储业务 webhook：节点自注册/心跳/录像对象封口。
 *
 * URL 与载荷都由 zcs_server 自己维护；libzms 只提供通用 zms_webhook_post_json()。
 */
#ifndef ZCS_HOST_ZCS_STORAGE_HOOK_H
#define ZCS_HOST_ZCS_STORAGE_HOOK_H

#include "zcs/config/zcs_settings.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** 保存配置（启动时调用一次）。 */
void zcs_storage_hook_configure(const zcs_settings *s);

/** 服务监听就绪后调用：上报自注册体并启动心跳。 */
void zcs_storage_hook_start(unsigned http_port, unsigned rtsp_port);

/** 停止心跳（幂等）。 */
void zcs_storage_hook_stop(void);

/**
 * 录像对象封口通知（统一 on_record_object）。
 * @param channel  通道主键
 * @param format   1=ps 2=mp4 3=fmp4
 * @param locator  slot:<id> 或绝对路径
 * @param start_ms UTC 毫秒
 * @param end_ms   UTC 毫秒
 * @param file_size 数据字节数
 * @param status   2=sealed（统一 on_record_object 状态码）
 */
void zcs_storage_hook_on_record_object(const char *channel, int format, const char *locator,
                                      int64_t start_ms, int64_t end_ms, int64_t file_size,
                                      int status);

#ifdef __cplusplus
}
#endif

#endif /* ZCS_HOST_ZCS_STORAGE_HOOK_H */
