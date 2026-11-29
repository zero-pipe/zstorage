# PS 流存储 · 录像 · 回放 关键技术与流程

> 读者：接手/维护 zstorage 的工程师。本文讲清三件事——
> ① **PS 流怎么落盘**（预分配槽位 + 关键帧索引，断电可恢复）；
> ② **录像链路怎么跑**（主动拉流 → 归一 → PS 复用 → 槽位）；
> ③ **回放链路怎么跑**（槽位当 PS 文件解复用 → VOD 缓冲 → RTSP 出流）。
>
> 配套文档：`docs/stream-pipeline.md`（全局数据通路）、`docs/云存储旁路录制接入方案.md`（平台侧契约）。
> 代码索引见文末第 10 节。

---

## 1. 定位与术语

zstorage 是**中心视频云存储节点**：按通道**主动拉流**，把视频打成标准 **MPEG-PS** 写进**预分配槽位文件**（`.zslot`），提供录像查询与 **RTSP 回放**。回放只走 RTSP：平台只下发一个 `rtsp://.../playback/<stream>?start=<ms>` 地址；播放器拖动通过同会话 `Range: npt=` 或带着新 `?start=` 重连定位，不经过 HTTP 控制面。

| 术语 | 含义 |
|---|---|
| PS | MPEG Program Stream，GB28181/行业摄像机常用封装 |
| 槽位（slot） | 一个固定大小的 `.zslot` 文件，是磁盘上的落盘单元，可循环复用 |
| 槽位池（pool） | 管理一批槽位的容量/保留期/回收/检索 |
| 槽位写入器（writer） | 单通道写端：PS pack 聚合写 + 关键帧打标 + 切槽 |
| 关键帧索引 | 槽位内 Zone B，按 `utc_ms` 二分定位，seek 用 |
| 录制任务（record task） | 以 `channel_key` 为主键的"拉一路、录一路"的主动拉流任务 |
| channel_key | 业务主键，形如 `<设备内码>_<通道内码>`，写入槽位头作为回放检索键 |

**边界**：zstorage 只做 PS 录像、索引、查询/删除、节点上报、RTSP 回放。不做 MP4 点播录制、HLS/DASH/HTTP-FLV 播放、WebRTC/ONVIF/GB28181 信令（对应模块已从本工程裁剪）。

---

## 2. 端到端架构

```mermaid
flowchart LR
  subgraph SRC["取流源 = zmedia-server (ZCS)"]
    ZCS["rtsp://host/live/&lt;channel_key&gt;"]
  end

  subgraph REC["录像链路 (zstorage)"]
    P["拉流代理<br/>zcs_live_pull_proxy"] --> ING["ingest 归一<br/>统一 zcs_frame"]
    ING --> GOP[("GOP 环<br/>zcs_gop_queue")]
    GOP --> RDR["录制 reader<br/>seek_live_key"]
    RDR --> CLK["时间戳归一<br/>zs_clock"]
    CLK --> PSM["PS 复用<br/>zm_ps_muxer"]
    PSM --> W["槽位写入器<br/>zs_writer"]
    W --> POOL[("槽位池<br/>FREE/WRITING/SEALED")]
  end

  subgraph PB["回放链路 (zstorage，纯 RTSP)"]
    API["RTSP DESCRIBE<br/>/playback/&lt;stream&gt;?start="] --> SRCV["VOD 源<br/>zcs_vod_source_open"]
    SRCV --> DMX["zslot demuxer<br/>数据区当 PS"]
    DMX --> FIFO[("vod_buffer")]
    FIFO --> LANE["每会话 play_lane"]
    LANE --> OUT["RTSP 出流"]
  end

  ZCS --> P
  POOL -. ".zslot 文件" .-> SRCV
```

一句话：**录像 = 拉流归一写进 GOP 环，再从环里另挂一个 reader，PS 复用后追加进槽位；回放 = 把槽位数据区当标准 PS 文件解复用，喂进 VOD 缓冲，按 RTSP 重新打包出流。**

---

## 3. 核心数据模型

### 3.1 `.zslot` 槽位文件物理布局

单文件、创建时**一次性预分配** `slot_bytes`（默认 256MB）。三段式：

