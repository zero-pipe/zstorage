/**
 * @file zcs_settings.h
 * @brief zcs_server 业务配置（配置文件与 zmedia-server 分离）。
 *
 * 配置文件边界（2026-12 起）：
 *   - zms 的流媒体/协议/会话配置在独立的 zms_config.ini（由 zmedia-server 解析）；
 *   - zcs_server 只解析自己的 config.ini：`[zms]`（zms 配置定位）、`[storage]`、
 *     `[db]`、`[callback]`（云存储业务回调，旧名 [hook] 兼容）；
 *   - 共享的“服务端事实”（extern_ip / 端口 / WebAPI secret）不在本 INI 配置，
 *     由组合根从 zms 配置取一次，经 zcs_settings_apply_zms() 填入。
 */
#ifndef ZCS_CONFIG_ZCS_SETTINGS_H
#define ZCS_CONFIG_ZCS_SETTINGS_H

#include <stdint.h>

#include "zms/ops/config/config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ZCS_SETTINGS_PATH_MAX 512

typedef struct zcs_settings {
    /* [storage] */
    int enable;
    char dir[ZCS_SETTINGS_PATH_MAX];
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
    /** [storage] server_id：本存储节点唯一标识（与 zms 的 media_server_id 各是各的）。 */
    char storage_server_id[64];

    /* [db] */
    char db_path[ZCS_SETTINGS_PATH_MAX];
    int auto_resume;

    /* [zms] zmedia-server 配置定位：dir 相对进程工作目录，留空则用 config.ini 所在目录；
     * file 可为绝对路径。 */
    char zms_dir[ZCS_SETTINGS_PATH_MAX];
    char zms_file[ZCS_SETTINGS_PATH_MAX];

    /* [callback] 云存储业务回调（由 zcs_server 自己投递；旧名 [hook] 兼容） */
    int hook_enable;
    int keepalive_interval_sec;
    /** 回调基地址 scheme://host[:port][/前缀]；各事件只写相对路径，加载后拼接。改 IP/端口只改这里。 */
    char callback_base[ZCS_SETTINGS_PATH_MAX];
    char on_storage_started[ZCS_SETTINGS_PATH_MAX];
    char on_storage_keepalive[ZCS_SETTINGS_PATH_MAX];
    char on_record_object[ZCS_SETTINGS_PATH_MAX];

    /* 以下由 zms_config 填充（单一来源，不从本 INI 解析）：
     * 节点自注册上报的服务端事实（IP / 端口 / WebAPI secret）。 */
    char extern_ip[64];
    unsigned http_port;
    unsigned rtsp_port;
    char api_secret[128];
} zcs_settings;

void zcs_settings_default(zcs_settings *s);

/** 加载 zcs_server 自身 INI（[zms]/[storage]/[db]/[callback]）；文件打不开返回 -1。 */
int zcs_settings_load_ini(zcs_settings *s, const char *path);

/**
 * 解析 zms 配置文件路径：取 `[zms] dir/file`；dir 缺省时用 config_path 所在目录，
 * file 为绝对路径则直接用。成功返回 0，写入 out。
 */
int zcs_settings_resolve_zms_path(const zcs_settings *s, const char *config_path, char *out,
                                 size_t cap);

/** 用 zms 配置填充共享服务端事实（extern_ip / http+rtsp 端口 / api_secret）。 */
void zcs_settings_apply_zms(zcs_settings *s, const zms_config *zms);

#ifdef __cplusplus
}
#endif

#endif /* ZCS_CONFIG_ZCS_SETTINGS_H */
