/**
 * @file egress_zcs_record_task.c
 * @brief 云存储录制任务：按通道主动拉流 -> 就绪即录 -> 断流封口。
 *
 * 设计要点（与"见流就录"的旁路钩子相反）：
 *   - 平台下发"录某路/某通道"，给 channel_key（+可选 rtsp_url）；
 *   - 每个任务持有一个拉流代理，把该路从 ZCS 拉到本进程的 media_source；
 *   - 代理 on_ready（连上且已 publish）时，attach 云存储录制器到该源；
 *   - 代理 on_error 只做重连，不动录制器：断流由 publish_fini 触发的
 *     zcs_recorder_stop 封口，重连后源复用、录到新槽位；
 *   - 删除任务 proxy_destroy -> publish_fini -> 封口 -> 释放，次序一致。
 *
 * 任务表以 channel_key 为主键，互斥保护；查询/遍历返回副本，不暴露内部指针。
 */
#include "zcs/egress/recorder/zcs_record_task.h"

#include "zcs/egress/recorder/egress_zcs_recorder.h"
#include "zcs/egress/recorder/zcs_sink.h"
#include "zcs/storage/zcs_db.h"
#include "zms/pull/proxy.h"
#include "zms/core/event.h"
#include "zms/core/stream/hub.h"
#include "zms/media/clock.h"
#include "storage/zcs_pool.h"
#include "zb/os/sync.h"
#include "zn/platform.h"
#include "zn/util/log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(_WIN32)
#include <direct.h>
#define ZCS_RMDIR(p) _rmdir(p)
#else
#include <unistd.h>
#define ZCS_RMDIR(p) rmdir(p)
#endif

#define ZCS_TASK_MAX 1024

typedef struct zcs_task {
    char channel_key[ZCS_CHANNEL_KEY_MAX];
    char pull_url[768];
    zms_live_pull_proxy *proxy;
    uint64_t started_utc_ms;
    int online; /* 已 publish（on_ready 置位，stop/destroy 清除） */
    int format; /* 1=ps 2=mp4 3=fmp4（持久化到 record_task） */
    int used;
} zcs_task;

static struct {
    zcs_task tasks[ZCS_TASK_MAX];
    uint32_t count;
    zb_mutex *mu;
} g_t;

static zb_mutex *task_mutex(void)
{
    if (!g_t.mu) {
        g_t.mu = zb_mutex_create(0);
    }
    return g_t.mu;
}

/* ── 代理回调 ───────────────────────────────────────────────────────────── */

/* on_ready：连上并 publish 后，把云存储录制器挂到该源的 GOP 上。 */
static void task_on_ready(void *user)
{
    zcs_task *t = (zcs_task *)user;
    zms_media_source *src;
    zn_err_t rc;

    if (!t || !t->proxy) {
        return;
    }
    src = zms_live_pull_proxy_source(t->proxy);
    if (!src || !src->gop_queue) {
        zn_warn("[zs] task ready 但源未就绪 key=%s", t->channel_key);
        return;
    }
    t->online = 1;
    rc = zcs_recorder_start_ex(src, t->channel_key, t->format);
    if (rc != ZN_OK) {
        zn_warn("[zs] 录制器启动失败 key=%s rc=%d", t->channel_key, (int)rc);
        (void)zcs_db_task_set_state(t->channel_key, ZCS_TASK_INTERRUPTED);
    } else {
        (void)zcs_db_task_set_state(t->channel_key, ZCS_TASK_RECORDING);
        zn_info("[zs] 录制任务已就绪 key=%s", t->channel_key);
    }
}

/* on_error：只记日志。断流封口与重连由代理内部 + publish_fini 处理。 */
static void task_on_error(zn_err_t err, void *user)
{
    zcs_task *t = (zcs_task *)user;

    if (t) {
        zn_warn("[zs] 拉流异常 key=%s err=%d（将由代理自动重连）", t->channel_key, (int)err);
    }
}

/* ── URL 拼装 ───────────────────────────────────────────────────────────── */

