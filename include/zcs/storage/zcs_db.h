/**
 * @file zcs_db.h
 * @brief zcs_server 本地持久化（SQLite）：录制任务、录像对象、删除队列。
 *
 * 设计原则：
 *   - PS 槽位盘上是权威数据，DB 只是可重建的索引；
 *   - 任务状态以 DB 为准，进程崩溃重启后按 want=1 自动续录；
 *   - 删除先入队再执行，崩溃后启动时续做，避免"删一半"。
 *
 * 线程模型：全局单连接 + 进程内互斥；事务内部不会与其他线程交错。
 */
#ifndef ZCS_STORAGE_ZCS_DB_H
#define ZCS_STORAGE_ZCS_DB_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZCS_DB_CHANNEL_MAX 128
#define ZCS_DB_URL_MAX 768
#define ZCS_DB_LOCATOR_MAX 1024

/** 录制任务状态 */
enum {
    ZCS_TASK_STOPPED = 0,
    ZCS_TASK_STARTING = 1,
    ZCS_TASK_RECORDING = 2,
    ZCS_TASK_INTERRUPTED = 3
};

/** 录像对象状态 */
enum {
    ZCS_OBJ_SEALING = 0,
    ZCS_OBJ_SEALED = 1,
    ZCS_OBJ_DELETING = 2,
    ZCS_OBJ_DELETED = 3,
    ZCS_OBJ_CORRUPT = 4
};

/** 录像格式 */
enum { ZCS_FMT_PS = 1, ZCS_FMT_MP4 = 2, ZCS_FMT_FMP4 = 3 };

typedef struct zcs_db_task {
    char channel_key[ZCS_DB_CHANNEL_MAX];
    char pull_url[ZCS_DB_URL_MAX];
    int format;
    int want;
    int state;
    uint64_t created_ms;
    uint64_t updated_ms;
    uint64_t last_beat_ms;
} zcs_db_task;

typedef struct zcs_db_object {
    int64_t id;
    char channel_key[ZCS_DB_CHANNEL_MAX];
    int format;
    char locator[ZCS_DB_LOCATOR_MAX];
    int64_t slot_id;
    uint64_t start_ms;
    uint64_t end_ms;
    uint64_t bytes;
    uint64_t keyframes;
    int state;
    uint64_t created_ms;
    uint64_t sealed_ms;
} zcs_db_object;

typedef struct zcs_db_delete {
    int64_t queue_id;
    int64_t object_id;
    char channel_key[ZCS_DB_CHANNEL_MAX];
    int format;
    char locator[ZCS_DB_LOCATOR_MAX];
    int64_t slot_id;
} zcs_db_delete;

/**
 * 打开/创建 DB（path 为空则返回 -1，调用方降级为纯扫盘）。
 * 已打开时重复调用是幂等的。
 * @return 0 成功；-1 失败
 */
int zcs_db_open(const char *path);

/** 关闭（幂等）。 */
void zcs_db_close(void);

/** @return 1=已打开 */
int zcs_db_is_open(void);

/** 当前 schema 版本；未打开返回 0。 */
int zcs_db_schema_version(void);

/** 插入/更新录制任务；created_ms 保持不变。 */
int zcs_db_task_upsert(const char *channel_key, const char *pull_url, int format, int want,
                      int state);

/** 只更新任务状态（不存在则忽略）。 */
int zcs_db_task_set_state(const char *channel_key, int state);

/** 列出 want=1 的任务（按 channel_key 升序）。@return 条数，-1 未打开 */
int zcs_db_task_list_wanted(zcs_db_task *out, int max);

/** 删除任务行（仅测试/清理用；正常停止用 want=0）。 */
int zcs_db_task_remove(const char *channel_key);

/**
 * 插入/更新录像对象（按 locator 唯一）。成功后回填 obj->id。
 * @return 0 成功；-1 失败/未打开
 */
int zcs_db_object_upsert(zcs_db_object *obj);

/** 按通道/时间范围查询已封口对象（按 start_ms 升序）。 */
int zcs_db_object_query(const char *channel_key, uint64_t from_ms, uint64_t to_ms, int format,
                       zcs_db_object *out, int max);

/** 列出指定状态的对象（用于保留期回收后同步）。 */
int zcs_db_object_list_state(int state, zcs_db_object *out, int max);

int zcs_db_object_set_state(const char *locator, int state);

/** 按槽位号找对象（format=PS）。@return 1 找到，0 未找到，-1 错误 */
int zcs_db_object_find_by_slot(int64_t slot_id, zcs_db_object *out);

/** 按对象 id 查找。@return 1 找到，0 未找到，-1 错误 */
int zcs_db_object_find_by_id(int64_t id, zcs_db_object *out);

/** 删除对象入队（已入队则幂等）。@return 0 成功 */
int zcs_db_delete_enqueue(const char *locator);

/** 待执行删除队列。@return 条数，-1 错误 */
int zcs_db_delete_list(zcs_db_delete *out, int max);

/** 标记某条删除队列完成。 */
int zcs_db_delete_done(int64_t queue_id);

/** 按对象 id 标记删除队列完成（即时删除用）。 */
int zcs_db_delete_done_by_object(int64_t object_id);

#ifdef __cplusplus
}
#endif

#endif /* ZCS_STORAGE_ZCS_DB_H */
