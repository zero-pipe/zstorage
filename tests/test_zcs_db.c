/**
 * @file test_zcs_db.c
 * @brief SQLite 持久化：schema、任务、对象查询、删除队列与重启持久性。
 */
#include "zcs/storage/zcs_db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <direct.h>
#include <process.h>
#define TEST_MKDIR(p) _mkdir(p)
#define TEST_GETPID() _getpid()
#else
#include <sys/stat.h>
#include <unistd.h>
#define TEST_MKDIR(p) mkdir((p), 0777)
#define TEST_GETPID() getpid()
#endif

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);              \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static void make_paths(char *dir, size_t dir_cap, char *db, size_t db_cap)
{
    const char *tmp = getenv("TEMP");

    if (!tmp || !tmp[0]) {
        tmp = getenv("TMP");
    }
    if (!tmp || !tmp[0]) {
        tmp = ".";
    }
    snprintf(dir, dir_cap, "%s/zcs_db_test_%d", tmp, (int)TEST_GETPID());
    snprintf(db, db_cap, "%s/test.db", dir);
}

static void cleanup(const char *dir, const char *db)
{
    char path[1024];

    remove(db);
    snprintf(path, sizeof(path), "%s-wal", db);
    remove(path);
    snprintf(path, sizeof(path), "%s-shm", db);
    remove(path);
    remove(dir);
}

int main(void)
{
    char dir[512];
    char db_path[768];
    zcs_db_task tasks[8];
    zcs_db_object objs[8];
    zcs_db_delete dels[8];
    zcs_db_object obj;

    make_paths(dir, sizeof(dir), db_path, sizeof(db_path));
    cleanup(dir, db_path);
    (void)TEST_MKDIR(dir);
    CHECK(zcs_db_open(db_path) == 0);
    CHECK(zcs_db_is_open() == 1);
    CHECK(zcs_db_schema_version() == 1);

    /* 任务：want=1 才恢复，状态可更新。 */
    CHECK(zcs_db_task_upsert("chA", "rtsp://x/live/chA", ZCS_FMT_PS, 1, ZCS_TASK_STARTING) == 0);
    CHECK(zcs_db_task_upsert("chB", "rtsp://x/live/chB", ZCS_FMT_MP4, 1, ZCS_TASK_STARTING) == 0);
    CHECK(zcs_db_task_upsert("chC", "rtsp://x/live/chC", ZCS_FMT_PS, 0, ZCS_TASK_STOPPED) == 0);
    CHECK(zcs_db_task_list_wanted(tasks, 8) == 2);
    CHECK(strcmp(tasks[0].channel_key, "chA") == 0);
    CHECK(tasks[0].format == ZCS_FMT_PS);
    CHECK(zcs_db_task_set_state("chA", ZCS_TASK_RECORDING) == 0);
    CHECK(zcs_db_task_list_wanted(tasks, 8) == 2);
    CHECK(tasks[0].state == ZCS_TASK_RECORDING);

    /* 对象：按 locator 幂等 upsert。 */
    memset(&obj, 0, sizeof(obj));
    snprintf(obj.channel_key, sizeof(obj.channel_key), "chA");
    obj.format = ZCS_FMT_PS;
    snprintf(obj.locator, sizeof(obj.locator), "slot:1");
    obj.slot_id = 1;
    obj.start_ms = 1000;
    obj.end_ms = 2000;
    obj.bytes = 4096;
    obj.state = ZCS_OBJ_SEALED;
    CHECK(zcs_db_object_upsert(&obj) == 0);
    CHECK(obj.id > 0);

    memset(&obj, 0, sizeof(obj));
    snprintf(obj.channel_key, sizeof(obj.channel_key), "chA");
    obj.format = ZCS_FMT_PS;
    snprintf(obj.locator, sizeof(obj.locator), "slot:2");
    obj.slot_id = 2;
    obj.start_ms = 2000;
    obj.end_ms = 3000;
    obj.state = ZCS_OBJ_SEALED;
    CHECK(zcs_db_object_upsert(&obj) == 0);

    CHECK(zcs_db_object_query("chA", 500, 1500, 0, objs, 8) == 1);
    CHECK(strcmp(objs[0].locator, "slot:1") == 0);
    CHECK(zcs_db_object_query("chA", 0, 5000, ZCS_FMT_PS, objs, 8) == 2);
    CHECK(zcs_db_object_query("chB", 0, 5000, 0, objs, 8) == 0);
    CHECK(zcs_db_object_query("chA", 3001, 4000, 0, objs, 8) == 0);

    /* 删除队列：入队幂等，完成后清空。 */
    CHECK(zcs_db_delete_enqueue("slot:1") == 0);
    CHECK(zcs_db_delete_enqueue("slot:1") == 0);
    CHECK(zcs_db_delete_list(dels, 8) == 1);
    CHECK(strcmp(dels[0].locator, "slot:1") == 0);
    CHECK(dels[0].slot_id == 1);
    CHECK(zcs_db_object_find_by_slot(1, objs) == 1);
    CHECK(objs[0].state == ZCS_OBJ_DELETING);
    CHECK(zcs_db_delete_done(dels[0].queue_id) == 0);
    CHECK(zcs_db_delete_list(dels, 8) == 0);
    CHECK(zcs_db_object_set_state("slot:1", ZCS_OBJ_DELETED) == 0);

    /* 重启持久性。 */
    zcs_db_close();
    CHECK(zcs_db_open(db_path) == 0);
    CHECK(zcs_db_object_query("chA", 0, 5000, 0, objs, 8) == 1);
    CHECK(strcmp(objs[0].locator, "slot:2") == 0);
    CHECK(zcs_db_task_list_wanted(tasks, 8) == 2);

    CHECK(zcs_db_task_remove("chA") == 0);
    CHECK(zcs_db_task_remove("chB") == 0);
    CHECK(zcs_db_task_remove("chC") == 0);
    CHECK(zcs_db_task_list_wanted(tasks, 8) == 0);
    zcs_db_close();
    CHECK(zcs_db_is_open() == 0);
    cleanup(dir, db_path);
    printf("test_zcs_db ok\n");
    return 0;
}