```
偏移 0
┌─────────────────────────────┐
│ Zone A  槽位头（512B，占前 4KB） │  magic/state/段起止/索引计数/CRC...
├─────────────────────────────┤ 4096
│ Zone B  关键帧索引（index_bytes）  │  每项 32B：utc_ms / pts_90k / file_offset
├─────────────────────────────┤ 4096 + index_bytes
│ Zone C  PS 数据区               │  顺序追加完整 PS pack（00 00 01 BA ...）
│         （data_write_off 之前有效）│
│         （其后是预分配的空洞）     │
└─────────────────────────────┘ file_bytes
```

设计要点（详见 `src/storage/zs_slot.h` 注释）：

- **Zone C 是标准 MPEG-PS 字节流**，从任意关键帧偏移开始都能被标准解析器直接解；第三方/GB28181 直接拉这个文件不解压也能播。
- **索引只记关键帧，存的是起点偏移**。一条键帧的结束偏移由下一条推出，最后一条由 `data_write_off` 收尾——所以每条固定 32B，不存长度。
- **崩溃恢复靠扫描 Zone C 的 pack 链**（`00 00 01 BA`），丢掉末尾半帧。写路径全程追加，**不需要 fsync 也能保证"已刷盘的完整 pack 一定可读"**。
- 文件末尾是预分配空洞，所以**不能直接交给普通文件 demuxer**，回放侧有专门的 zslot demuxer（见 5.3）。

### 3.2 槽位头（`zs_slot_header`，固定 512B）

| 字段 | 作用 |
|---|---|
| `magic` / `version` | `"ZSLT"` / 1；`header_crc` 覆盖全结构，打开即校验 |
| `state` | `FREE(0)` / `WRITING(1)` / `SEALED(2)` |
| `channel_id` / `slot_seq` | 数字标签 / 槽位全局序号（即文件名里的序号） |
| `file_bytes` / `data_start_off` / `data_end_off` | 文件总大小 / Zone C 起点 / Zone C 终点 |
| `data_write_off` | 下一个 pack 的写入偏移（有效数据终点） |
| `seg_start_utc_ms` / `seg_end_utc_ms` | 首帧/末帧绝对 UTC 毫秒 |
| `keyframe_count` / `index_capacity` / `index_bytes` / `index_crc` | 索引计数/容量/字节数/校验 |
| `stream[64]` | 流标识（= `channel_key`），**槽位自描述**，回放按它检索 |

### 3.3 关键帧索引（`zs_keyframe_entry`，固定 32B）

```c
typedef struct zs_keyframe_entry {
    uint64_t utc_ms;      // 关键帧绝对时间（检索键）
    uint64_t pts_90k;     // 归一化 64 位 90kHz 时间戳（永不回绕）
    uint64_t file_offset; // 该关键帧第一个 PS pack 的绝对文件偏移
    uint32_t event_mask;  // 预留：AI 事件位图，一期恒 0
    uint32_t reserved;
} zs_keyframe_entry;
```

- `zs_slot_find(utc_ms)` 用**二分查找**返回 `<= utc_ms` 的最近关键帧，seek 定位 O(log n)。
- 默认索引区 1MB → 32640 条；按"1 秒 1 个 I 帧"约可覆盖 9 小时。
- `index_crc` 只对**有效条目范围**计算，封口/恢复时刷新。

### 3.4 槽位池（`zs_pool`）

状态机：`FREE → WRITING → SEALED → FREE`（回收复用，**文件不删除、不 unlink**）。

| 能力 | 行为 |
|---|---|
| 容量模型 | 槽位总数 = `capacity_bytes / slot_bytes`（上限 64K）；磁盘"一次预分配、循环使用"，删录像不释放磁盘 |
| 申请 `acquire` | 优先 FREE → 其次新建 → 最后回收最旧的可回收 SEALED（`ref_count==0`） |
| 归还 `release` | 有关键帧→封口 SEALED；空槽位→直接 FREE |
| 钉住 `pin/unpin` | 回放期间钉住，`ref_count>0` 的 SEALED 不会被容量/保留期回收 |
| 保留期 `expire` | 按 `seg_end_ms + retention_days` 过期回收，与容量**双控、先到者回收** |
| 启动扫描 | 扫目录读槽位头；遇到 `WRITING`（上次异常退出）→ `zs_slot_recover(seal_after=1)` 恢复并封口，**不跨进程续写** |
| 检索 `find_range_stream` | 按 `channel_key` + 时间范围返回有重叠的槽位（按 `seg_start` 升序），供查询/回放定位 |

