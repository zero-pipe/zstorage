/**
 * @file zcs_config.h
 * @brief 配置桥：把 [storage] 段的 INI 配置翻译成存储层参数。
 *
 * 放在 storage 层而不是 ops 层，是为了让 config.h 不反向依赖存储头文件；
 * 这里只做单位换算与默认值兜底，不做 IO。
 */
#ifndef ZMS_SRC_STORAGE_ZCS_CONFIG_H
#define ZMS_SRC_STORAGE_ZCS_CONFIG_H

#include "storage/zcs_pool.h"
#include "storage/zcs_writer.h"
#include "zcs/config/zcs_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ZCS_KB (1024ULL)
#define ZCS_MB (1024ULL * ZCS_KB)
#define ZCS_GB (1024ULL * ZCS_MB)

/** [storage] -> zcs_pool_opts（0/负值按默认值处理）。 */
void zcs_pool_opts_from_config(zcs_pool_opts *out, const zcs_settings *cfg);

/** [storage] -> zcs_writer_opts，绑定到一个通道。 */
void zcs_writer_opts_from_config(zcs_writer_opts *out, const zcs_settings *cfg, zcs_pool *pool,
                                uint32_t channel_id, const char *stream);

#ifdef __cplusplus
}
#endif

#endif /* ZMS_SRC_STORAGE_ZCS_CONFIG_H */
