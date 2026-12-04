/**
 * @file test_zcs_sink_gc.c
 * @brief MP4/fMP4 保留期回收：过期对象删文件并标 deleted，未过期对象保留。
 */
#include "zcs/egress/recorder/zcs_sink.h"
#include "zcs/storage/zcs_db.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <direct.h>
#include <io.h>
#include <process.h>
#define TEST_MKDIR(p) _mkdir(p)
#define TEST_RMDIR(p) _rmdir(p)
#define TEST_GETPID() _getpid()
#else
#include <sys/stat.h>
#include <unistd.h>
#define TEST_MKDIR(p) mkdir((p), 0777)
#define TEST_RMDIR(p) rmdir(p)
#define TEST_GETPID() getpid()
#endif

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "check failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__);              \
            return 1;                                                                              \
        }                                                                                          \
    } while (0)

static int touch(const char *path, const char *text)
{
    FILE *fp = fopen(path, "wb");

    if (!fp) {
        return -1;
    }
    if (text) {
        fwrite(text, 1, strlen(text), fp);
    }
    fclose(fp);
    return 0;
}

static int add_object(const char *channel, int format, const char *locator, uint64_t end_ms,
                      int64_t *id_out)
{
    zcs_db_object obj;

    memset(&obj, 0, sizeof(obj));
    snprintf(obj.channel_key, sizeof(obj.channel_key), "%s", channel);
    obj.format = format;
    snprintf(obj.locator, sizeof(obj.locator), "%s", locator);
    obj.start_ms = end_ms > 1000 ? end_ms - 1000 : 0;
    obj.end_ms = end_ms;
    obj.bytes = 100;
    obj.state = ZCS_OBJ_SEALED;
    {
        int rc = zcs_db_object_upsert(&obj);

        if (id_out) {
            *id_out = obj.id;
        }
        return rc;
    }
}

int main(void)
{
    char root[512];
    char db_path[768];
    char path[1024];
    char mp4[1024];
    char fmp4[1024];
    char fresh[1024];
    const char *tmp = getenv("TEMP");
    zcs_settings cfg;
    zcs_db_object obj;
    int64_t id_old_mp4 = 0;
    int64_t id_old_fmp4 = 0;
    int64_t id_fresh = 0;
    uint64_t now = (uint64_t)time(NULL) * 1000ull;
    int old_end = (int)(now - 3ull * 86400000ull);

    if (!tmp || !tmp[0]) {
        tmp = getenv("TMP");
    }
    if (!tmp || !tmp[0]) {
        tmp = ".";
    }
    snprintf(root, sizeof(root), "%s/zcs_sink_gc_%d", tmp, (int)TEST_GETPID());
    snprintf(db_path, sizeof(db_path), "%s/test.db", root);
    (void)TEST_MKDIR(root);

    snprintf(mp4, sizeof(mp4), "%s/old.mp4", root);
    snprintf(fresh, sizeof(fresh), "%s/new.mp4", root);
    snprintf(fmp4, sizeof(fmp4), "%s/old_fmp4", root);
    CHECK(touch(mp4, "mp4") == 0);
    CHECK(touch(fresh, "mp4") == 0);
    CHECK(TEST_MKDIR(fmp4) == 0);
    snprintf(path, sizeof(path), "%s/init.mp4", fmp4);
    CHECK(touch(path, "init") == 0);
    snprintf(path, sizeof(path), "%s/index.m3u8", fmp4);
    CHECK(touch(path, "#EXTM3U\n") == 0);
    snprintf(path, sizeof(path), "%s/00000.m4s", fmp4);
    CHECK(touch(path, "seg") == 0);

    CHECK(zcs_db_open(db_path) == 0);
    CHECK(add_object("ch", ZCS_FMT_MP4, mp4, (uint64_t)old_end, &id_old_mp4) == 0);
    CHECK(add_object("ch", ZCS_FMT_FMP4, fmp4, (uint64_t)old_end, &id_old_fmp4) == 0);
    CHECK(add_object("ch", ZCS_FMT_MP4, fresh, now, &id_fresh) == 0);

    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.dir, sizeof(cfg.dir), "%s", root);
    cfg.retention_days = 1;
    zcs_sink_gc(&cfg);

    {
        zcs_db_object rows[8];

        CHECK(zcs_db_object_find_by_id(id_old_mp4, &obj) == 1);
        CHECK(obj.state == ZCS_OBJ_DELETED);
        CHECK(zcs_db_object_find_by_id(id_old_fmp4, &obj) == 1);
        CHECK(obj.state == ZCS_OBJ_DELETED);
        CHECK(zcs_db_object_find_by_id(id_fresh, &obj) == 1);
        CHECK(obj.state == ZCS_OBJ_SEALED);
        /* 查询只返回 sealed：过期的两个对象不再出现。 */
        CHECK(zcs_db_object_query("ch", 0, now + 1000, 0, rows, 8) == 1);
        CHECK(strcmp(rows[0].locator, fresh) == 0);
    }
    CHECK(access(mp4, 0) != 0);
    CHECK(access(fresh, 0) == 0);
    CHECK(access(fmp4, 0) != 0);

    zcs_db_close();
    remove(db_path);
    snprintf(path, sizeof(path), "%s-wal", db_path);
    remove(path);
    snprintf(path, sizeof(path), "%s-shm", db_path);
    remove(path);
    remove(fresh);
    (void)TEST_RMDIR(root);
    printf("test_zcs_sink_gc ok\n");
    return 0;
}