并发：池被**录制线程**与 **webapi 查询线程**同时访问，公开入口都持 `zb_mutex`。

---

## 4. 录像链路

### 4.1 录制任务：主动拉流（不是"见流就录"）

入口 `zcs_zs_record_start(channel_key, pull_url?)`（`src/egress/recorder/egress_zs_record_task.c`）：

- 任务表以 `channel_key` 为主键去重；**幂等**：相同 URL 重复 start 直接返回，URL 变了重建代理。
- 不给 URL 时按 `rtsp://<pull_host>:<pull_port>/live/<channel_key>` 兜底拼装。
- 每个任务持有一个**拉流代理** `zcs_live_pull_proxy`，`retry_count=-1`（无限重连）、`reconnect_delay_ms=3000`、内网 RTP/TCP。
- `on_ready`（连上且已 publish）→ `zcs_zs_recorder_start(src, channel_key)` 把录制器挂到该源的 GOP 上。
- `on_error` 只记日志；**断流封口与重连由代理内部 + `publish_fini` 处理**：重连后源复用、录到新槽位。
- 删除/停止任务 = `proxy_destroy → publish_fini → 录制器封口 → 释放`，顺序固定。

> **为什么主动拉流**：zstorage 是独立存储节点，只从 ZCS 按需取流；取流失败不影响 ZCS 本体的录制逻辑，也便于按计划"谁该录才拉谁"。

### 4.2 录制器：GOP reader + 20ms tick

`zcs_zs_recorder_start`（`src/egress/recorder/egress_zs_recorder.c`）：

- `zcs_gop_reader_attach` 挂到源的 GOP 环，`seek_live_key` 追到当前直播关键帧。
- 起一个 `ZS_REC_TICK_MS=20ms` 的 poller 定时器，每 tick 最多消费 `ZS_REC_TICK_FRAMES=64` 帧（既跟得上码率，又不长时间占用 poller）。
- 用 `zcs_gop_reader_read_muxed` 按 DTS 交织读音视频帧。

### 4.3 时间戳归一化（`zs_clock`）—— 时间轴不膨胀的关键

相机原始 PTS 不能直接当索引：可能从 0 起、带随机基准、**33 位回绕（26.5 小时一圈）**、重启归零、与墙钟快慢不一。`zs_clock` 把原始 PTS 拆成两种用途：

- **帧间隔**：用 raw PTS 增量，按 33 位回绕展开（`zs_wrap_delta`）。
- **绝对时间**：首帧锚定服务器墙钟，之后 `pts_90k` 64 位单调递增 + 对应 `utc_ms`。断流/归零/倒退 → 重锚并置 `discontinuity`。

关键规则（`src/storage/zs_clock.c`）：

| 情形 | 处理 |
|---|---|
| 未锚定 | 以墙钟为基准锚定，`discontinuity=1` |
| 增量 `<=0` 或 `> gap_ms`（默认 2000ms，判断流） | 按帧长前进一步并对齐墙钟 |
| **媒体时间超前墙钟** | 本帧增量裁到 `墙钟 + resync_ms` 以内，**钳住不累积**（修正历史 bug：录得越快时长/索引越膨胀） |
| 媒体落后墙钟超过 `resync_ms`（默认 3000ms） | 向前重锚（只向前后不倒退，避免抖动） |

**音视频各持一个时钟**（`clock` / `clock_audio`）：视频/音频的 `dts_ms` 是两条彼此独立、各自从 0 起的时基，共用一个时钟会把"跨轨差"误判断流，强行推进导致录像时间轴成倍膨胀。两个时钟都首帧锚定墙钟，天然同一时基，无需跨轨偏移。

> PES 里写 33 位时间戳（PS 规范），存储索引里存 64 位归一化时间：`dts90 & ZS_PTS_MASK` 进 PES，`co.pts_90k` 进索引。

### 4.4 参数集补齐（保证回放能解）

PS 下游（GB28181/第三方）需要**每个关键帧前带参数集**才能随时从 GOP 头解起：

