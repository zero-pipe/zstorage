/**
 * @file zcs_db.c
 * @brief SQLite 持久化实现：任务 / 录像对象 / 删除队列。
 */
#include "zcs/storage/zcs_db.h"

#include "zb/os/sync.h"
#include "zn/util/log.h"
#include "zms/media/clock.h"
#include "sqlite3.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ZCS_DB_SCHEMA_VERSION 1

static struct {
    sqlite3 *db;
    zb_mutex *mu;
    char path[512];
} g_db;

static zb_mutex *db_mutex(void)
{
    if (!g_db.mu) {
        g_db.mu = zb_mutex_create(0);
    }
    return g_db.mu;
}

static void copy_text(char *dst, size_t cap, const unsigned char *src)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, cap, "%s", (const char *)src);
}

static int exec_sql(sqlite3 *db, const char *sql)
{
    char *err = NULL;

    if (sqlite3_exec(db, sql, NULL, NULL, &err) != SQLITE_OK) {
        zn_error("[db] sql failed: %s (%s)", err ? err : "unknown", sql);
        sqlite3_free(err);
        return -1;
    }
    return 0;
}

static int ensure_schema(sqlite3 *db)
{
    int ver = 0;
    sqlite3_stmt *st = NULL;
    static const char *k_schema =
        "CREATE TABLE IF NOT EXISTS schema_meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);"
        "CREATE TABLE IF NOT EXISTS record_task("
        " channel_key TEXT PRIMARY KEY,"
        " pull_url TEXT NOT NULL,"
        " format INTEGER NOT NULL DEFAULT 1,"
        " want INTEGER NOT NULL DEFAULT 1,"
        " state INTEGER NOT NULL DEFAULT 0,"
        " created_ms INTEGER NOT NULL,"
        " updated_ms INTEGER NOT NULL,"
        " last_beat_ms INTEGER NOT NULL DEFAULT 0);"
        "CREATE TABLE IF NOT EXISTS record_object("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " channel_key TEXT NOT NULL,"
        " format INTEGER NOT NULL,"
        " locator TEXT NOT NULL,"
        " slot_id INTEGER,"
        " start_ms INTEGER NOT NULL,"
        " end_ms INTEGER NOT NULL,"
        " bytes INTEGER NOT NULL DEFAULT 0,"
        " keyframes INTEGER NOT NULL DEFAULT 0,"
        " state INTEGER NOT NULL DEFAULT 0,"
        " created_ms INTEGER NOT NULL,"
        " sealed_ms INTEGER);"
        "CREATE INDEX IF NOT EXISTS idx_obj_range ON record_object(channel_key, start_ms, end_ms);"
        "CREATE UNIQUE INDEX IF NOT EXISTS ux_obj_locator ON record_object(locator);"
        "CREATE TABLE IF NOT EXISTS delete_queue("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " object_id INTEGER NOT NULL UNIQUE,"
        " requested_ms INTEGER NOT NULL,"
        " FOREIGN KEY(object_id) REFERENCES record_object(id) ON DELETE CASCADE);";

    if (sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) {
        ver = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    if (ver > ZCS_DB_SCHEMA_VERSION) {
        zn_error("[db] schema version %d newer than supported %d", ver, ZCS_DB_SCHEMA_VERSION);
        return -1;
    }
    if (exec_sql(db, "BEGIN IMMEDIATE;") != 0) {
        return -1;
    }
    if (exec_sql(db, k_schema) != 0) {
        (void)exec_sql(db, "ROLLBACK;");
        return -1;
    }
    if (ver < ZCS_DB_SCHEMA_VERSION) {
        char sql[64];

        snprintf(sql, sizeof(sql), "PRAGMA user_version=%d;", ZCS_DB_SCHEMA_VERSION);
        if (exec_sql(db, sql) != 0) {
            (void)exec_sql(db, "ROLLBACK;");
            return -1;
        }
    }
    if (exec_sql(db, "COMMIT;") != 0) {
        (void)exec_sql(db, "ROLLBACK;");
        return -1;
    }
    return 0;
}

int zcs_db_open(const char *path)
{
    zb_mutex *mu;
    sqlite3 *db = NULL;
    int rc;

    if (!path || !path[0]) {
        return -1;
    }
    mu = db_mutex();
    if (!mu) {
        return -1;
    }
    zb_mutex_lock(mu);
    if (g_db.db) {
        zb_mutex_unlock(mu);
        return 0;
    }
    rc = sqlite3_open_v2(path, &db,
                         SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, NULL);
    if (rc != SQLITE_OK) {
        zn_error("[db] open failed path=%s rc=%d", path, rc);
        if (db) {
            sqlite3_close(db);
        }
        zb_mutex_unlock(mu);
        return -1;
    }
    sqlite3_busy_timeout(db, 5000);
    if (exec_sql(db, "PRAGMA journal_mode=WAL;") != 0 ||
        exec_sql(db, "PRAGMA synchronous=NORMAL;") != 0 ||
        exec_sql(db, "PRAGMA foreign_keys=ON;") != 0 || ensure_schema(db) != 0) {
        sqlite3_close(db);
        zb_mutex_unlock(mu);
        return -1;
    }
    g_db.db = db;
    snprintf(g_db.path, sizeof(g_db.path), "%s", path);
    zb_mutex_unlock(mu);
    zn_info("[db] opened %s (schema v%d)", path, ZCS_DB_SCHEMA_VERSION);
    return 0;
}

void zcs_db_close(void)
{
    zb_mutex *mu = db_mutex();

    if (!mu) {
        return;
    }
    zb_mutex_lock(mu);
    if (g_db.db) {
        sqlite3_close(g_db.db);
        g_db.db = NULL;
        g_db.path[0] = '\0';
    }
    zb_mutex_unlock(mu);
}

int zcs_db_is_open(void)
{
    return g_db.db != NULL;
}

int zcs_db_schema_version(void)
{
    sqlite3_stmt *st = NULL;
    int ver = 0;

    if (!g_db.db) {
        return 0;
    }
    if (sqlite3_prepare_v2(g_db.db, "PRAGMA user_version;", -1, &st, NULL) == SQLITE_OK &&
        sqlite3_step(st) == SQLITE_ROW) {
        ver = sqlite3_column_int(st, 0);
    }
    sqlite3_finalize(st);
    return ver;
}

int zcs_db_task_upsert(const char *channel_key, const char *pull_url, int format, int want,
                      int state)
{
    static const char *k_sql =
        "INSERT INTO record_task(channel_key,pull_url,format,want,state,created_ms,updated_ms,"
        "last_beat_ms) VALUES(?1,?2,?3,?4,?5,?6,?6,0)"
        " ON CONFLICT(channel_key) DO UPDATE SET pull_url=excluded.pull_url,"
        " format=excluded.format, want=excluded.want, state=excluded.state,"
        " updated_ms=excluded.updated_ms, last_beat_ms=excluded.updated_ms;";
    sqlite3_stmt *st = NULL;
    int rc = -1;

    if (!g_db.db || !channel_key || !channel_key[0]) {
        return -1;
    }
    if (sqlite3_prepare_v2(g_db.db, k_sql, -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, channel_key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(st, 2, pull_url ? pull_url : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 3, format);
    sqlite3_bind_int(st, 4, want);
    sqlite3_bind_int(st, 5, state);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)zms_wall_ms());
    if (sqlite3_step(st) == SQLITE_DONE) {
        rc = 0;
    }
    sqlite3_finalize(st);
    return rc;
}

int zcs_db_task_set_state(const char *channel_key, int state)
{
    static const char *k_sql =
        "UPDATE record_task SET state=?2, updated_ms=?3, last_beat_ms=?3 WHERE channel_key=?1;";
    sqlite3_stmt *st = NULL;
    int rc = -1;

    if (!g_db.db || !channel_key || !channel_key[0]) {
        return -1;
    }
    if (sqlite3_prepare_v2(g_db.db, k_sql, -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, channel_key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, state);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)zms_wall_ms());
    if (sqlite3_step(st) == SQLITE_DONE) {
        rc = 0;
    }
    sqlite3_finalize(st);
    return rc;
}

