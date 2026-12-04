# zero-storage 路线图

> 本文是 zcs_server（云存储节点）**唯一的设计与演进总览**，取代此前分散的多份历史文档
> （`ps-storage-record-playback.md`、`stream-pipeline.md`、`云存储旁路录制接入方案.md`、
> `current-stage-ingest-playback.md`、`http-flv-ws-flv-playback-design.md`、
> `pull-ingest-extensibility.md`、`延时实测与播放适配.md`，均已合并删除）。
> 目标读者：维护 zcs_server 的工程师、平台（zero-web-server）后端、客户端（zplayer/前端）与集群运维。
> 读法：想用 → 第 2/7 章；要改代码 → 第 3~5、11 章；看方向 → 第 9 章。

---

## 1. 定位与边界

zcs_server 是**中心视频云存储节点**：按通道**主动拉流**，把视频打成标准 **MPEG-PS** 写进**预分配槽位文件**
（`.zslot`），提供录像查询/删除、节点上报与**回放**（纯 RTSP + 录像 FLV/WS-FLV）。

| 做 | 不做 |
|---|---|
| 拉 URL 取流（rtsp/rtmp/http-flv/hls）→ 归一 → PS 槽位录制 | 内嵌 ONVIF/SDK/GB28181 协议栈（控制面留平台/网关） |
| 槽位池（容量/保留/回收/崩溃恢复）、关键帧索引 | 跨节点分布式文件系统（集群靠平台按通道分片 + URL 定向） |
| 录像查询/删除、节点状态、封口回调 | 全盘扫业务 MySQL（只通过 HTTP 与平台交互） |
| 回放：纯 RTSP（`/playback/<stream>?start=`）、HTTP-FLV/WS-FLV（VOD） | 把 PS 改 MP4；改上游 zmedia-server 的 MP4 录制 |
| 推流接收（RTSP/RTMP/RTP-PS，供出流/再拉录制） | 一期 AI 元数据（槽位头 `event_mask` 预留） |

**职责三分**：控制面 = zero-web-server（Go，录制计划/启停裁决/索引/清理）；数据面 = zcs_server（C，拉流/落盘/回放）；
取流源 = zmedia-server（ZCS，统一转出 RTSP，本工程从它 `/live/<key>` 拉流）。

---

## 2. 端到端架构

```
取流源(zmedia-server/设备直连 RTSP)
      │  rtsp://.../live/<channel_key>
      ▼
┌──────────────────── zcs_server 录像链路 ────────────────────┐
│ zcs_live_pull_proxy（按 URL scheme 分派 rtsp/rtmp/flv/hls） │
│   → live_ingest 归一(zcs_frame) → zcs_gop_queue(GOP 环)     │
│   → 录制 reader(seek_live_key) → zcs_clock 时间戳归一        │
│   → zm_ps_muxer PS 复用 → zcs_writer(聚合写/关键帧打标/切槽) │
│   → 槽位池 .zslot  FREE/WRITING/SEALED                     │
└────────────────────────────────────────────────────────────┘
      │ 封口回调 on_record_object → 平台录像对象表
      ▼
┌──────────────────── zcs_server 回放链路 ────────────────────┐
│ RTSP DESCRIBE /playback/<stream>?start=  (含 HTTP-FLV/WS-FLV) │
│   → zcs_vod_source_open(幂等/串行) → zslot_demuxer(数据区当PS) │
│   → vod_buffer(环形) → 每会话 vod_play_lane → RTSP/RTP 或 FLV │
└────────────────────────────────────────────────────────────┘
```

一句话：**录像 = 拉流归一进 GOP 环，另挂 reader → PS 复用 → 追加进槽位；回放 = 把槽位数据区当标准 PS 文件解复用，
喂 VOD 缓冲，按目标协议重打包出流。**

---

## 3. 核心数据模型（`.zslot`）

### 3.1 物理布局
单文件、创建时**一次性预分配** `slot_bytes`（默认 256MB），三段式：

```
0            Zone A 槽位头(512B，占前 4KB)
4096         Zone B 关键帧索引(index_bytes；每项 32B: utc_ms/pts_90k/file_offset)
4096+index   Zone C PS 数据区（顺序追加完整 PS pack；data_write_off 之后为预分配空洞）
file_bytes
```