- H.264：关键帧 ES 里若内联 SPS/PPS 就提取；若没内联（**RTSP 拉流常见**——SPS/PPS 作为独立配置帧上报），从 GOP 队列的 `video_config`（FLV 风格 avcC）兜底提取，再 `zcs_h264_annexb_prepend_sps_pps` 前插到关键帧 AU。
- H.265：`vps/sps/pps` 同理，`zcs_h265_annexb_build_rtp_au` 组 AU。
- 非关键帧直接返回原始 ES，不引入额外拷贝。

### 4.5 PS 复用（`zm_ps_muxer`）

`src/bridge/zm_ps_muxer.c` 是 ZCS codec → libmpeg `ps_muxer` 的薄桥：

- 新增视频/音频流：`ps_muxer_add_stream`（H264/H265/H266；AAC/G711A/G711U）。
- 每帧 `ps_muxer_input(..., flags, pts_90k, dts_90k, es, len)`；关键帧带 `MPEG_FLAG_IDR_FRAME`。
- 写回调 `rec_ps_write` 把每个生成的 **PS pack** 交给 `zs_writer_push`。
- 复用器按**实际到达的码流**懒创建（推流刚开始时源还没有视频信息）；视频没到之前的早期音频丢弃。

### 4.6 槽位写入器（`zs_writer`）—— 聚合写与切槽

用法（`src/storage/zs_writer.h`）：

```
每帧开始： zs_writer_begin_frame(w, keyframe, pts_90k, utc, now)
每包回调： zs_writer_push(w, ps_bytes, len, now)   // 来自 ps muxer
定时心跳： zs_writer_tick(w, now)                  // 到 flush_ms 刷盘
结束时  ： zs_writer_close(w)                       // 刷盘 + 归还槽位(封口)
```

关键约定：

- **关键帧打标**：PS pack 写回调不知道自己属不属于关键帧，用 `begin_frame(keyframe=1)` 提前打标，**该帧第一个 pack** 才写入索引（`file_offset` = 当前写入偏移）。
- **槽位切换只在关键帧边界发生**，保证每个槽位都从 IDR 起播。
- **开头非关键帧整帧丢弃**，等第一个关键帧再开槽。
- **聚合写**：默认攒 `flush_bytes=512KB` 或 `flush_ms=1000ms` 刷一次，减少系统调用；超过整个缓冲的大包直接写，免一次拷贝。
- **切槽条件**（满足任一，且必须是关键帧）：`slot_max_ms`（默认 15 分钟）到点 / 数据区剩余 `<= seal_margin`（默认 4MB）+ 当前缓冲。
- 切槽流程：`flush → zs_pool_release(封口旧槽) → zs_pool_acquire(新槽)`。

### 4.7 封口与平台上报

- **切片封口**：写满/到时长，在关键帧处切下一槽，旧槽 `SEALED`；封口前把 `seg_end` 推进到该槽真实末帧（补最后一个 GOP 尾部，见 5.3）。
- **切槽检测**：`rec_pump` 比对 `zs_writer_slot_id` 变化，变化即上一槽已封口 → `rec_report_sealed()`。
- **上报**：`zcs_webhook_on_record_ps(stream, slot, start, end, duration, bytes, "", 2)` → 平台 `on_record_ps` 写 `zws_cloud_record`（按 `(node_id, slot)` 幂等）。运行期切槽和停止收尾各触发一次；末段单独补发。
- **保留期回收**：录制 tick 里顺带每分钟最多一次 `zs_pool_expire`。

### 4.8 崩溃恢复（断电/异常退出）

- 启动时 `zs_pool_open` 扫描目录，读每个槽位头。
- `state==WRITING` 说明上次异常退出：
  - `zs_scan_ps_end` 从 Zone C 起点**顺序扫描 PS pack 链**，遇到脏数据向后找下一个 `00 00 01 BA` 重新同步，得到最后一个**完整** pack 的结束偏移；
  - `data_write_off` 截断到该偏移，**丢掉末尾半帧**；
  - `zs_index_rebuild` 按数据区终点裁剪索引（丢弃指向半帧的关键帧），刷新 `index_crc`；
  - 置 `SEALED`，**不再跨进程续写**（避免跨进程时间线错乱）。
- 幂等，可对已封口槽位调用。

---

## 5. 回放链路

### 5.1 回放入口：纯 RTSP

平台只下发一个 RTSP 地址，播放器（zplayer）直接打开即可，**不经过 HTTP 控制面**：