static void task_build_default_url(const char *channel_key, char *out, size_t cap)
{
    const zcs_settings *cfg = NULL;
    const char *host = "127.0.0.1";
    int port = 554;

    /* 从录制器拿当前存储配置里的 pull_host/pull_port。配置不可直取时用默认。 */
    cfg = zcs_recorder_config();
    if (cfg) {
        if (cfg->pull_host[0]) {
            host = cfg->pull_host;
        }
        if (cfg->pull_port > 0) {
            port = cfg->pull_port;
        }
    }
    snprintf(out, cap, "rtsp://%s:%d/live/%s", host, port, channel_key);
}

/* ── 任务表查找 ─────────────────────────────────────────────────────────── */

static zcs_task *task_find(const char *channel_key)
{
    uint32_t i;

    if (!channel_key || !channel_key[0]) {
        return NULL;
    }
    for (i = 0; i < g_t.count; ++i) {
        if (g_t.tasks[i].used && strcmp(g_t.tasks[i].channel_key, channel_key) == 0) {
            return &g_t.tasks[i];
        }
    }
    return NULL;
}

static zcs_task *task_alloc(void)
{
    uint32_t i;

    for (i = 0; i < g_t.count; ++i) {
        if (!g_t.tasks[i].used) {
            return &g_t.tasks[i];
        }
    }
    if (g_t.count >= ZCS_TASK_MAX) {
        return NULL;
    }
    return &g_t.tasks[g_t.count++];
}

/* ── 生命周期 ───────────────────────────────────────────────────────────── */

zn_err_t zcs_record_start_ex(const char *channel_key, const char *pull_url, int format)
{
    zb_mutex *mu;
    zcs_task *t;
    char url[768];
    zn_poller *pol;
    zms_live_pull_proxy_opts popts;
    zms_live_pull_proxy *proxy;
    const zcs_settings *cfg = zcs_recorder_config();
    int is_new = 0;

    if (!channel_key || !channel_key[0] || strlen(channel_key) >= ZCS_CHANNEL_KEY_MAX) {
        return ZN_ERR_INVALID;
    }
    if (!zcs_recorder_enabled()) {
        return ZN_ERR_STATE;
    }
    if (format == 0) {
        format = cfg && cfg->default_format ? cfg->default_format : ZCS_FMT_PS;
    }
    if (format != ZCS_FMT_MP4 && format != ZCS_FMT_FMP4) {
        format = ZCS_FMT_PS;
    }

    if (!channel_key || !channel_key[0] || strlen(channel_key) >= ZCS_CHANNEL_KEY_MAX) {
        return ZN_ERR_INVALID;
    }
    if (!zcs_recorder_enabled()) {
        return ZN_ERR_STATE;
    }
    if (pull_url && pull_url[0]) {
        snprintf(url, sizeof(url), "%s", pull_url);
    } else {
        task_build_default_url(channel_key, url, sizeof(url));
    }
    pol = zms_media_events_poller();
    if (!pol) {
        return ZN_ERR_STATE;
    }

    mu = task_mutex();
    if (!mu) {
        return ZN_ERR_NOMEM;
    }
    zb_mutex_lock(mu);

    t = task_find(channel_key);
    if (t) {
        /* 已在运行：URL 未变则幂等返回；URL 变了重建代理（源头换地址）。 */
        if (strcmp(t->pull_url, url) == 0) {
            zb_mutex_unlock(mu);
            return ZN_OK;
        }
        if (t->proxy) {
            zms_live_pull_proxy_destroy(t->proxy); /* 触发封口/释放录制器 */
            t->proxy = NULL;
        }
        t->online = 0;
        snprintf(t->pull_url, sizeof(t->pull_url), "%s", url);
        t->format = format;
        is_new = 0;
    } else {
        t = task_alloc();
        if (!t) {
            zb_mutex_unlock(mu);
            zn_error("[zs] 录制任务已达上限 %d", ZCS_TASK_MAX);
            return ZN_ERR_NOMEM;
        }
        memset(t, 0, sizeof(*t));
        t->used = 1;
        snprintf(t->channel_key, sizeof(t->channel_key), "%s", channel_key);
        snprintf(t->pull_url, sizeof(t->pull_url), "%s", url);
        t->started_utc_ms = zms_wall_ms();
        t->format = format;
        is_new = 1;
    }
    /* 先落库再起代理：即使随后崩溃，重启也能按 want=1 恢复。 */
    (void)zcs_db_task_upsert(channel_key, url, format, 1, ZCS_TASK_STARTING);

    memset(&popts, 0, sizeof(popts));
    popts.poller = pol;
    popts.pull_url = t->pull_url;
    popts.app = "live";
    popts.stream = channel_key;
    popts.rtp_mode = ZMS_RTSP_RTP_TCP; /* 与 ZCS 内网拉流默认一致 */
    popts.retry_count = -1;            /* 无限重连：录制任务存活即一直录 */
    popts.reconnect_delay_ms = 3000;
    popts.on_ready = task_on_ready;
    popts.on_error = task_on_error;
    popts.user = t;

    proxy = zms_live_pull_proxy_create(&popts);
    if (!proxy) {
        zn_error("[zs] pull proxy create failed url=%s", url);
        if (is_new) {
            memset(t, 0, sizeof(*t)); /* 全新任务创建失败则回收槽位 */
            while (g_t.count > 0 && !g_t.tasks[g_t.count - 1].used) {
                g_t.count--;
            }
        }
        (void)zcs_db_task_set_state(channel_key, ZCS_TASK_INTERRUPTED);
        zb_mutex_unlock(mu);
        return ZN_ERR_STATE;
    }
    t->proxy = proxy;
    zb_mutex_unlock(mu);

    /* 在锁外启动拉流：play 过程可能同步回调 on_ready，不能持锁。 */
    if (zms_live_pull_proxy_start(proxy) != ZN_OK) {
        zn_error("[zs] pull proxy start failed url=%s", url);
        return ZN_ERR_STATE; /* 代理会按 retry 自行重连，不算硬失败 */
    }
    zn_info("[zs] 录制任务已创建 key=%s url=%s format=%d", channel_key, url, format);
    return ZN_OK;
}