- Zone C 是标准 MPEG-PS 字节流，从任意关键帧偏移起都可被标准解析器解。
- 索引只记关键帧起点；结束偏移由下一条（末条由 `data_write_off`）推出，故每条固定 32B。
- **崩溃恢复靠扫 Zone C 的 pack 链（`00 00 01 BA`）**，丢末尾半帧；写路径全程追加，**不依赖 fsync**。
- 文件尾有预分配空洞，**不能直接交给普通文件 demuxer**，回放用专用 zslot demuxer。

### 3.2 槽位头（`zcs_slot_header`，512B）
`magic("ZSLT")/version/header_crc`；`state` FREE(0)/WRITING(1)/SEALED(2)；`channel_id/slot_seq`；
`file_bytes/data_start_off/data_end_off/data_write_off`；`seg_start_utc_ms/seg_end_utc_ms`；
`keyframe_count/index_capacity/index_bytes/index_crc`；`stream[64]`（=channel_key，槽位自描述，回放按它检索）。

### 3.3 关键帧索引（`zcs_keyframe_entry`，32B）
`utc_ms`（二分检索键）/ `pts_90k`（64 位归一化，永不回绕）/ `file_offset` / `event_mask`(预留)。
`zcs_slot_find(utc_ms)` 二分返回 `<= utc_ms` 的最近关键帧，seek O(log n)。默认索引 1MB ≈ 32640 条（1s 1 I 帧约 9 小时）。

### 3.4 槽位池（`zcs_pool`）
状态机 `FREE → WRITING → SEALED → FREE`（**回收复用，不 unlink**）。

| 能力 | 行为 |
|---|---|
| 容量 | 槽位总数 = `capacity_bytes/slot_bytes`（上限 64K）；磁盘一次预分配、循环使用，删录像不释放磁盘 |
| acquire | 优先 FREE → 新建 → 回收最旧可回收 SEALED(`ref_count==0`) |
| release | 有关键帧→SEALED；空→FREE |
| pin/unpin | 回放期间钉住，`ref_count>0` 的 SEALED 不被容量/保留期回收 |
| expire | 按 `seg_end_ms + retention_days` 过期回收，与容量**双控、先到者回收** |
| 启动扫描 | 读槽位头；`WRITING`（上次异常退出）→ `zcs_slot_recover(seal_after=1)` 恢复并封口，**不跨进程续写** |
| find_range_stream | 按 channel_key + 时间范围返回有重叠的槽位（升序），供查询/回放定位 |

并发：池被录制线程与 webapi 查询线程同时访问，公开入口持 `zb_mutex`。

---

## 4. 录制链路

### 4.1 录制任务：主动拉流（非“见流就录”）
入口 `zcs_record_start(channel_key, pull_url?)`（`src/egress/recorder/egress_zcs_record_task.c`）：
- 任务表以 channel_key 主键去重、**幂等**（同 URL 直接返回，URL 变则重建代理）；上限 1024。
- 不给 URL 时兜底 `rtsp://<[storage]pull_host>:<pull_port>/live/<channel_key>`。
- 每任务持一个 `zcs_live_pull_proxy`：`retry_count=-1` 无限重连、`reconnect_delay_ms=3000`、内网 RTP/TCP。
- `on_ready` → `zcs_recorder_start(src, channel_key)` 把录制器挂到源 GOP；`on_error` 只记日志。
- 断流封口/重连由代理 + `publish_fini` 处理；删除任务 = `proxy_destroy → publish_fini → 封口 → 释放`（顺序固定）。
- ⚠️ **任务表只存内存，重启即空**：重启后需平台重发 `record/start`（见 7.4）。

### 4.2 录制器：GOP reader + 20ms tick
挂 `zcs_gop_reader_attach` 并 `seek_live_key` 追直播关键帧；`ZCS_REC_TICK_MS=20ms` 定时器每 tick 最多消费
`ZCS_REC_TICK_FRAMES=64` 帧；`zcs_gop_reader_read_muxed` 按 DTS 交织音视频。

### 4.3 时间戳归一（`zcs_clock`）——时间轴不膨胀的关键
相机原始 PTS 不可直接当索引（可能从 0 起、随机基准、33 位回绕(26.5h)、重启归零、与墙钟快慢不一）。拆两种用途：
- **帧间隔**：raw PTS 增量按 33 位回绕展开（`zcs_wrap_delta`）。
- **绝对时间**：首帧锚定墙钟，之后 `pts_90k` 64 位单调递增 + 对应 `utc_ms`；断流/归零/倒退 → 重锚并置 discontinuity。