```
rtsp://<host>:<rtsp_port>/playback/<stream>?start=<段内相对毫秒>
```

- app 名取 `[record] playback_app`（默认 `playback`）。
- `stream` 末尾连续数字即槽位号（`42` / `ps_42` / `<channel>_42`；数字前须为开头或 `_`），
  DESCRIBE 时由 `zcs_server_slot_path_resolver` 映射为 `.zslot` 绝对路径并打开。
- `start` 可省略（段首起播）；也可用 RTSP `Range: npt=` 显式定位。首 PLAY 优先级：
  客户端 `npt>0` > URL `?start=` > 兼容字段 `vod_initial_seek_ms`。
- 每个 RTSP 会话各自打开**独立 play lane**（reader + fifo + 偏移），多客户端可看不同位置，
  互不干扰；会话 TEARDOWN 后 lane 关闭，源在 `reader_count` 归零、经 none_reader 延时回收。

HTTP 回放接口仅为**兼容**保留（`start` 只登记起始偏移，不做运行中 seek）：

| 接口 | 入参 | 出参 |
|---|---|---|
| `/index/api/zstorage/playback/start` | `slot=<id>` `[channel=]` `[start=<ms>]` `[app=]` `[stream=]` | `app / stream / slot / start / duration` |
| `/index/api/zstorage/playback/stop` | `app=` `stream=` | — |

- 若仍调用 `playback/start`，它只登记 `vod_initial_seek_ms` 并预先打开源（幂等，DESCRIBE 会复用）；
  `start` 是**段内相对毫秒**（相对该槽位首关键帧）。
- `playback/stop` 不再即时释放：读者/lane 仍在时**延后**到空闲回收，避免拖动期 UAF（见 5.2）。
- `app` 默认 `playback`；`stream` 缺省按 `channel_slot` 或 `ps_<slot>` 生成。

### 5.2 VOD 源打开与并发幂等（重要竞态修复）

无论经 RTSP DESCRIBE 还是兼容的 `playback/start`，打开本质都是
`zcs_vod_source_open_vhost(vhost, app, stream, slot_path, poller)`（`src/vod/io/source.c`）：

1. 注册/复用 `(vhost, app, stream)` 媒体源节点；
2. 建 VOD reader（demux + 灌 `vod_buffer`）；
3. `publisher_ctx = reader`，绑定 poller，广播 `ORIGIN_MP4_VOD` 事件。

**幂等 + 串行化**很关键：HTTP `playback/start`、RTSP `DESCRIBE`、RTMP play 可能**同时**打开同一流。若不串行：

- 两个线程各建一个 reader 共用同一个 `vod_buffer`，第二个覆盖 `publisher_ctx`，前一个成孤儿 → 源销毁后仍回泵已释放缓冲；
- 两路都失败各自注销同一节点 → **double free（进程 0xc0000005）**。

`zcs_media_source_vod_begin_open` 在**同一把注册表锁**内原子完成"查找/建节点 + 是否已有 reader + 是否别人正在打开"三个判断：

| 返回 | 含义 |
|---|---|
| `ZCS_VOD_OPEN_OK` | 本线程拿到打开权，负责收尾（置 `vod_opening`） |
| `ZCS_VOD_OPEN_HAS_READER` | 已开好，直接复用 |
| `ZCS_VOD_OPEN_BUSY` | 别人正在打开，等 2ms 重试，最多 `ZCS_VOD_OPEN_WAIT_MS=2000ms` 后如实报失败 |

打开失败只走 `zcs_media_source_unregister_vod_opened`（清标志 + 注销在同一把锁内），保证只 free 一次。

**停止/回收的引用守卫（拖动崩溃根因）**：回放期间存在 `reader_count`（各会话 play lane 的
reader）与 `vod_play_lane_ref`（lane 持有的 publisher 引用）。旧逻辑里控制面 `playback/stop`
会立即 `reader_close + publish_fini + unregister_vod`，而拖动时旧 RTSP 会话尚未 teardown、
buffer 仍在被泵，于是命中销毁期 UAF（`0xc0000005`）。现在两道守卫：

- `zcs_vod_source_stop`：`reader_count>0 || vod_play_lane_ref>0` 时**直接返回、延后回收**；
- `zcs_media_source_unregister_vod`：同样条件下不 `destroy buffer`、不 `free` 节点。