zn_err_t zcs_record_start(const char *channel_key, const char *pull_url)
{
    return zcs_record_start_ex(channel_key, pull_url, 0);
}

static void record_stop_impl(const char *channel_key, int keep_want)
{
    zb_mutex *mu;
    zcs_task *t;
    zms_live_pull_proxy *proxy;

    if (!channel_key || !channel_key[0]) {
        return;
    }
    mu = task_mutex();
    if (!mu) {
        return;
    }
    zb_mutex_lock(mu);
    t = task_find(channel_key);
    if (!t) {
        zb_mutex_unlock(mu);
        return;
    }
    proxy = t->proxy;
    t->proxy = NULL;
    t->online = 0;
    if (keep_want) {
        /* 进程收尾：停止本次录制但保留 want=1，重启后自动续录。 */
        (void)zcs_db_task_set_state(t->channel_key, ZCS_TASK_STOPPED);
    } else {
        /* 显式 stop 表示业务不再需要录制：want=0，重启不自动恢复。 */
        (void)zcs_db_task_upsert(t->channel_key, t->pull_url, t->format, 0, ZCS_TASK_STOPPED);
    }
    memset(t, 0, sizeof(*t));
    /* 收缩尾部空洞 */
    while (g_t.count > 0 && !g_t.tasks[g_t.count - 1].used) {
        g_t.count--;
    }
    zb_mutex_unlock(mu);

    /* 锁外销毁：proxy_destroy -> publish_fini -> 录制器封口 -> 释放。 */
    if (proxy) {
        zms_live_pull_proxy_destroy(proxy);
    }
    zn_info("[zs] 录制任务已停止 key=%s", channel_key);
}

void zcs_record_stop(const char *channel_key)
{
    record_stop_impl(channel_key, 0);
}

void zcs_record_stop_all(void)
{
    zb_mutex *mu = task_mutex();
    char *keys;
    uint32_t n = 0;
    uint32_t i;

    if (!mu) {
        return;
    }
    keys = (char *)calloc(ZCS_TASK_MAX, ZCS_CHANNEL_KEY_MAX);
    if (!keys) {
        return;
    }
    zb_mutex_lock(mu);
    for (i = 0; i < g_t.count; ++i) {
        if (g_t.tasks[i].used) {
            snprintf(keys + (size_t)n * ZCS_CHANNEL_KEY_MAX, ZCS_CHANNEL_KEY_MAX, "%s",
                     g_t.tasks[i].channel_key);
            n++;
        }
    }
    zb_mutex_unlock(mu);
    for (i = 0; i < n; ++i) {
        record_stop_impl(keys + (size_t)i * ZCS_CHANNEL_KEY_MAX, 1);
    }
    free(keys);
}