规则：未锚定→锚定；增量 `<=0` 或 `>gap_ms`(2000)→按帧长前进一步并对齐墙钟；媒体超前墙钟→钳到 `墙钟+resync_ms`
（不累积，修正“录得越快时长越膨胀”）；媒体落后 `resync_ms`(3000)→向前重锚（只向前不倒退）。
**音视频各持一个时钟**（`clock`/`clock_audio`），各自首帧锚墙钟、天然同一时基，避免跨轨误判断流。
PES 写 33 位时间戳（`dts90 & ZCS_PTS_MASK`），索引存 64 位归一化时间。

### 4.4 参数集补齐（保证任意关键帧可解）
H.264 关键帧若内联 SPS/PPS 则提取，否则从 GOP 队列 `video_config`(FLV 风格 avcC) 兜底再前插（`zcs_h264_annexb_prepend_sps_pps`）；
H.265 vps/sps/pps 同理。`src/storage/zcs_playback.*` 导出时保证每个关键帧前带参数集。

### 4.5 PS 复用（`zm_ps_muxer`）
`src/bridge/zm_ps_muxer.c` 是 ZCS codec → libmpeg `ps_muxer` 的薄桥：`ps_muxer_add_stream`（H264/H265/H266；AAC/G711A/G711U），
每帧 `ps_muxer_input(..., pts_90k, dts_90k, es, len)`（关键帧带 `MPEG_FLAG_IDR_FRAME`），写回调交 `zcs_writer_push`。
复用器按到达码流懒创建；视频未到前的早期音频丢弃。

### 4.6 槽位写入器（`zcs_writer`）
```
每帧：  zcs_writer_begin_frame(w, keyframe, pts_90k, utc, now)
每包：  zcs_writer_push(w, ps_bytes, len, now)
心跳：  zcs_writer_tick(w, now)        // 到 flush_ms 刷盘
结束：  zcs_writer_close(w)            // 刷盘 + 归还槽位(封口)
```
- 关键帧用 `begin_frame(keyframe=1)` 提前打标，该帧第一个 pack 才写索引（file_offset=当前写偏移）。
- **只在关键帧边界切槽**（每槽从 IDR 起播）；开头非关键帧整帧丢弃直到首个关键帧。
- 聚合写：默认攒 `flush_kb=512KB` 或 `flush_ms=1000ms`；超大包直写。
- 切槽条件（任一且须关键帧）：`slot_max_second`(默认 900s) 到点 / 数据区剩余 `<= seal_margin_mb`(4MB)+当前缓冲。
  切槽流程：`flush → zcs_pool_release(封口旧槽) → zcs_pool_acquire(新槽)`。

### 4.7 封口与平台上报
- 封口前把 `seg_end` 推进到真实末帧（补最后 GOP 尾部，`zcs_slot_set_segment_end`），保证相邻段 `[start,end]` 连续。
- `rec_pump` 比对 `zcs_writer_slot_id` 变化 → `rec_report_sealed()`。
- 上报 `zcs_storage_hook_on_record_object(...)` → 平台 `on_record_object` 登记录像对象（按 locator 幂等）；切槽与停止各触发一次。
- 保留期回收：录制 tick 每分钟最多一次 `zcs_pool_expire`。

### 4.8 崩溃恢复
启动 `zcs_pool_open` 扫目录读头；`state==WRITING`（上次异常退出）→ `zcs_scan_ps_end` 顺序扫 pack 链得最后完整 pack 偏移 →
截断 `data_write_off`（丢半帧）→ `zcs_index_rebuild` 裁剪索引并刷 `index_crc` → 置 SEALED、**不跨进程续写**。幂等。

随后 `zcs_record_task_db_recover()` 做三件事：
1. 把盘上所有 SEALED 槽位对账进 SQLite（`record_object`，locator=`slot:<id>`）；
2. 把 DB 中对应槽位已不在 SEALED 的对象标为 deleted（保留期回收同步）；
3. 续做 `delete_queue` 中未完成的删除。
监听就绪后 `zcs_record_task_db_resume()` 按 `record_task.want=1` 重建拉流代理与录制器，不依赖平台重发。

### 4.9 三种录制形态（PS / MP4 / fMP4）
`record/start?format=` 可覆盖全局 `[storage] default_format`（1=ps 2=mp4 3=fmp4），
选择持久化在 `record_task.format`，重启按原格式恢复。

