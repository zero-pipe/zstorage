/**
 * @file zs_sink.h
 * @brief 录制容器 sink：PS（槽位）/ MP4（文件分段）/ fMP4（HLS 分片）。
 *
 * PS 仍由录制器直接写预分配槽位；MP4/fMP4 由本模块管理文件与 SQLite 对象登记。
 * 输入统一为 Annex-B 视频 ES（已补齐参数集）与音频 ES（AAC 可能带 ADTS）。
 */
#ifndef ZCS_EGRESS_RECORDER_ZS_SINK_H
#define ZCS_EGRESS_RECORDER_ZS_SINK_H

#include "zcs/config/zs_settings.h"
#include "zms/core/stream/hub.h"
#include "zms/media/codec/codec_id.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct zs_sink zs_sink;

/** 创建 MP4(2)/fMP4(3) sink；format=PS 返回 NULL（PS 走槽位写入器）。 */
zs_sink *zs_sink_create(int format, const zs_settings *cfg, const char *channel);

void zs_sink_destroy(zs_sink *s);

/** 写一帧视频（Annex-B）。@return 0 成功；-1 丢弃/错误 */
int zs_sink_write_video(zs_sink *s, const zms_media_source *src, const uint8_t *annexb,
                        size_t len, int keyframe, int64_t pts_ms, int64_t dts_ms);

/** 写一帧音频（AAC 可带 ADTS）。 */
int zs_sink_write_audio(zs_sink *s, const zms_media_source *src, const uint8_t *es, size_t len,
                        int64_t pts_ms, int64_t dts_ms);

/** 当前文件/目录收尾并登记对象（切段/停止时调用，幂等）。 */
void zs_sink_close(zs_sink *s);

/** 扫描基础目录，把未登记的 MP4/fMP4 对象补进 DB，清理未完成文件。 */
void zs_sink_reconcile(const zs_settings *cfg);

/** 按保留期回收 MP4/fMP4 对象（文件删除 + DB 标 deleted）。 */
void zs_sink_gc(const zs_settings *cfg);

#ifdef __cplusplus
}
#endif

#endif /* ZCS_EGRESS_RECORDER_ZS_SINK_H */