/* ── 查询 ───────────────────────────────────────────────────────────────── */

static void task_fill_info(const zcs_task *t, zcs_record_task_info *out)
{
    snprintf(out->channel_key, sizeof(out->channel_key), "%s", t->channel_key);
    snprintf(out->pull_url, sizeof(out->pull_url), "%s", t->pull_url);
    out->format = t->format;
    out->recording = t->proxy && t->online ? 1 : 0;
    out->online = t->online;
    out->started_utc_ms = t->started_utc_ms;
}

int zcs_record_get(const char *channel_key, zcs_record_task_info *out)
{
    zb_mutex *mu = task_mutex();
    zcs_task *t;

    if (!mu || !out) {
        return 0;
    }
    zb_mutex_lock(mu);
    t = task_find(channel_key);
    if (!t) {
        zb_mutex_unlock(mu);
        return 0;
    }
    task_fill_info(t, out);
    zb_mutex_unlock(mu);
    return 1;
}

uint32_t zcs_record_task_count(void)
{
    zb_mutex *mu = task_mutex();
    uint32_t i;
    uint32_t n = 0;

    if (!mu) {
        return 0;
    }
    zb_mutex_lock(mu);
    for (i = 0; i < g_t.count; ++i) {
        if (g_t.tasks[i].used) {
            n++;
        }
    }
    zb_mutex_unlock(mu);
    return n;
}

int zcs_record_task_at(uint32_t idx, zcs_record_task_info *out)
{
    zb_mutex *mu = task_mutex();
    uint32_t i;
    uint32_t seen = 0;
    int found = 0;

    if (!mu || !out) {
        return 0;
    }
    zb_mutex_lock(mu);
    for (i = 0; i < g_t.count; ++i) {
        if (!g_t.tasks[i].used) {
            continue;
        }
        if (seen == idx) {
            task_fill_info(&g_t.tasks[i], out);
            found = 1;
            break;
        }
        seen++;
    }
    zb_mutex_unlock(mu);
    return found;
}

uint32_t zcs_record_query(const char *channel_key, uint64_t from_ms, uint64_t to_ms,
                             zcs_record_segment *out, uint32_t max)
{
    zcs_pool *pool = zcs_recorder_pool();
    uint32_t ids[512];
    uint32_t n;
    uint32_t i;
    uint32_t written = 0;
    const char *stream = (channel_key && channel_key[0]) ? channel_key : NULL;

    if (!pool || !out || max == 0) {
        return 0;
    }
    if (zcs_db_is_open()) {
        zcs_db_object *rows = (zcs_db_object *)calloc(max, sizeof(*rows));

        if (rows) {
            int got = zcs_db_object_query(stream, from_ms, to_ms, 0, rows, (int)max);

            for (i = 0; got > 0 && i < (uint32_t)got && written < max; ++i) {
                out[written].slot_id = rows[i].slot_id > 0 ? (uint32_t)rows[i].slot_id : 0;
                out[written].object_id = rows[i].id;
                out[written].format = rows[i].format;
                snprintf(out[written].locator, sizeof(out[written].locator), "%s",
                         rows[i].locator);
                snprintf(out[written].channel_key, sizeof(out[written].channel_key), "%s",
                         rows[i].channel_key);
                out[written].start_ms = rows[i].start_ms;
                out[written].end_ms = rows[i].end_ms;
                out[written].bytes = rows[i].bytes;
                written++;
            }
            free(rows);
            return written;
        }
    }
    /* DB 未启用时降级为扫槽位池（旧部署/灰度）。 */
    n = zcs_pool_find_range_stream(pool, stream, from_ms, to_ms, ids,
                                  (uint32_t)(sizeof(ids) / sizeof(ids[0])));
    for (i = 0; i < n && written < max; ++i) {
        zcs_pool_info info;

        if (zcs_pool_get_info_by_id(pool, ids[i], &info) != 0) {
            continue;
        }
        out[written].slot_id = info.id;
        snprintf(out[written].channel_key, sizeof(out[written].channel_key), "%s", info.stream);
        out[written].start_ms = info.seg_start_ms;
        out[written].end_ms = info.seg_end_ms;
        out[written].bytes = 0;
        {
            zcs_slot *s = zcs_pool_open_slot(pool, info.id);
            if (s) {
                uint64_t off = zcs_slot_write_offset(s);
                uint64_t ds = zcs_slot_data_start(s);
                out[written].bytes = off > ds ? off - ds : 0;
                zcs_slot_close(s);
            }
        }
        written++;
    }
    return written;
}