| 格式 | 落盘 | DB locator | 回放 |
| --- | --- | --- | --- |
| PS | 预分配 `.zslot`（`{storage.dir}`） | `slot:<id>` | RTSP/HTTP-FLV（`.zslot` demuxer） |
| MP4 | `{storage.dir}/mp4/<channel>/<date>/<ts>.mp4`（先写 `.part`，封口 rename） | 绝对文件路径 | `playback/start?object=<id>` → zms MP4 VOD（RTSP/HTTP-FLV） |
| fMP4 | `{storage.dir}/fmp4/<channel>/<date>/<ts>/`：`init.mp4` + `NNNNN.m4s` + `index.m3u8` | 绝对目录路径 | `playback/start?object=<id>` 返回 `/zcs_server/hls/<id>/index.m3u8`，按 HLS 拉流 |

- MP4/fMP4 以关键帧为切段边界，单段最长 `slot_max_second`；
- 录像对象统一写 `record_object`，`record/query` 返回 `format/object/locator`；
- 删除统一 `record/delete?objects=<id,...>` 或 `slots=<id,...>`，走删除队列；
- fMP4 的 HLS 文件由 zcs_server 注册的 `/zcs_server/hls/*` 只读路由提供（白名单文件名）。

---

## 5. 回放链路

### 5.1 纯 RTSP 入口（主用）
```
rtsp://<host>:<rtsp_port>/playback/<stream>?start=<段内相对毫秒>
```
- app 取 `[record] playback_app`（默认 `playback`）；`stream` 末尾连续数字即槽位号（`42`/`ps_42`/`<channel>_42`），
  DESCRIBE 时由 `zcs_server_slot_path_resolver` 映射 `.zslot` 绝对路径。
- `start` 可省；首 PLAY 优先级：客户端 `Range: npt>0` > URL `?start=` > 兼容 `vod_initial_seek_ms`。
- 每 RTSP 会话独立 play lane（reader+fifo+偏移），多客户端看不同位置互不干扰；TEARDOWN 后 lane 关闭，
  源在 `reader_count` 归零、经 none_reader 延时回收。
- HTTP 回放接口仅兼容保留（`playback/start` 只登记偏移+预开源，幂等；`playback/stop` 延后回收）。

### 5.2 VOD 源打开：幂等 + 串行化（竞态修复）
`zcs_vod_source_open_vhost(...)`（`src/vod/io/source.c`）注册/复用媒体源、建 VOD reader、绑 poller、广播 `ORIGIN_MP4_VOD`。
HTTP `playback/start` / RTSP DESCRIBE / RTMP play 可能同时打开同一流，故 `zcs_media_source_vod_begin_open` 在同一把注册表锁内原子判定：
`OK`（本线程收尾）/`HAS_READER`（复用）/`BUSY`（等 2ms 重试，最多 `ZCS_VOD_OPEN_WAIT_MS=2000`）。失败只走一次 unregister，保证只 free 一次。

### 5.3 停止/回收引用守卫（拖动崩溃根因）
回放期存在 `reader_count`（各会话 lane reader）与 `vod_play_lane_ref`（lane 持 publisher）。
`zcs_vod_source_stop` / `zcs_media_source_unregister_vod` 在 `reader_count>0 || vod_play_lane_ref>0` 时**延后回收**；
唯一真正回收点 = none_reader（读者归零 → 默认 20s 复查 → stop）。lane 关闭先 `vod_lane_pub_release` 再关 reader，
保证「reader_count==0 时 vod_play_lane_ref 必为 0」。

### 5.4 zslot demuxer（`src/media/container/zslot/zslot_demuxer.c`）
注册为 `ZCS_CONTAINER_ZSLOT`，实现标准容器 vtable：open 解析头/快照 data 范围/建 mpegps demuxer；probe codecs 用一次性 demuxer 读前几块；
pump 每次读 192KB 喂 PS demuxer；seek 用 `zcs_slot_find(<=target)` 定位关键帧（入参/出参皆段内相对毫秒）；duration = seg_end − 首关键帧 UTC。
输出统一为 `MP4_SAMPLE`（与 MP4/MKV/FLV 同一条 VOD 路径）。
**时间戳域换算**：PS 33 位 90kHz 与索引 64 位 UTC 不同刻度，用 `zcs_utc_to_ts_domain` + `zcs_demux_rel_ms`（回绕感知，`ZCS_TS_WRAP_MS=2^33/90k` 周期）得段内相对毫秒，避免每帧 dts=0 导致播放不前进。