唯一的真正回收点是 none_reader：读者归零 → `schedule_none_reader_check`（默认 20s）→
`on_none_reader_fire` 复查 `reader_count==0` → `zcs_vod_source_stop`。lane 在关闭时先
`vod_lane_pub_release` 再关自己的 reader，因此「`reader_count==0` 时 `vod_play_lane_ref` 必为 0」，
回收不会再被 lane 卡住。

### 5.3 zslot demuxer —— 把槽位数据区当 PS 文件读（`src/media/container/zslot/zslot_demuxer.c`）

槽位不是连续 PS（前面有头/索引，后面有空洞），不能直接给普通文件 demuxer。zslot demuxer 注册为 `ZCS_CONTAINER_ZSLOT`，按扩展名 `.zslot` 选择，实现了标准容器 demuxer vtable：

| 操作 | 行为 |
|---|---|
| `open` | 解析槽位头，快照 `data_start` / `data_write_off`（`data_end`），取首/末关键帧时间，建 `mpegps_demuxer` |
| `probe codecs` | `file_reader` open 后立刻要 codec：用一次性 demuxer 读前几块拿到视频/音频 codec，随后销毁重建（正式回放不丢帧） |
| `pump` | 每次读 `192KB` 数据区喂给 PS demuxer，有帧回调自然产出 |
| `seek` | `zs_slot_find(<= target)` 定位最近关键帧，读指针挪到该 pack；**入参/出参都是段内相对毫秒** |
| `duration` | 槽位头 `seg_end`（真实末帧，含最后 GOP 尾部）− 首关键帧 UTC |
| 输出 | 统一成 `ZCS_CONTAINER_PKT_MP4_SAMPLE`（与 MP4/MKV/FLV 同一条 VOD 路径），`pts/dts` 为**段内相对毫秒** |

**段尾与查询连续性**：切槽发生在关键帧，上一槽最后一个 GOP 的尾部（关键帧之后到切槽前的非关键帧）已写入数据区。封口时 `zs_writer` 用真实末帧时间推进槽头 `seg_end`（`zs_slot_set_segment_end`），因此相邻段 `[start, end]` 连续（间隙约一帧），`record/query` 不会漏掉这段尾巴。异常恢复的槽位拿不到非关键帧时间戳，`seg_end` 会退回到最后关键帧，属可接受退化。

**时间戳域换算（又一个关键修复）**：

- PS 帧时间戳是 33 位 90kHz（解出后 `/90` 得毫秒），与索引里的 **64 位 UTC** 不是同一刻度。
- 直接相减会得到负数并全部钳成 0 → 每帧 dts=0、RTP 时间戳恒定、**播放不前进**。
- 做法：`zs_utc_to_ts_domain` 先把首关键帧 UTC 换算到 33 位时间戳域，`zs_demux_rel_ms` 再做**回绕感知**（`ZS_TS_WRAP_MS = 2^33/90k` 周期）的减法，得到段内相对毫秒。

### 5.4 VOD 缓冲 + play lane + RTSP 出流

```
zslot demuxer ──on_packet──▶ vod_buffer（环形，写满背压）
                                   │
                         vod_buffer_reader（独立读游标）
                                   │
                         zcs_vod_play_lane（reader + fifo + seek + 追帧）
                                   │
                         RTSP 会话 / egress → RTP 出流
```

- `vod_buffer` 是**环形 FIFO**：写端 demux 填，读端 lane 消费，高水位背压（`VOD_LANE_FIFO_HW=128`）。写满窗口时**不淘汰 reader 当前的 `read_seq`**（历史 bug：误清导致画面卡死）。
- `play_lane`（`src/vod/play/play_lane.c`）封装 reader + FIFO 读者，`demux_fill` 按 lag 目标（48）预灌；`seek_ms` 会同时对齐 FIFO 读者到最近视频关键帧。
- 出流走既有 egress：RTSP 会话从 lane/buffer 取 muxed ES，经 `rtp_muxer` 打包发出（详见 `docs/stream-pipeline.md` 4.6/4.7）。

### 5.5 拖动/定位

回放**不做**跨会话共享 publisher 的运行中 seek（那是控制面线程改媒体面，不安全）。
定位走会话自己的 play lane：

