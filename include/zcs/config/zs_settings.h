/**
 * @file zs_settings.h
 * @brief zstorage 本地配置（独立解析 INI，不依赖 zms 的 [storage] 结构）。
 *
 * 业务参数与回调地址都属于 zstorage，放在本仓库维护；libzms 只保留通用流媒体
 * 配置。启动时由组合根加载一次，再分发给存储池/录制器/webhook。
 */
#ifndef ZCS_CONFIG_ZS_SETTINGS_H
#define ZCS_CONFIG_ZS_SETTINGS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZS_SETTINGS_PATH_MAX 512

typedef struct zs_settings {
    /* [storage] */
    int enable;
    char dir[ZS_SETTINGS_PATH_MAX];
    uint64_t capacity_gb;
    int retention_days;
    int slot_size_mb;
    int index_kb;
    int free_watermark_pct;
    int flush_kb;
    int flush_ms;
    int slot_max_second;
    int seal_margin_mb;
    int gap_seal_ms;
    char pull_host[128];
    int pull_port;
    /** 1=ps 2=mp4 3=fmp4 */
    int default_format;

    /* [db] */
    char db_path[ZS_SETTINGS_PATH_MAX];
    int auto_resume;

    /* [hook] 云存储业务回调（由 zstorage 自己投递） */
    int hook_enable;
    int keepalive_interval_sec;
    char media_server_id[64];
    char on_storage_started[ZS_SETTINGS_PATH_MAX];
    char on_storage_keepalive[ZS_SETTINGS_PATH_MAX];
    char on_record_object[ZS_SETTINGS_PATH_MAX];

    /* 节点自注册需要上报的通用信息（从同一份 INI 读取） */
    char extern_ip[64];
    unsigned http_port;
    unsigned rtsp_port;
    char api_secret[128];
} zs_settings;

void zs_settings_default(zs_settings *s);

/** 加载 INI（缺省键保留默认值）；文件打不开返回 -1。 */
int zs_settings_load_ini(zs_settings *s, const char *path);

#ifdef __cplusplus
}
#endif

#endif /* ZCS_CONFIG_ZS_SETTINGS_H */