### 5.5 VOD 缓冲 + play lane + 出流
`zslot demuxer → vod_buffer(环形,写满背压) → vod_buffer_reader(独立游标) → vod_play_lane(reader+fifo+seek+追帧) → RTSP/RTP 出流`。
`VOD_LANE_FIFO_HW=128` 高水位；写满不淘汰当前 read_seq；`demux_fill` 按 lag 目标(48) 预灌；`seek_ms` 同步对齐 FIFO 到最近视频关键帧。

### 5.6 拖动/定位
- **同会话 seek**：拖动后对同 RTSP 会话重发 PLAY 带 `Range: npt=<ms>`，`handle_play` 的 is_replay 分支对**该会话 lane** seek 到最近关键帧再重灌 fifo（在会话自己的 poller 上执行）。
- **重连定位**：TEARDOWN 后带新 `?start=` 重开，新会话/新 lane。
- 跨槽位：平台先 `record/query` 得有序槽位，再按槽位号逐个给 `/playback/<channel>_<slot>?start=`。

### 5.7 销毁线程安全
`mp4_tick`/泵送跑在 poller；`zn_timer_stop` 不等在途回调。跨线程直接释放 reader/fifo → 回调对已释放内存加锁 → 崩溃。
故 `zcs_vod_play_lane_close` 把销毁投递回 poller（`zn_poller_async`），同线程串行；file reader 关闭加 `closing` 标志并在 poller 做同步闸门。

### 5.8 网页出口：HTTP-FLV / WS-FLV（VOD，已实现 M1+M2）
- URL：`http(s)://<host>:<http_port>/<playback_app>/<stream>.flv?start=<ms>&end=<ms>[&seek=<sec>]`；
  WS-FLV 同路径 + `Upgrade: websocket`。`start/end` 为**段内相对毫秒**，`end` 到达即停并关闭；兼容 `seek`/`t`(秒) 作起点。
- 实现：复用 `zcs_vod_flv_muxer`（buffer_reader→FLV tag）+ 每会话 play lane；`src/session/http/flv_vod.c` 负责路由/启动/发送/收尾；
  WS 仅把同一 FLV 字节流套 WS 二进制帧（`ws_mode`）。
- 响应：HTTP 200 `Content-Type: video/x-flv`、`Access-Control-Allow-Origin:*`、`Connection: close`、`X-Vod-Duration-Ms`；
  WS 101 后按 binary 帧推送。
- 背压：`out_pending > 128KB` 暂停取数；`reader_add/remove` 必须配对（否则破坏 none_reader 回收）。
- **M3（未做）**：直播 HTTP-FLV、`speed` 倍速、字节 Range 缓存、跨槽位链式。

---

## 6. 取流接入与场景对照

**核心结论**：“从设备拉”和“从流媒体拉”对 zcs_server 是同一套 URL 拉流机制，差别只在 URL。
只要最终能给出一个可拉 URL，zcs_server 都能“拉流 + 录制 + RTSP 出流”。

| # | 场景 | 控制面 | zcs_server 动作 | 现状 |
|---|---|---|---|---|
| 1 | ONVIF 直连设备 | 平台 GetStreamUri | `record/start channel= url=rtsp://设备/...` | ✅ |
| 2 | SDK 经流媒体（推荐） | 平台 SDK → zms | `record/start channel=<key>`（默认拉 zms `/live/<key>`） | ✅ |
| 3 | GB28181 经 zms | 平台/信令 | `record/start url=rtsp://zms/...` | ✅ |
| 4 | GB28181 直接 RTP-PS 推 | 平台 | 能收；需再自拉才录 | 🟡 |
| 5 | RTSP / RTMP 推流 | —— | 能收；同上 | 🟡 |
| 6 | HTTP-FLV / HLS 上游 | —— | `record/start url=http(s)://...` | ✅ |
| 7 | SDK 帧不经任何服务器 | 平台 SDK | —— | ❌（不内嵌 SDK） |
| 8 | 集群跨节点回放 | 平台调度 | URL 指向持槽位节点 | ✅ |

---

## 7. 对外接口契约

### 7.1 录制控制面（平台 → zcs_server，`GET /index/api/zcs_server/...`，带 `?secret=`）
| 接口 | 参数 | 说明 |
|---|---|---|
| `record/start` | `channel` `[url=]` | 创建/复用录制任务；幂等（同 channel+url 直接返回，url 变重建） |
| `record/stop` | `channel` | 停代理、封口、释放 |
| `record/list` | — | 任务列表（channel/url/recording/online/startedMs） |
| `record/query` | `[channel=]` `start` `end`(ms) | 返回命中有序槽位段 `{slot,channel,start,end,size}` |
| `record/delete` | `slots=1,2,3` | 按槽位删（仅 SEALED 且未钉住） |
| `node/status` | — | 容量/已用/槽位/空闲/活跃任务 |