- **同会话 seek**：拖动后播放器对同一 RTSP 会话重发 `PLAY` 并带 `Range: npt=<ms>`，
  `handle_play` 的 `is_replay` 分支对**该会话的 lane** seek 到最近关键帧，再重灌 fifo。
  seek 在会话自己的 poller 上执行，和其它会话互不影响。
- **重连定位**：播放器也可 TEARDOWN 后带新 `?start=` 重新打开 URL，新建会话/新 lane。
- 两个方式都不需要 `playback/stop` + `playback/start`（HTTP 回放接口仅为兼容保留）。
- 段内定位仍用 `zs_slot_find` 的关键帧索引（入参/出参都是段内相对毫秒）。

> 若一段录像跨多个槽位，平台先 `record/query` 得到命中有序槽位，再按槽位号逐个给出
> RTSP URL（`/playback/<channel>_<slot>?start=<ms>`）。

### 5.6 播放通道销毁的线程安全

- `mp4_tick`/泵送跑在 **poller 线程**，`zn_timer_stop` 只保证不再重挂，**不等待在途回调**。
- 跨线程直接释放 reader/fifo → 回调对已释放内存加锁 → `ntdll c0000005 / feeefeee` 崩溃。
- 因此 `zcs_vod_play_lane_close` 把销毁**投递回 poller 线程**（`zn_poller_async`）执行，同线程串行，回调不可能与销毁并发；file reader 关闭时加 `closing` 标志并在 poller 上做一次同步闸门。

---

## 6. PS 直推接入路径（RTP-PS / GB28181）

`src/protocol/rtp/ps_server.c` 是另一条**入站**通道（不是 zstorage 录制用的路径，但共用下游）：

- `openRtpServer` 建 UDP / TCP-PASSIVE（监听）/ TCP-ACTIVE（主动连）三种接收模式；`make_key` 按 `vhost/app/stream` 归一化。
- TCP 按 **RFC4571**（16 位 BE 长度 + RTP）累积切帧，长度非法即清空重同步。
- 按 `payload type` / `SSRC` 精确过滤杂包。
- RTP 载荷解码 → `zcs_mpegps_demuxer_feed` → PS demuxer → 统一 `zcs_frame` → `zcs_live_ingest_input_frame` → GOP 环。
- **首个视频关键帧到达才真正 publish**（之前帧不可解码，订阅者接入会拿到坏数据）；此刻决定是否录制。

> 进 GOP 环之后的录制/播放与录像链路完全一样：同一个 `zcs_zs_recorder_start(src, key)` 也能挂到这类源上。

---

## 7. 配置（`conf/config.ini` → `[storage]`）

| 键 | 默认 | 说明 |
|---|---|---|
| `enable` | 0 | 是否启用云存储写入 |
| `dir` | `./www/zstorage` | 槽位目录（建议独立盘） |
| `capacity_gb` | 2048 | 存储池总容量 |
| `retention_days` | 7 | 保留天数（与容量双控，先到者回收） |
| `slot_size_mb` | 256 | 单槽文件大小；槽位总数 = capacity/slot_size |
| `index_kb` | 1024 | 关键帧索引区（约 32640 条） |
| `free_watermark_pct` | 5 | 空闲槽位低于该百分比提前回收最旧录像 |
| `flush_kb` | 512 | 聚合写阈值 |
| `flush_ms` | 1000 | 最大刷盘延迟（低码率通道兜底） |
| `slot_max_second` | 900 | 单槽位最长时长（15 分钟），到点关键帧切槽 |
| `seal_margin_mb` | 4 | 数据区剩余低于该值提前封口 |
| `pull_host` / `pull_port` | 127.0.0.1 / 554 | 兜底拉流地址主机/端口 |

`zcs_storage_config` 定义见 `include/zcs/ops/config/config.h`；`storage/zs_config.c` 负责单位换算与默认值兜底（0/负值按默认）。

---

## 8. HTTP API 速查