int zcs_db_task_list_wanted(zcs_db_task *out, int max)
{
    static const char *k_sql =
        "SELECT channel_key,pull_url,format,want,state,created_ms,updated_ms,last_beat_ms"
        " FROM record_task WHERE want=1 ORDER BY channel_key LIMIT ?1;";
    sqlite3_stmt *st = NULL;
    int n = 0;

    if (!g_db.db || !out || max <= 0) {
        return -1;
    }
    if (sqlite3_prepare_v2(g_db.db, k_sql, -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int(st, 1, max);
    while (sqlite3_step(st) == SQLITE_ROW && n < max) {
        zcs_db_task *t = &out[n];

        memset(t, 0, sizeof(*t));
        copy_text(t->channel_key, sizeof(t->channel_key), sqlite3_column_text(st, 0));
        copy_text(t->pull_url, sizeof(t->pull_url), sqlite3_column_text(st, 1));
        t->format = sqlite3_column_int(st, 2);
        t->want = sqlite3_column_int(st, 3);
        t->state = sqlite3_column_int(st, 4);
        t->created_ms = (uint64_t)sqlite3_column_int64(st, 5);
        t->updated_ms = (uint64_t)sqlite3_column_int64(st, 6);
        t->last_beat_ms = (uint64_t)sqlite3_column_int64(st, 7);
        n++;
    }
    sqlite3_finalize(st);
    return n;
}

int zcs_db_task_remove(const char *channel_key)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;

    if (!g_db.db || !channel_key) {
        return -1;
    }
    if (sqlite3_prepare_v2(g_db.db, "DELETE FROM record_task WHERE channel_key=?1;", -1, &st,
                           NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, channel_key, -1, SQLITE_TRANSIENT);
    if (sqlite3_step(st) == SQLITE_DONE) {
        rc = 0;
    }
    sqlite3_finalize(st);
    return rc;
}

int zcs_db_object_upsert(zcs_db_object *obj)
{
    static const char *k_sql =
        "INSERT INTO record_object(channel_key,format,locator,slot_id,start_ms,end_ms,bytes,"
        "keyframes,state,created_ms,sealed_ms) VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11)"
        " ON CONFLICT(locator) DO UPDATE SET channel_key=excluded.channel_key,"
        " format=excluded.format, slot_id=excluded.slot_id, start_ms=excluded.start_ms,"
        " end_ms=excluded.end_ms, bytes=excluded.bytes, keyframes=excluded.keyframes,"
        " state=excluded.state, sealed_ms=excluded.sealed_ms;";
    sqlite3_stmt *st = NULL;
    int rc = -1;

    if (!g_db.db || !obj || !obj->locator[0]) {
        return -1;
    }
    if (obj->created_ms == 0) {
        obj->created_ms = zms_wall_ms();
    }
    if (obj->sealed_ms == 0) {
        obj->sealed_ms = zms_wall_ms();
    }
    if (sqlite3_prepare_v2(g_db.db, k_sql, -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, obj->channel_key, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, obj->format);
    sqlite3_bind_text(st, 3, obj->locator, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 4, (sqlite3_int64)obj->slot_id);
    sqlite3_bind_int64(st, 5, (sqlite3_int64)obj->start_ms);
    sqlite3_bind_int64(st, 6, (sqlite3_int64)obj->end_ms);
    sqlite3_bind_int64(st, 7, (sqlite3_int64)obj->bytes);
    sqlite3_bind_int64(st, 8, (sqlite3_int64)obj->keyframes);
    sqlite3_bind_int(st, 9, obj->state);
    sqlite3_bind_int64(st, 10, (sqlite3_int64)obj->created_ms);
    sqlite3_bind_int64(st, 11, (sqlite3_int64)obj->sealed_ms);
    if (sqlite3_step(st) == SQLITE_DONE) {
        rc = 0;
    }
    sqlite3_finalize(st);
    if (rc == 0) {
        sqlite3_stmt *f = NULL;

        if (sqlite3_prepare_v2(g_db.db, "SELECT id FROM record_object WHERE locator=?1;", -1, &f,
                               NULL) == SQLITE_OK) {
            sqlite3_bind_text(f, 1, obj->locator, -1, SQLITE_TRANSIENT);
            if (sqlite3_step(f) == SQLITE_ROW) {
                obj->id = sqlite3_column_int64(f, 0);
            }
            sqlite3_finalize(f);
        }
    }
    return rc;
}

static void row_to_object(sqlite3_stmt *st, zcs_db_object *o)
{
    memset(o, 0, sizeof(*o));
    o->id = sqlite3_column_int64(st, 0);
    copy_text(o->channel_key, sizeof(o->channel_key), sqlite3_column_text(st, 1));
    o->format = sqlite3_column_int(st, 2);
    copy_text(o->locator, sizeof(o->locator), sqlite3_column_text(st, 3));
    o->slot_id = sqlite3_column_int64(st, 4);
    o->start_ms = (uint64_t)sqlite3_column_int64(st, 5);
    o->end_ms = (uint64_t)sqlite3_column_int64(st, 6);
    o->bytes = (uint64_t)sqlite3_column_int64(st, 7);
    o->keyframes = (uint64_t)sqlite3_column_int64(st, 8);
    o->state = sqlite3_column_int(st, 9);
    o->created_ms = (uint64_t)sqlite3_column_int64(st, 10);
    o->sealed_ms = (uint64_t)sqlite3_column_int64(st, 11);
}

static const char *k_obj_cols =
    "id,channel_key,format,locator,slot_id,start_ms,end_ms,bytes,keyframes,state,created_ms,"
    "sealed_ms";

int zcs_db_object_query(const char *channel_key, uint64_t from_ms, uint64_t to_ms, int format,
                       zcs_db_object *out, int max)
{
    char sql[256];
    sqlite3_stmt *st = NULL;
    int n = 0;

    if (!g_db.db || !out || max <= 0) {
        return -1;
    }
    snprintf(sql, sizeof(sql),
             "SELECT %s FROM record_object WHERE state=%d AND (?1='' OR channel_key=?1)"
             " AND end_ms>=?2 AND start_ms<=?3 AND (?4=0 OR format=?4)"
             " ORDER BY start_ms LIMIT ?5;",
             k_obj_cols, ZCS_OBJ_SEALED);
    if (sqlite3_prepare_v2(g_db.db, sql, -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, channel_key ? channel_key : "", -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(st, 2, (sqlite3_int64)from_ms);
    sqlite3_bind_int64(st, 3, (sqlite3_int64)to_ms);
    sqlite3_bind_int(st, 4, format);
    sqlite3_bind_int(st, 5, max);
    while (sqlite3_step(st) == SQLITE_ROW && n < max) {
        row_to_object(st, &out[n++]);
    }
    sqlite3_finalize(st);
    return n;
}

int zcs_db_object_list_state(int state, zcs_db_object *out, int max)
{
    char sql[256];
    sqlite3_stmt *st = NULL;
    int n = 0;

    if (!g_db.db || !out || max <= 0) {
        return -1;
    }
    snprintf(sql, sizeof(sql), "SELECT %s FROM record_object WHERE state=?1 ORDER BY id LIMIT ?2;",
             k_obj_cols);
    if (sqlite3_prepare_v2(g_db.db, sql, -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int(st, 1, state);
    sqlite3_bind_int(st, 2, max);
    while (sqlite3_step(st) == SQLITE_ROW && n < max) {
        row_to_object(st, &out[n++]);
    }
    sqlite3_finalize(st);
    return n;
}

int zcs_db_object_set_state(const char *locator, int state)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;

    if (!g_db.db || !locator) {
        return -1;
    }
    if (sqlite3_prepare_v2(g_db.db, "UPDATE record_object SET state=?2 WHERE locator=?1;", -1, &st,
                           NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_text(st, 1, locator, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(st, 2, state);
    if (sqlite3_step(st) == SQLITE_DONE) {
        rc = 0;
    }
    sqlite3_finalize(st);
    return rc;
}

int zcs_db_object_find_by_slot(int64_t slot_id, zcs_db_object *out)
{
    char sql[256];
    sqlite3_stmt *st = NULL;
    int found = 0;

    if (!g_db.db || !out) {
        return -1;
    }
    snprintf(sql, sizeof(sql), "SELECT %s FROM record_object WHERE slot_id=?1 AND format=%d LIMIT 1;",
             k_obj_cols, ZCS_FMT_PS);
    if (sqlite3_prepare_v2(g_db.db, sql, -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)slot_id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        row_to_object(st, out);
        found = 1;
    }
    sqlite3_finalize(st);
    return found;
}

int zcs_db_object_find_by_id(int64_t id, zcs_db_object *out)
{
    char sql[256];
    sqlite3_stmt *st = NULL;
    int found = 0;

    if (!g_db.db || !out) {
        return -1;
    }
    snprintf(sql, sizeof(sql), "SELECT %s FROM record_object WHERE id=?1 LIMIT 1;", k_obj_cols);
    if (sqlite3_prepare_v2(g_db.db, sql, -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)id);
    if (sqlite3_step(st) == SQLITE_ROW) {
        row_to_object(st, out);
        found = 1;
    }
    sqlite3_finalize(st);
    return found;
}

int zcs_db_delete_enqueue(const char *locator)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;

    if (!g_db.db || !locator || !locator[0]) {
        return -1;
    }
    /* 两条语句各自自动提交：崩溃在中间也能由启动恢复补齐（队列优先）。 */
    if (sqlite3_prepare_v2(g_db.db,
                           "INSERT OR IGNORE INTO delete_queue(object_id,requested_ms)"
                           " SELECT id,?2 FROM record_object WHERE locator=?1;",
                           -1, &st, NULL) == SQLITE_OK) {
        sqlite3_bind_text(st, 1, locator, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, (sqlite3_int64)zms_wall_ms());
        if (sqlite3_step(st) == SQLITE_DONE) {
            rc = 0;
        }
    }
    sqlite3_finalize(st);
    if (rc == 0) {
        sqlite3_stmt *u = NULL;

        if (sqlite3_prepare_v2(g_db.db,
                               "UPDATE record_object SET state=?2 WHERE locator=?1 AND state=?3;",
                               -1, &u, NULL) == SQLITE_OK) {
            sqlite3_bind_text(u, 1, locator, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(u, 2, ZCS_OBJ_DELETING);
            sqlite3_bind_int(u, 3, ZCS_OBJ_SEALED);
            (void)sqlite3_step(u);
            sqlite3_finalize(u);
        }
    }
    return rc;
}

int zcs_db_delete_list(zcs_db_delete *out, int max)
{
    sqlite3_stmt *st = NULL;
    int n = 0;

    if (!g_db.db || !out || max <= 0) {
        return -1;
    }
    if (sqlite3_prepare_v2(g_db.db,
                           "SELECT q.id,o.id,o.channel_key,o.format,o.locator,o.slot_id"
                           " FROM delete_queue q JOIN record_object o ON o.id=q.object_id"
                           " ORDER BY q.id LIMIT ?1;",
                           -1, &st, NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int(st, 1, max);
    while (sqlite3_step(st) == SQLITE_ROW && n < max) {
        zcs_db_delete *d = &out[n];

        memset(d, 0, sizeof(*d));
        d->queue_id = sqlite3_column_int64(st, 0);
        d->object_id = sqlite3_column_int64(st, 1);
        copy_text(d->channel_key, sizeof(d->channel_key), sqlite3_column_text(st, 2));
        d->format = sqlite3_column_int(st, 3);
        copy_text(d->locator, sizeof(d->locator), sqlite3_column_text(st, 4));
        d->slot_id = sqlite3_column_int64(st, 5);
        n++;
    }
    sqlite3_finalize(st);
    return n;
}

int zcs_db_delete_done(int64_t queue_id)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;

    if (!g_db.db) {
        return -1;
    }
    if (sqlite3_prepare_v2(g_db.db, "DELETE FROM delete_queue WHERE id=?1;", -1, &st, NULL) !=
        SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)queue_id);
    if (sqlite3_step(st) == SQLITE_DONE) {
        rc = 0;
    }
    sqlite3_finalize(st);
    return rc;
}

int zcs_db_delete_done_by_object(int64_t object_id)
{
    sqlite3_stmt *st = NULL;
    int rc = -1;

    if (!g_db.db) {
        return -1;
    }
    if (sqlite3_prepare_v2(g_db.db, "DELETE FROM delete_queue WHERE object_id=?1;", -1, &st,
                           NULL) != SQLITE_OK) {
        return -1;
    }
    sqlite3_bind_int64(st, 1, (sqlite3_int64)object_id);
    if (sqlite3_step(st) == SQLITE_DONE) {
        rc = 0;
    }
    sqlite3_finalize(st);
    return rc;
}