uint32_t zcs_record_delete(const uint32_t *slots, uint32_t n_slots)
{
    zcs_pool *pool = zcs_recorder_pool();
    uint32_t i;
    uint32_t n = 0;

    if (!pool || !slots) {
        return 0;
    }
    for (i = 0; i < n_slots; ++i) {
        zcs_db_object obj;
        int found = 0;
        char locator[32] = "";

        if (zcs_db_is_open()) {
            found = zcs_db_object_find_by_slot((int64_t)slots[i], &obj);
            if (found == 1) {
                snprintf(locator, sizeof(locator), "%s", obj.locator);
                (void)zcs_db_delete_enqueue(locator);
            }
        }
        if (zcs_pool_delete_by_id(pool, slots[i]) == 0) {
            n++;
            if (found == 1) {
                (void)zcs_db_object_set_state(locator, ZCS_OBJ_DELETED);
                (void)zcs_db_delete_done_by_object(obj.id);
            }
        } else if (found == 1) {
            /* 槽位已 FREE/不存在：删除已实际完成，清掉队列项。 */
            zcs_pool_info info;

            if (zcs_pool_get_info_by_id(pool, slots[i], &info) != 0 ||
                info.state != ZCS_SLOT_SEALED) {
                (void)zcs_db_object_set_state(locator, ZCS_OBJ_DELETED);
                (void)zcs_db_delete_done_by_object(obj.id);
            }
        }
    }
    return n;
}

static int file_missing(const char *path)
{
    struct stat st;

    return !path || stat(path, &st) != 0;
}

static int remove_fmp4_dir(const char *dir)
{
    char f[1024];
    int i;

    for (i = 0; i < 8192; ++i) {
        snprintf(f, sizeof(f), "%s/%05d.m4s", dir, i);
        if (remove(f) != 0) {
            break;
        }
    }
    snprintf(f, sizeof(f), "%s/init.mp4", dir);
    remove(f);
    snprintf(f, sizeof(f), "%s/index.m3u8", dir);
    remove(f);
    (void)ZCS_RMDIR(dir);
    {
        struct stat st;

        return stat(dir, &st) != 0 ? 0 : -1;
    }
}

uint32_t zcs_record_delete_objects(const int64_t *object_ids, uint32_t n_objects)
{
    uint32_t i;
    uint32_t n = 0;

    if (!object_ids || !zcs_db_is_open()) {
        return 0;
    }
    for (i = 0; i < n_objects; ++i) {
        zcs_db_object obj;
        int done = 0;

        if (zcs_db_object_find_by_id(object_ids[i], &obj) != 1) {
            continue;
        }
        (void)zcs_db_delete_enqueue(obj.locator);
        if (obj.format == ZCS_FMT_PS && obj.slot_id > 0) {
            zcs_pool *pool = zcs_recorder_pool();

            if (pool && zcs_pool_delete_by_id(pool, (uint32_t)obj.slot_id) == 0) {
                done = 1;
            }
        } else if (obj.format == ZCS_FMT_MP4) {
            if (remove(obj.locator) == 0 || file_missing(obj.locator)) {
                done = 1;
            }
        } else if (obj.format == ZCS_FMT_FMP4) {
            if (remove_fmp4_dir(obj.locator) == 0) {
                done = 1;
            }
        }
        if (done) {
            (void)zcs_db_object_set_state(obj.locator, ZCS_OBJ_DELETED);
            (void)zcs_db_delete_done_by_object(obj.id);
            n++;
        }
    }
    return n;
}