| 接口 | 说明 |
|---|---|
| `/index/api/zstorage/record/start` | `channel=<key>` `[url=<rtsp>]`，创建/复用录制任务 |
| `/index/api/zstorage/record/stop` | `channel=<key>`，停代理、封口、释放 |
| `/index/api/zstorage/record/list` | 录制任务列表（channel/url/recording/online/startedMs） |
| `/index/api/zstorage/record/query` | `[channel=]` `start=<ms>` `end=<ms>`，返回命中有序槽位段 |
| `/index/api/zstorage/record/delete` | `slots=1,2,3`（CSV），按槽位删除（仅 SEALED 且未钉住） |
| `/index/api/zstorage/node/status` | 容量/已用/槽位/空闲/活跃任务 |
| 回放入口（纯 RTSP） | `rtsp://<host>:<rtsp_port>/playback/<stream>?start=<ms>`，stream 末尾数字=槽位号 |
| `/index/api/zstorage/playback/start` | 兼容：`slot=<id>` `[channel=]` `[start=<ms>]`，返回 `app/stream/duration` |
| `/index/api/zstorage/playback/stop` | 兼容：`app=` `stream=`（读者在用时延后回收） |

---

## 9. 已知限制与注意事项

1. **AAC 描述子**：音频裸帧直入 PSM，AAC 在 PS 里缺 MPEG-4 `es_info` 描述子，ffmpeg 解码会报 channel element 告警（视频不受影响）；要支持需给 `ps_muxer_add_stream` 传 `AudioSpecificConfig`。
2. **一个槽位只对应一路流**；同一流名重连会另开新槽位，时间上连续。
3. **删除不释放磁盘**：槽位回收即复用，容量由池按 `capacity_gb` + `retention_days` 双控。
4. **回放只走 RTSP**，平台只下发一个 RTSP URL；拖动用会话 `Range: npt=` 或带新 `?start=` 重连；跨槽位回放先 `record/query` 再按槽位逐个给 URL。
5. **槽位头 CRC 校验失败**的槽位会被跳过、不删除（保护用户数据），需人工排查。
6. **写盘在 poller 同步**（面向录制器），落盘错误由 `zs_writer_push` 反馈并 `stalled`（丢弃到下一个关键帧再切槽）——评审红线：录制路径禁止阻塞调用。

---

## 10. 代码索引

| 事项 | 位置 |
|---|---|
| 槽位格式/头/索引/恢复/append/seal | `src/storage/zs_slot.c` · `src/storage/zs_slot.h` |
| 槽位池（容量/保留/回收/pin/检索） | `src/storage/zs_pool.c` · `src/storage/zs_pool.h` |
| 时间戳归一化（33 位回绕/墙钟锚定/双时钟） | `src/storage/zs_clock.c` · `zs_clock.h` |
| 单通道写入器（聚合写/切槽/关键帧打标） | `src/storage/zs_writer.c` · `zs_writer.h` |
| 槽位导出 PS / 时间换算 | `src/storage/zs_playback.c` · `zs_playback.h` |
| 配置桥 `[storage]` | `src/storage/zs_config.c` · `zs_config.h` |
| 录制器（GOP→PS→槽位、封口上报） | `src/egress/recorder/egress_zs_recorder.c` |
| 录制任务（主动拉流/任务表/查询/删除） | `src/egress/recorder/egress_zs_record_task.c` |
| PS 复用桥（codec→libmpeg ps_muxer） | `src/bridge/zm_ps_muxer.c` |
| zslot 容器 demuxer（数据区当 PS、时间戳域换算） | `src/media/container/zslot/zslot_demuxer.c` |
| MPEG-PS 解复用 | `src/media/container/mpegps/mpegps_demuxer.c` |
| VOD 源打开/幂等/停止引用守卫/seek | `src/vod/io/source.c` |
| 回放 app 与槽位路径解析器（组合根注册） | `src/ops/server/zcs_server.c` (`zcs_server_slot_path_resolver`) · `[record] playback_app` |
| VOD reader / file_reader | `src/vod/io/reader.c` · `src/vod/io/file_reader.c` |
| VOD play lane（缓冲/seek/追帧/销毁回投 poller） | `src/vod/play/play_lane.c` |
| 回放控制面 API | `src/ops/api/webapi/webapi_zs_playback.c` |
| 录制/查询 API | `src/ops/api/webapi/webapi_zs_record.c` |
| RTP-PS 直推（GB28181） | `src/protocol/rtp/ps_server.c` |
| 封口上报 webhook | `src/ops/api/webhook/webhook_client.c` (`zcs_webhook_on_record_ps`) |
| 媒体源/注册表/打开权 | `src/core/stream/hub.c` · `include/zcs/core/stream/hub.h` |
