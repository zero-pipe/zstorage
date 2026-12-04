/**
 * @file zcs_pool.h
 * @brief 槽位池：按容量与保留天数管理一批预分配槽位文件。
 *
 * 生命周期：FREE（可复用）-> WRITING（某通道正在写）-> SEALED（可回放）
 *           -> 超期或容量不足时 reset 回 FREE，文件不删除、不 unlink。
 *
 * 容量模型：槽位总数 = capacity_bytes / slot_bytes（上限 ZCS_POOL_MAX_SLOTS）。
 * 盘空间是"一次预分配、循环使用"，所以删除旧录像不会释放磁盘，回收只是
 * 把槽位重置回 FREE。保留天数与容量两条约束同时生效，先到者回收。
 *
 * 启动时扫描目录：状态为 WRITING 的槽位说明上次进程是异常退出，先做崩溃
 * 恢复再封口，不再继续追加（避免跨进程时间线错乱）。
 */
#ifndef ZMS_SRC_STORAGE_ZCS_POOL_H
#define ZMS_SRC_STORAGE_ZCS_POOL_H

#include "storage/zcs_slot.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZCS_POOL_MAX_SLOTS (64u * 1024u)
#define ZCS_POOL_PATH_MAX 512u

typedef struct zcs_pool zcs_pool;

typedef struct zcs_pool_opts {
    const char *dir;              /**< 槽位目录（需已存在，不存在会尝试创建） */
    uint64_t capacity_bytes;      /**< 存储池容量，0 取默认 2TB */
    uint32_t retention_days;      /**< 保留天数，0 取默认 7 */
    uint64_t slot_bytes;          /**< 单槽文件大小，0 取默认 256MB */
    uint32_t index_bytes;         /**< 槽位索引区大小，0 取默认 1MB */
    uint32_t free_watermark_pct;  /**< 空闲槽位低于该百分比时提前回收，0 取默认 5% */
} zcs_pool_opts;

/** 默认值：2TB / 7 天 / 256MB 槽位 / 1MB 索引 / 5% 水位。 */
void zcs_pool_opts_default(zcs_pool_opts *opts);

typedef struct zcs_pool_info {
    uint32_t id;         /**< 槽位全局序号（文件名中的序号） */
    uint32_t channel_id; /**< 所属通道；FREE 时为 0 */
    uint32_t state;
    uint32_t ref_count; /**< 回放钉住计数，>0 时不可回收 */
    uint64_t seg_start_ms;
    uint64_t seg_end_ms;
    char stream[ZCS_SLOT_STREAM_MAX];
} zcs_pool_info;

typedef struct zcs_pool_lease {
    uint32_t id;
    zcs_slot *slot;
} zcs_pool_lease;

zcs_pool *zcs_pool_open(const zcs_pool_opts *opts);
void zcs_pool_close(zcs_pool *p);

/**
 * 申请一个可写槽位：优先 FREE，其次新建，最后回收最旧的 SEALED（ref_count==0）。
 * @param channel_id 数字标签（可 0）
 * @param stream     流标识（写入槽位头，回放按它检索）
 * @return 0 成功；-1 无可用槽位/IO 错误
 */
int zcs_pool_acquire(zcs_pool *p, uint32_t channel_id, const char *stream, uint64_t now_ms,
                    zcs_pool_lease *out);

/** 归还槽位：有数据则封口为 SEALED，空槽位直接回 FREE。 */
int zcs_pool_release(zcs_pool *p, zcs_pool_lease *lease);

/** 把正在写的槽位元数据（段起止时间）同步进池，便于回放侧发现。 */
int zcs_pool_sync(zcs_pool *p, zcs_pool_lease *lease);

/** 回放侧钉住/解除钉住，防止被容量回收。 */
int zcs_pool_pin(zcs_pool *p, uint32_t id);
int zcs_pool_unpin(zcs_pool *p, uint32_t id);

/** 回收超过保留期的封口槽位，返回回收数量。 */
uint32_t zcs_pool_expire(zcs_pool *p, uint64_t now_ms);

/**
 * 按 id 删除（回收为 FREE）一个封口槽位；仅当 SEALED 且 ref_count==0 时生效。
 * @return 0 成功；-1 不可删（不存在/非封口/被钉住）
 */
int zcs_pool_delete_by_id(zcs_pool *p, uint32_t id);

/** 取某槽位的绝对文件路径（回放定位用）。@return 0 成功；-1 失败 */
int zcs_pool_slot_path(const zcs_pool *p, uint32_t id, char *out, size_t cap);

uint32_t zcs_pool_count(const zcs_pool *p);
uint32_t zcs_pool_free_count(const zcs_pool *p);
uint32_t zcs_pool_max_slots(const zcs_pool *p);
uint32_t zcs_pool_channel_count(const zcs_pool *p, uint32_t channel_id);
uint64_t zcs_pool_used_bytes(const zcs_pool *p);
uint64_t zcs_pool_capacity_bytes(const zcs_pool *p);

int zcs_pool_get_info(const zcs_pool *p, uint32_t idx, zcs_pool_info *out);
int zcs_pool_get_info_by_id(const zcs_pool *p, uint32_t id, zcs_pool_info *out);

/**
 * 按时间范围查找有重叠的槽位，按 seg_start 升序写入 ids。
 * @return 写入的条数（可能被 max 截断）
 */
uint32_t zcs_pool_find_range(const zcs_pool *p, uint64_t from_ms, uint64_t to_ms, uint32_t *ids,
                            uint32_t max);

/** 同上，但只返回指定流的槽位；stream 为 NULL/空串表示不筛选。 */
uint32_t zcs_pool_find_range_stream(const zcs_pool *p, const char *stream, uint64_t from_ms,
                                   uint64_t to_ms, uint32_t *ids, uint32_t max);

/** 打开槽位用于回放（调用方负责 zcs_slot_close）。 */
zcs_slot *zcs_pool_open_slot(zcs_pool *p, uint32_t id);

#ifdef __cplusplus
}
#endif

#endif /* ZMS_SRC_STORAGE_ZCS_POOL_H */