统一响应 `{code,msg,data}`；`code` 0 成功 / -1 通用 / -100 鉴权 / -300 参数 / -500 未找到。`[api] secret` 空时仅本机可访问。

### 7.2 回放（客户端直连，不走控制面）
- RTSP：`rtsp://<host>:<rtsp_port>/playback/<stream>?start=<段内相对ms>`（流末尾数字=槽位号）。
- HTTP-FLV / WS-FLV：见 5.8。
- `playback/start` / `playback/stop` 仅兼容保留（返回 `app/stream/slot/start/duration`）。

### 7.3 注册与封口回调（zcs_server → 平台，见第 10 章平台协同）
- `on_storage_started` / `on_storage_keepalive`：`{version,type:"zcs_server",ip,hookIp,streamIp,secret,httpPort,rtspPort,capacityGb,usedGb,slots,freeSlots,mediaServerId,hook_index}`。
- `on_record_object`：`{channel,format,locator,startTime,endTime,durationMs,fileSize,status,mediaServerId}`，平台按 `locator` 幂等入库。

### 7.4 重启自动续录（本地优先，不依赖平台）
录制任务、录像对象、删除队列持久化在本地 SQLite（`[db] path`，WAL）：
- `record/start` 先以 `want=1` 落库再建拉流代理；`record/stop` 置 `want=0`；
- 进程崩溃/重启后，`auto_resume=1` 时按 `want=1` 自动重建拉流与录制，已写槽位先封口入 DB；
  MP4 丢弃未完成 `.part`、已封口文件补登，fMP4 以带 `index.m3u8` 的会话目录补登；
- 显式 stop 的任务不会被恢复；`auto_resume=0` 时仅标记 interrupted，等平台重下发。
平台侧原有“收到 `on_storage_started` 清陈旧 active 并重建任务”的逻辑保留为兼容/兜底，但不再是恢复的唯一路径。

---

## 8. 能力现状矩阵

| 能力 | 状态 | 位置 |
|---|---|---|
| 拉流 rtsp/rtmp/http-flv/hls（静态分派） | ✅ | `src/pull/proxy.c` |
| PS 槽位录制 / 槽位池 / 崩溃恢复 | ✅ | `src/storage/*`、`src/egress/recorder/egress_zcs_recorder.c` |
| SQLite 任务/对象/删除队列持久化 | ✅ | `src/storage/zcs_db.c`、`3rdpart/sqlite3` |
| MP4 录制（文件分段 + VOD 回放） | ✅ | `src/egress/recorder/zcs_sink.c` |
| fMP4 录制（init/m4s/m3u8 + HLS 路由） | ✅ | `src/egress/recorder/zcs_sink.c`、`src/host/zcs_hls_route.c` |
| 默认从 zms `/live/<key>` 拉流录制 | ✅ | `egress_zcs_record_task.c` |
| RTSP 回放（起播/拖动/倍速/暂停恢复/多客户端） | ✅ 稳定 | `src/session/rtsp/*`、`src/vod/*` |
| HTTP-FLV / WS-FLV 录像回放（VOD，M1+M2） | ✅ 已实现（待现场联调） | `src/vod/play/flv_muxer.c`（路由由 zms 原生 VOD 提供） |
| 录像文件下载 | ✅ | zms 通用 VOD `/index/api/record/download` |
| RTP-PS(GB28181) 推流接收 | ✅（收流，需再拉才录） | `src/protocol/rtp/ps_server.c` |
| RTSP/RTMP 推流接收 | ✅ | `session/rtsp/record.c`、`session/rtmp/session_publish.c` |
| HTTP-FLV **直播**出流 / HLS | ❌ 未实现（骨架被裁） | —— |

---

## 9. 演进路线

### 9.1 已完成（里程碑）
- **M0 存储内核**：`.zslot` 槽位格式 + 槽位池 + 时间戳归一 + 崩溃恢复 + 封口上报。
- **M1 录制**：主动拉流任务表、PS 复用、聚合写/切槽、默认 zms 拉流。
- **M2 回放**：纯 RTSP URL、VOD 源打开幂等/串行、拖动同会话 seek、停止引用守卫、销毁回投 poller（修复拖动期 UAF）。
- **M3 网页出口（VOD）**：HTTP-FLV + WS-FLV 录像回放（`start/end` 段内相对毫秒，T±10s 场景）。
- **M4 解耦与三格式**：zcs_server 只依赖 zms 公共头；zms 移除录制业务；SQLite 本地权威
  （任务/对象/删除队列）与启动对账/自动续录；PS / MP4 / fMP4 三种录制及按对象回放删除；
  MP4/fMP4 保留期回收。