void zcs_record_node_status(uint32_t *slots, uint32_t *free_slots, uint64_t *used_bytes,
                               uint64_t *cap_bytes)
{
    zcs_pool *pool = zcs_recorder_pool();

    if (slots) {
        *slots = 0;
    }
    if (free_slots) {
        *free_slots = 0;
    }
    if (used_bytes) {
        *used_bytes = 0;
    }
    if (cap_bytes) {
        *cap_bytes = 0;
    }
    if (!pool) {
        return;
    }
    if (slots) {
        *slots = zcs_pool_count(pool);
    }
    if (free_slots) {
        *free_slots = zcs_pool_free_count(pool);
    }
    if (used_bytes) {
        *used_bytes = zcs_pool_used_bytes(pool);
    }
    if (cap_bytes) {
        *cap_bytes = zcs_pool_capacity_bytes(pool);
    }
}

int zcs_record_slot_path(uint32_t slot, char *out, size_t cap)
{
    zcs_pool *pool = zcs_recorder_pool();

    if (!pool) {
        return -1;
    }
    return zcs_pool_slot_path(pool, slot, out, cap);
}

int zcs_record_object_locate(int64_t object_id, int *format, char *out, size_t cap)
{
    zcs_db_object obj;
    int found;

    if (!out || cap == 0) {
        return -1;
    }
    out[0] = '\0';
    if (object_id > 0 && zcs_db_is_open()) {
        found = zcs_db_object_find_by_id(object_id, &obj);
        if (found == 1) {
            if (format) {
                *format = obj.format;
            }
            if (obj.format == ZCS_FMT_PS && obj.slot_id > 0) {
                return zcs_record_slot_path((uint32_t)obj.slot_id, out, cap);
            }
            snprintf(out, cap, "%s", obj.locator);
            return 0;
        }
    }
    return -1;
}

/* ── SQLite 对账 / 恢复 ─────────────────────────────────────────────────── */

/* 把盘上已封口槽位写进 DB（幂等）。 */
static void db_reconcile_slots(void)
{
    zcs_pool *pool = zcs_recorder_pool();
    uint32_t total;
    uint32_t i;

    if (!pool || !zcs_db_is_open()) {
        return;
    }
    total = zcs_pool_count(pool);
    for (i = 0; i < total; ++i) {
        zcs_pool_info info;
        zcs_db_object obj;

        if (zcs_pool_get_info(pool, i, &info) != 0 || info.state != ZCS_SLOT_SEALED ||
            info.seg_end_ms == 0 || !info.stream[0]) {
            continue;
        }
        memset(&obj, 0, sizeof(obj));
        snprintf(obj.channel_key, sizeof(obj.channel_key), "%s", info.stream);
        obj.format = ZCS_FMT_PS;
        snprintf(obj.locator, sizeof(obj.locator), "slot:%u", info.id);
        obj.slot_id = (int64_t)info.id;
        obj.start_ms = info.seg_start_ms;
        obj.end_ms = info.seg_end_ms;
        obj.state = ZCS_OBJ_SEALED;
        {
            zcs_slot *s = zcs_pool_open_slot(pool, info.id);

            if (s) {
                uint64_t off = zcs_slot_write_offset(s);
                uint64_t ds = zcs_slot_data_start(s);

                obj.bytes = off > ds ? off - ds : 0;
                zcs_slot_close(s);
            }
        }
        (void)zcs_db_object_upsert(&obj);
    }
}

/* 槽位已被回收/不再封口时，把 DB 里的对象标为 deleted。 */
static void db_prune_missing_slots(void)
{
    zcs_pool *pool = zcs_recorder_pool();
    zcs_db_object *rows;
    int cap = 256;

    if (!pool || !zcs_db_is_open()) {
        return;
    }
    rows = (zcs_db_object *)calloc((size_t)cap, sizeof(*rows));
    if (!rows) {
        return;
    }
    for (;;) {
        int n = zcs_db_object_list_state(ZCS_OBJ_SEALED, rows, cap);
        int changed = 0;
        int i;

        for (i = 0; i < n; ++i) {
            zcs_pool_info info;

            if (rows[i].format == ZCS_FMT_PS && rows[i].slot_id > 0) {
                if (zcs_pool_get_info_by_id(pool, (uint32_t)rows[i].slot_id, &info) != 0 ||
                    info.state != ZCS_SLOT_SEALED) {
                    (void)zcs_db_object_set_state(rows[i].locator, ZCS_OBJ_DELETED);
                    changed = 1;
                }
            } else if (rows[i].format == ZCS_FMT_MP4 || rows[i].format == ZCS_FMT_FMP4) {
                if (file_missing(rows[i].locator)) {
                    (void)zcs_db_object_set_state(rows[i].locator, ZCS_OBJ_DELETED);
                    changed = 1;
                }
            }
        }
        if (n <= 0 || !changed) {
            break;
        }
    }
    free(rows);
}

/* 续做崩溃/上次未完成的删除队列。 */
static void db_replay_deletes(void)
{
    zcs_pool *pool = zcs_recorder_pool();
    zcs_db_delete *rows;
    int cap = 256;

    if (!pool || !zcs_db_is_open()) {
        return;
    }
    rows = (zcs_db_delete *)calloc((size_t)cap, sizeof(*rows));
    if (!rows) {
        return;
    }
    for (;;) {
        int n = zcs_db_delete_list(rows, cap);
        int progressed = 0;
        int i;

        for (i = 0; i < n; ++i) {
            int done = 0;

            if (rows[i].format == ZCS_FMT_PS && rows[i].slot_id > 0) {
                zcs_pool_info info;

                if (zcs_pool_get_info_by_id(pool, (uint32_t)rows[i].slot_id, &info) != 0 ||
                    info.state != ZCS_SLOT_SEALED) {
                    done = 1; /* 已回收/不存在，删除视为完成 */
                } else if (info.ref_count == 0 &&
                           zcs_pool_delete_by_id(pool, (uint32_t)rows[i].slot_id) == 0) {
                    done = 1;
                }
            } else if (rows[i].format == ZCS_FMT_MP4) {
                if (file_missing(rows[i].locator) || remove(rows[i].locator) == 0) {
                    done = 1;
                }
            } else if (rows[i].format == ZCS_FMT_FMP4) {
                if (file_missing(rows[i].locator) || remove_fmp4_dir(rows[i].locator) == 0) {
                    done = 1;
                }
            }
            if (done) {
                (void)zcs_db_object_set_state(rows[i].locator, ZCS_OBJ_DELETED);
                (void)zcs_db_delete_done(rows[i].queue_id);
                progressed = 1;
                zn_info("[zs] 删除队列完成 locator=%s", rows[i].locator);
            }
        }
        if (n <= 0 || !progressed) {
            break;
        }
    }
    free(rows);
}

void zcs_record_task_db_recover(void)
{
    if (!zcs_db_is_open()) {
        return;
    }
    db_reconcile_slots();
    zcs_sink_reconcile(zcs_recorder_config());
    db_prune_missing_slots();
    db_replay_deletes();
}

void zcs_record_task_db_sync(void)
{
    if (zcs_db_is_open()) {
        db_prune_missing_slots();
    }
}

int zcs_record_task_db_resume(void)
{
    const zcs_settings *cfg = zcs_recorder_config();
    zcs_db_task *rows;
    int cap = 1024;
    int n;
    int i;
    int resumed = 0;

    if (!zcs_db_is_open()) {
        return 0;
    }
    rows = (zcs_db_task *)calloc((size_t)cap, sizeof(*rows));
    if (!rows) {
        return 0;
    }
    n = zcs_db_task_list_wanted(rows, cap);
    for (i = 0; i < n; ++i) {
        if (!cfg || !cfg->auto_resume) {
            (void)zcs_db_task_set_state(rows[i].channel_key, ZCS_TASK_INTERRUPTED);
            continue;
        }
        if (zcs_record_start_ex(rows[i].channel_key,
                                   rows[i].pull_url[0] ? rows[i].pull_url : NULL,
                                   rows[i].format) == ZN_OK) {
            resumed++;
            zn_info("[zs] 自动续录 key=%s", rows[i].channel_key);
        } else {
            (void)zcs_db_task_set_state(rows[i].channel_key, ZCS_TASK_INTERRUPTED);
            zn_warn("[zs] 自动续录失败 key=%s", rows[i].channel_key);
        }
    }
    free(rows);
    return resumed;
}