- **平台协同**：`on_storage_started` 触发旁路录制重建，解决重启不续录（本地自动续录为兜底）。

### 9.2 下一步（按需）
| 项 | 内容 | 风险 |
|---|---|---|
| 直播 HTTP-FLV / WS-FLV | 复用 FLV muxer，从 GOP 环出流 | 中（背压/断连） |
| 回放倍速 `speed` | FLV 出口倍速节奏 | 低 |
| 字节 Range / 跨槽位链式 | FLV 缓存 / 一个 URL 连续多段 | 中 |
| RTSP 倍速中途切换 | `set_play_scale` 未重定基 `play_wall_ms`，中途改速会突刺；建议客户端改速时带 `Range: npt` 重定位 | 低 |
| AAC 描述子 | 给 `ps_muxer_add_stream` 传 AudioSpecificConfig，消除 ffmpeg channel element 告警 | 低 |

### 9.3 取流开放化（未来，非本期；默认关闭不破坏现状）
目标：拉流后端注册化、录制入口升级为源描述、推流直挂录制。
- **A** 拉流源注册化：`zcs_pull_source_ops {name,probe,create/play/stop/destroy}` + `zcs_pull_source_register()`，内置四协议改为内置注册（纯内部重构，行为不变）。
- **B** `record/start` 增可选 `type=url|device|push`，`url` 保持默认。
- **C** 推流自动录制（`on_media_publish` 命中规则直接挂录制），**默认关闭**。
- **D** GB28181/私有协议作为插件接入（插件独立库，不污染主库）。
- **E**（不做）厂商 SDK 内嵌进存储节点（`Source` 插件内嵌 SDK —— 不推荐）。

### 9.4 不做 / 红线
- 不把 ONVIF/SDK 协议栈内嵌进 zcs_server；控制面留平台。
- 不做跨节点分布式文件系统；集群靠平台按通道分片 + 回放 URL 定向持槽位节点。
- 不改回放协议为运行中跨会话 seek（同会话 Range 或重连定位）。
- PS 槽位格式保持稳定；MP4/fMP4 走文件分段，不反向依赖 zmedia-server 的录制实现。

---

## 10. 性能与延时基线（2026-11-24 实测，ZCS）
> 供播放器适配参考：首屏 ≤2s 可接受、>3s 无竞争力。

| 指标 | WebRTC | HTTP-FLV | RTMP | RTSP-TCP | HLS |
|---|---|---|---|---|---|
| 首屏(s) | 0.32 | 0.10 | 0.25 | 0.87 | 0.11(画面偏旧) |
| 稳态端到端(s) | 0.06 | 0.44 | 0.49 | 0.73 | 1.8 |

- ZCS 自身够快，瓶颈在播放端缓冲（网页 `videoBuffer=0.2`、zplayer libmpv 默认 readahead ~1s）。
- 所有直播协议从最近关键帧回放 GOP 缓存（`gop_target_gops=3`），0.7s 内追上直播。
- WebRTC 需 `-DZCS_ENABLE_WEBRTC=ON` + `externIP` 填真实 IP；纯色/静止画面 WebRTC 出不了帧属编码器退化，FLV/RTSP 不受影响。
- 单节点并发上限受单 media events poller（录制 tick）与 `poller_threads`/`vod_work_threads` 限制；集群按通道分片，NVR 32/64 路问题靠多节点解决。

---

## 11. 运行约定与红线（改代码必守）

### 11.1 线程模型
- poller 线程（`poller_threads` 默认 2）：所有 socket 事件、定时器、状态机、验签、webhook、录制同步写；**禁止**阻塞调用/DNS/sleep/跨线程等锁。
- 后台 IO 线程：VOD 文件、录制的“关文件”等慢磁盘；**禁止**访问会话状态。
- 延时用 `zn_poller_do_delay`/`zn_timer_*`，禁 `zb_sleep_ms`；跨线程访问只经 `zn_poller_async` 回投属主 poller；回调单次处理设上限。
- 会话对象只在其 poller 线程释放；异步回调存活期间不得释放（`destroy_token`/引用计数）。

### 11.2 鉴权
- 唯一入口 `zcs_auth_check()`，`zcs_auth_set_verifier()` 注册；**本地验签**，不查库/不回调/不发网络请求；必须在调用方线程同步返回。
- `[auth] enable=0`（默认）全放行；`=1` 未注册实现即 fail-closed；拒绝按协议回码（RTMP BadAuth / RTSP-HTTP 403 / SRT 关闭 / RTP-PS `ZN_ERR_DENIED`）。

### 11.3 内存/录制
- GOP 环读取的 `slot.data` 仅到该 reader 下次读取前有效；跨线程/长期保存须拷贝或增引用。
- MP4 写盘在 poller 同步，关文件投后台 IO 池；切片先写 `.tmp` 后 `rename`。
- zcs_server 录制写盘同样在 poller 同步，落盘错误由 `zcs_writer_push` 反馈并 `stalled`（丢弃到下一关键帧再切槽）。

### 11.4 错误码与质量门禁
- `zn_err_t` 函数不得 `return -1`（=NOMEM），统一 `ZN_ERR_*`；调用用 `!= ZN_OK`；忽略返回值显式 `(void)`。
- 栈帧 ≤2KB，禁大栈缓冲/`alloca`；分层依赖只向下（`core/media → bridge → egress → publish/play/vod/pull → session → protocol`，`ops` 可依赖所有）。
- 测试：`tests/test_*.c` + `ctest -C Release -LE integration`；改 WebRTC/SRT 须用对应 ON 的构建验证；CI Linux 双矩阵 + ASan/UBSan。

---

## 12. 配置（`[storage]`）
`enable`(0) / `dir`(./www/zcs_server) / `capacity_gb`(2048) / `retention_days`(7) / `slot_size_mb`(256) / `index_kb`(1024) /
`free_watermark_pct`(5) / `flush_kb`(512) / `flush_ms`(1000) / `slot_max_second`(900) / `seal_margin_mb`(4) /
`pull_host`(127.0.0.1) / `pull_port`(554)。`pull_host/pull_port` 应指向真正的 zms。`[record] playback_app` 默认 `playback`。

---

## 13. 代码索引

| 事项 | 位置 |
|---|---|
| 槽位格式/头/索引/恢复/append/seal | `src/storage/zcs_slot.{c,h}` |
| 槽位池（容量/保留/回收/pin/检索） | `src/storage/zcs_pool.{c,h}` |
| 时间戳归一（33 位回绕/墙钟/双时钟） | `src/storage/zcs_clock.{c,h}` |
| 写入器（聚合写/切槽/关键帧打标） | `src/storage/zcs_writer.{c,h}` |
| 导出 PS / 参数集 / 时间换算 | `src/storage/zcs_playback.{c,h}` |
| 录制器（GOP→PS→槽位、封口上报） | `src/egress/recorder/egress_zcs_recorder.c` |
| 录制任务（主动拉流/任务表/查询/删除） | `src/egress/recorder/egress_zcs_record_task.c` |
| PS 复用桥 | `src/bridge/zm_ps_muxer.c` |
| zslot demuxer / MPEG-PS 解复用 | `src/media/container/zslot/zslot_demuxer.c`、`.../mpegps/mpegps_demuxer.c` |
| VOD 源打开/幂等/停止守卫 / reader | `src/vod/io/source.c`、`src/vod/io/{reader,file_reader}.c` |
| VOD play lane（缓冲/seek/销毁回投 poller） | `src/vod/play/play_lane.c` |
| FLV 出口（VOD） | `src/vod/play/flv_muxer.c`（路由由 zms 原生 VOD 提供） |
| 回放控制面 API / 录制查询 API | `src/ops/api/webapi/webapi_zcs_{playback,record}.c` |
| 槽位路径解析器 / playback_app | `src/ops/server/zcs_server.c`、`[record] playback_app` |
| RTP-PS 直推（GB28181） | `src/protocol/rtp/ps_server.c` |
| 封口 webhook / 注册上报 | `src/ops/api/webhook/webhook_client.c` |
| 媒体源/注册表/打开权 | `src/core/stream/hub.c`、`include/zcs/core/stream/hub.h` |
| 平台侧录制编排/重启重建 | `zero-web-server/internal/application/recordplan/service.go` |
| 平台侧 hook（注册/封口） | `zero-web-server/internal/interfaces/hook/handler.go` |
| 平台侧 zcs_server 客户端 | `zero-web-server/internal/storagekit/client.go` |
