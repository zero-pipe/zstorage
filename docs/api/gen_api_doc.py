#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
生成 zcs_server 对外接口文档：
  - index.html                     自包含静态文档（侧边栏 + 详情），风格对齐 zero-web-server/docs/api
  - zcs_server-api.postman_collection.json  Postman v2.1 集合，可直接导入
运行： python docs/api/gen_api_doc.py
"""
import json
import os
from html import escape

OUT_DIR = os.path.dirname(os.path.abspath(__file__))

COMMON_RESP_FIELDS = [
    ("code", "int", "0 成功；-1 通用错误；-100 鉴权失败；-300 参数错误；-500 未找到"),
    ("msg", "string", "提示信息（成功一般为 success）"),
    ("data", "any", "业务数据，随接口不同；可能为 null/数组/对象"),
]


def p(name, desc, example="", required=False, loc="Query 参数"):
    return {"name": name, "desc": desc, "example": example, "required": required, "loc": loc}


GROUPS = [
    {
        "title": "快速开始 / 通用约定",
        "items": [
            {
                "name": "鉴权与 baseUrl",
                "method": "GET",
                "path": "/index/api/system/health",
                "desc": "所有 /index/api/* 接口默认 baseUrl = http://<host>:<http_port>（默认 8180）。"
                        "除 health 外都需要 secret 校验：配置 [api] secret 非空时需带 ?secret=<secret>；"
                        "secret 为空时只接受本机连接。health 不要求 secret（便于探活）。"
                        "所有接口均为 GET + Query 参数，返回统一 JSON：{\"code\":..,\"msg\":..,\"data\":..}。",
                "params": [],
                "response": '{"code":0,"data":{"status":"ok","version":"0.5.0","uptimeSec":1234,'
                            '"MediaSource":3,"totalReaderCount":5,"totalFrameRingPending":0,'
                            '"maxFrameRingLag":0,"totalDroppedFrames":0,"rssBytes":53687091,'
                            '"openFds":42,"bufPool":{"enabled":true,"hit":100,"miss":5,'
                            '"oversize":0,"cached":2,"dropped":0,"hitRate":95.24}}}',
                "source": "src/ops/api/webapi/webapi_stats.c",
            },
        ],
    },
    {
        "title": "ZStorage · 录制任务",
        "items": [
            {
                "name": "启动录制任务",
                "method": "GET",
                "path": "/index/api/zcs_server/record/start",
                "desc": "为通道创建录制任务：从 url 拉流并写入 PS 槽位。不给 url 时默认拉本机/媒体服务器的 "
                        "rtsp://<[storage]pull_host>:<pull_port>/live/<channel>（适合 SDK 推到 zms 后从此拉流）。"
                        "重复调用：url 未变则幂等返回成功；url 变化会重建拉流。",
                "params": [
                    p("channel", "通道键（录制任务唯一标识，也是默认拉流流名）", "ch01", True),
                    p("url", "可选。拉流地址：rtsp:// / rtmp:// / http(s)://...flv / ...m3u8", "rtsp://zms:554/live/ch01"),
                ],
                "response": '{"code":0,"msg":"success","data":null}',
                "source": "src/ops/api/webapi/webapi_zcs_record.c",
            },
            {
                "name": "停止录制任务",
                "method": "GET",
                "path": "/index/api/zcs_server/record/stop",
                "desc": "停止并移除通道录制任务；触发当前槽位封口。",
                "params": [p("channel", "通道键", "ch01", True)],
                "response": '{"code":0,"msg":"success","data":null}',
                "source": "src/ops/api/webapi/webapi_zcs_record.c",
            },
            {
                "name": "录制任务列表",
                "method": "GET",
                "path": "/index/api/zcs_server/record/list",
                "desc": "列出当前所有录制任务及其状态。",
                "params": [],
                "response": '{"code":0,"msg":"success","data":{"total":1,"items":['
                            '{"channel":"ch01","url":"rtsp://127.0.0.1:554/live/ch01",'
                            '"recording":1,"online":1,"startedMs":1700000000000}]}}',
                "source": "src/ops/api/webapi/webapi_zcs_record.c",
            },
            {
                "name": "查询录像片段",
                "method": "GET",
                "path": "/index/api/zcs_server/record/query",
                "desc": "按时间范围查询命中的槽位片段（时间为 UTC 毫秒）。返回按时间有序的片段列表，"
                        "每条含 slot（槽位号）、段内起止 start/end（UTC ms）、字节数 size。",
                "params": [
                    p("channel", "可选。仅查该通道；缺省查全部", "ch01"),
                    p("start", "起始 UTC 毫秒（缺省 0）", "1700000000000"),
                    p("end", "结束 UTC 毫秒（必填）", "1700000060000", True),
                ],
                "response": '{"code":0,"msg":"success","data":{"total":2,"segments":['
                            '{"channel":"ch01","slot":12,"start":1700000000000,'
                            '"end":1700000060000,"size":314572800}]}}',
                "source": "src/ops/api/webapi/webapi_zcs_record.c",
            },
            {
                "name": "删除录像槽位",
                "method": "GET",
                "path": "/index/api/zcs_server/record/delete",
                "desc": "按槽位号删除录像（仅 SEALED 且未被钉住的槽位会真正删除）。",
                "params": [p("slots", "槽位号 CSV，如 1,2,3", "12,13", True)],
                "response": '{"code":0,"msg":"success","data":{"deleted":2,"requested":2}}',
                "source": "src/ops/api/webapi/webapi_zcs_record.c",
            },
        ],
    },
    {
        "title": "ZStorage · 节点与回放",
        "items": [
            {
                "name": "节点状态",
                "method": "GET",
                "path": "/index/api/zcs_server/node/status",
                "desc": "云存储容量与任务概况，供平台调度/均衡。",
                "params": [],
                "response": '{"code":0,"msg":"success","data":{"slots":128,"freeSlots":96,'
                            '"usedGb":8,"capacityGb":32,"recordingTasks":2}}',
                "source": "src/ops/api/webapi/webapi_zcs_record.c",
            },
            {
                "name": "回放开始（兼容接口）",
                "method": "GET",
                "path": "/index/api/zcs_server/playback/start",
                "desc": "兼容保留。定位槽位并登记起始偏移；实际回放请直接用 RTSP/HTTP-FLV 地址。"
                        "回放为纯 RTSP/FLV，本接口不再负责打开运行中的流。",
                "params": [
                    p("slot", "槽位号", "12", True),
                    p("channel", "可选。给定则 stream 缺省为 <channel>_<slot>", "ch01"),
                    p("start", "段内相对毫秒（相对该槽位首关键帧）", "5000"),
                    p("app", "可选。回放 app，默认 playback", "playback"),
                    p("stream", "可选。流名；缺省按 channel_slot 或 ps_<slot> 生成", "ch01_12"),
                ],
                "response": '{"code":0,"msg":"success","data":{"app":"playback",'
                            '"stream":"ch01_12","slot":12,"start":5000,"duration":60000}}',
                "source": "src/ops/api/webapi/webapi_zcs_playback.c",
            },
            {
                "name": "回放停止（兼容接口）",
                "method": "GET",
                "path": "/index/api/zcs_server/playback/stop",
                "desc": "兼容保留。请求停止回放源；若仍有读者/lane 在使用则延后到空闲回收。",
                "params": [
                    p("app", "可选。回放 app，默认 playback", "playback"),
                    p("stream", "流名", "ch01_12", True),
                ],
                "response": '{"code":0,"msg":"success","data":null}',
                "source": "src/ops/api/webapi/webapi_zcs_playback.c",
            },
            {
                "name": "录像文件下载",
                "method": "GET",
                "path": "/index/api/record/download",
                "desc": "下载录制生成的 MP4 文件（仅允许 www/record 或 www 根目录内）。"
                        "该接口直接返回文件字节流（Content-Disposition: attachment），不是 JSON。",
                "params": [
                    p("file_path", "文件路径（须在录制根目录下）", "./www/record/ch01/2026-11-29/120000.mp4", True),
                    p("secret", "WebAPI 密钥（若配置）", "YOUR_SECRET", True),
                ],
                "response": '<二进制文件流，Content-Type 依文件而定，Content-Disposition: attachment>',
                "source": "src/ops/api/webapi/webapi_http_handler.c",
            },
        ],
    },
    {
        "title": "媒体出流（非 REST，供播放客户端）",
        "items": [
            {
                "name": "RTSP 录像回放",
                "method": "GET",
                "path": "rtsp://{host}:8654/playback/{stream}?start={start_ms}",
                "desc": "录像回放主通道（纯 RTSP，已稳定）。stream 末尾数字=槽位号（如 ch01_12）。"
                        "start 为段内相对毫秒；倍速用 RTSP PLAY 的 Scale 头（0<Scale<=16，负值不支持）；"
                        "拖动用同会话 Range: npt= 或带新 start 重连。",
                "params": [
                    p("stream", "回放流名，末尾数字为槽位号", "ch01_12", True),
                    p("start", "段内相对毫秒（URL 查询参数）", "5000"),
                ],
                "response": "(RTSP 会话：DESCRIBE/SETUP/PLAY 出 RTP 流)",
                "source": "src/session/rtsp/session_play.c",
            },
            {
                "name": "HTTP-FLV 录像回放",
                "method": "GET",
                "path": "http://{host}:8180/playback/{stream}.flv?start={start_ms}&end={end_ms}",
                "desc": "网页/App 回放（HTTP-FLV）。start/end 为段内相对毫秒；到 end 后发送剩余并关闭连接。"
                        "适合“查某时刻 T，播 T-10s ~ T+10s”的片段回放。",
                "params": [
                    p("stream", "回放流名，末尾数字为槽位号（不含 .flv）", "ch01_12", True),
                    p("start", "起始（段内相对毫秒）", "5000"),
                    p("end", "结束（段内相对毫秒；缺省片尾）", "25000"),
                ],
                "response": "(video/x-flv 字节流，Connection: close；响应头含 X-Vod-Duration-Ms)",
                "source": "src/session/http/flv_vod.c",
            },
            {
                "name": "WS-FLV 录像回放",
                "method": "GET",
                "path": "ws://{host}:8180/playback/{stream}.flv?start={start_ms}&end={end_ms}",
                "desc": "与 HTTP-FLV 同一份 FLV 字节流，升级为 WebSocket 后以二进制帧推送。"
                        "请求需带 Upgrade: websocket 与 Sec-WebSocket-Key；flv.js 可直接用 ws:// 地址。",
                "params": [
                    p("stream", "回放流名，末尾数字为槽位号（不含 .flv）", "ch01_12", True),
                    p("start", "起始（段内相对毫秒）", "5000"),
                    p("end", "结束（段内相对毫秒；缺省片尾）", "25000"),
                ],
                "response": "(101 Switching Protocols，随后 WS 二进制帧 = FLV 字节流)",
                "source": "src/session/http/flv_vod.c",
            },
        ],
    },
    {
        "title": "媒体源（ZLM 兼容）",
        "items": [
            {
                "name": "媒体列表",
                "method": "GET",
                "path": "/index/api/media/list",
                "desc": "列出当前媒体源（可按 schema/vhost/app/stream 过滤）。",
                "params": [
                    p("schema", "可选 rtsp/rtmp 等", "rtsp"),
                    p("vhost", "可选 vhost", "__defaultVhost__"),
                    p("app", "可选 app", "live"),
                    p("stream", "可选流名", "ch01"),
                ],
                "response": '{"code":0,"data":[ ... 媒体源对象（ZLM 兼容字段） ... ]}',
                "source": "src/ops/api/webapi/webapi.c",
            },
            {
                "name": "媒体详情",
                "method": "GET",
                "path": "/index/api/media/info",
                "desc": "查询单个媒体源详情；不存在返回 -500。",
                "params": [
                    p("schema", "协议", "rtsp", True),
                    p("vhost", "vhost", "__defaultVhost__"),
                    p("app", "app", "live", True),
                    p("stream", "流名", "ch01", True),
                ],
                "response": '{"code":0,"data":{ ... 媒体源详情 ... }}',
                "source": "src/ops/api/webapi/webapi.c",
            },
            {
                "name": "流是否在线",
                "method": "GET",
                "path": "/index/api/media/online",
                "desc": "判断指定媒体源是否在线。",
                "params": [
                    p("schema", "协议", "rtsp", True),
                    p("vhost", "vhost", "__defaultVhost__"),
                    p("app", "app", "live", True),
                    p("stream", "流名", "ch01", True),
                ],
                "response": '{"code":0,"online":true}',
                "source": "src/ops/api/webapi/webapi.c",
            },
            {
                "name": "关闭流",
                "method": "GET",
                "path": "/index/api/media/close",
                "desc": "关闭指定媒体源；force=1 强制。",
                "params": [
                    p("schema", "可选，默认 rtmp", "rtsp"),
                    p("vhost", "vhost", "__defaultVhost__"),
                    p("app", "app", "live", True),
                    p("stream", "流名", "ch01", True),
                    p("force", "1=强制关闭", "0"),
                ],
                "response": '{"code":0,"msg":"success","data":{"result":0}}',
                "source": "src/ops/api/webapi/webapi.c",
            },
            {
                "name": "关闭全部流",
                "method": "GET",
                "path": "/index/api/media/close_all",
                "desc": "关闭全部媒体源。",
                "params": [],
                "response": '{"code":0,"count_hit":3,"count_closed":3}',
                "source": "src/ops/api/webapi/webapi.c",
            },
        ],
    },
    {
        "title": "拉流代理（ZLM 兼容）",
        "items": [
            {
                "name": "添加拉流代理",
                "method": "GET",
                "path": "/index/api/proxy/add",
                "desc": "把远端 RTSP/RTMP/HTTP-FLV/HLS 拉进本地媒体源。",
                "params": [
                    p("url", "拉流地址", "rtsp://camera/stream", True),
                    p("app", "本地 app，默认 live", "live"),
                    p("stream", "本地流名；auto 时按 URL 推导", "auto"),
                    p("vhost", "vhost", "__defaultVhost__"),
                    p("proxy_prefix", "可选，流名前缀", ""),
                    p("rtp_transport", "可选，RTSP 传输 TCP/UDP", "tcp"),
                ],
                "response": '{"code":0,"data":{"key":"__defaultVhost__/live/ch01","app":"live","stream":"ch01"}}',
                "source": "src/ops/api/webapi/webapi_proxy.c",
            },
            {
                "name": "删除拉流代理",
                "method": "GET",
                "path": "/index/api/proxy/del",
                "desc": "按 key 删除拉流代理。",
                "params": [p("key", "代理 key（vhost/app/stream）", "__defaultVhost__/live/ch01", True)],
                "response": '{"code":0,"data":{"flag":true}}',
                "source": "src/ops/api/webapi/webapi_proxy.c",
            },
            {
                "name": "拉流代理列表",
                "method": "GET",
                "path": "/index/api/proxy/list",
                "desc": "列出全部拉流代理 key。",
                "params": [],
                "response": '{"code":0,"data":["__defaultVhost__/live/ch01"]}',
                "source": "src/ops/api/webapi/webapi_proxy.c",
            },
        ],
    },
    {
        "title": "GB28181 RTP（ZLM 兼容）",
        "items": [
            {
                "name": "打开 RTP 收流端口",
                "method": "GET",
                "path": "/index/api/rtp/open",
                "desc": "为 GB28181 PS/RTP 收流打开本地端口（port=0 由系统分配）。",
                "params": [
                    p("app", "app，默认 live", "live"),
                    p("stream", "流名（或 stream_id）", "34020000001320000001", True),
                    p("vhost", "vhost", "__defaultVhost__"),
                    p("port", "本地端口，0=自动", "0"),
                    p("pt", "payload type，默认 PS=96", "96"),
                    p("ssrc", "ssrc（可选）", ""),
                    p("tcp_mode", "0=UDP 1=TCP（可选）", "0"),
                ],
                "response": '{"code":0,"data":{"key":"__defaultVhost__/live/3402...","app":"live",'
                            '"stream":"34020000001320000001","port":30000,"pt":96}}',
                "source": "src/ops/api/webapi/webapi_rtp.c",
            },
            {
                "name": "RTP 连接（主动推/转）",
                "method": "GET",
                "path": "/index/api/rtp/connect",
                "desc": "把指定流以 RTP 发往目标地址。",
                "params": [
                    p("app", "app，默认 live", "live"),
                    p("stream", "流名", "ch01", True),
                    p("dst_url", "目标地址", "192.168.1.10", True),
                    p("dst_port", "目标端口", "30000", True),
                ],
                "response": '{"code":0,"msg":"success"}',
                "source": "src/ops/api/webapi/webapi_rtp.c",
            },
            {
                "name": "关闭 RTP",
                "method": "GET",
                "path": "/index/api/rtp/close",
                "desc": "按 key 或 app+stream 关闭 RTP 收流端口。",
                "params": [
                    p("key", "端口 key（可选）", "__defaultVhost__/live/3402..."),
                    p("app", "app（可选）", "live"),
                    p("stream", "流名（可选）", "34020000001320000001"),
                ],
                "response": '{"code":0,"data":{"flag":true}}',
                "source": "src/ops/api/webapi/webapi_rtp.c",
            },
            {
                "name": "RTP 列表",
                "method": "GET",
                "path": "/index/api/rtp/list",
                "desc": "列出当前 RTP 收流端口。",
                "params": [],
                "response": '{"code":0,"data":[ ... ]}',
                "source": "src/ops/api/webapi/webapi_rtp.c",
            },
        ],
    },
    {
        "title": "MP4 录像 / 点播（ZLM 兼容）",
        "items": [
            {
                "name": "加载 MP4 点播",
                "method": "GET",
                "path": "/index/api/record/load",
                "desc": "把磁盘 MP4 注册为点播源，供 RTSP/FLV 播放。",
                "params": [
                    p("stream", "点播流名", "movie", True),
                    p("file_path", "MP4 路径（须在录制根目录/wwww 下）", "./www/record/movie.mp4", True),
                    p("app", "app，默认 mp4_record", "mp4_record"),
                    p("vhost", "vhost", "__defaultVhost__"),
                ],
                "response": '{"code":0,"msg":"success","data":null}',
                "source": "src/ops/api/webapi/webapi_record.c",
            },
            {
                "name": "点播 seek",
                "method": "GET",
                "path": "/index/api/record/seek",
                "desc": "对已打开的点播源 seek 到指定毫秒，返回实际落点。",
                "params": [
                    p("schema", "可选，默认 rtmp", "rtsp"),
                    p("stream", "点播流名", "movie", True),
                    p("stamp", "目标毫秒", "12000", True),
                    p("app", "app，默认 mp4_record", "mp4_record"),
                    p("vhost", "vhost", "__defaultVhost__"),
                ],
                "response": '{"code":0,"msg":"success","data":12000}',
                "source": "src/ops/api/webapi/webapi_record.c",
            },
            {
                "name": "点播倍速（兼容）",
                "method": "GET",
                "path": "/index/api/record/speed",
                "desc": "兼容占位：当前直接返回成功、不改变倍速（倍速请用 RTSP PLAY 的 Scale 头）。",
                "params": [p("speed", "倍速（占位）", "2.0")],
                "response": '{"code":0,"msg":"success","data":null}',
                "source": "src/ops/api/webapi/webapi_record.c",
            },
            {
                "name": "删除录制文件",
                "method": "GET",
                "path": "/index/api/record/delete",
                "desc": "删除录制根目录内的文件。",
                "params": [p("file_path", "文件路径", "./www/record/x.mp4", True)],
                "response": '{"code":0,"msg":"success","data":null}',
                "source": "src/ops/api/webapi/webapi_record.c",
            },
        ],
    },
    {
        "title": "系统（ZLM 兼容）",
        "items": [
            {
                "name": "版本",
                "method": "GET",
                "path": "/index/api/system/version",
                "desc": "返回服务版本。",
                "params": [],
                "response": '{"code":0,"data":{"version":"0.5.0"}}',
                "source": "src/ops/api/webapi/webapi.c",
            },
            {
                "name": "接口列表",
                "method": "GET",
                "path": "/index/api/system/api_list",
                "desc": "返回本服务支持的接口路径列表。",
                "params": [],
                "response": '{"code":0,"data":["/index/api/system/version", "..."]}',
                "source": "src/ops/api/webapi/webapi.c",
            },
            {
                "name": "服务配置",
                "method": "GET",
                "path": "/index/api/system/config",
                "desc": "返回精简配置项。",
                "params": [],
                "response": '{"code":0,"data":[["general.mediaServerId","zcs"],["protocol.enable_rtsp","1"]]}',
                "source": "src/ops/api/webapi/webapi.c",
            },
            {
                "name": "统计信息",
                "method": "GET",
                "path": "/index/api/system/statistic",
                "desc": "媒体源/读者/带宽等统计。",
                "params": [],
                "response": '{"code":0,"data":{"uptimeSec":1234,"MediaSource":3,'
                            '"totalReaderCount":5,"totalBytes":1048576,"bytesSpeed":2048}}',
                "source": "src/ops/api/webapi/webapi_stats.c",
            },
            {
                "name": "缓冲池统计",
                "method": "GET",
                "path": "/index/api/system/bufpool",
                "desc": "全局缓冲区池命中统计。",
                "params": [],
                "response": '{"code":0,"data":{"enabled":true,"mode":1,"hit":100,"miss":5,'
                            '"oversize":0,"cached":2,"dropped":0,"hitRate":95.24}}',
                "source": "src/ops/api/webapi/webapi_stats.c",
            },
            {
                "name": "同步接入 token 白名单",
                "method": "GET",
                "path": "/index/api/auth/tokens",
                "desc": "平台把启用中的 token 以 CSV 推送到本端点，用于本地推/拉流验签。",
                "params": [
                    p("tokens", "token CSV", "t1,t2,t3", True),
                    p("secret", "WebAPI 密钥（若配置）", "YOUR_SECRET"),
                ],
                "response": '{"code":0,"msg":"success","data":null}',
                "source": "src/ops/api/webapi/webapi.c",
            },
        ],
    },
]


def html_doc():
    css = """
*{box-sizing:border-box}body{margin:0;font:14px/1.6 -apple-system,"Segoe UI",sans-serif;color:#1f2937}
#side{position:fixed;left:0;top:0;bottom:0;width:430px;overflow:auto;background:#0f172a;color:#cbd5e1;border-right:1px solid #1e293b}
#side h1{font-size:18px;margin:0;padding:18px 16px;color:#f8fafc;border-bottom:1px solid #1e293b;position:sticky;top:0;background:#0f172a;z-index:2}
#side .cat{padding:10px 16px 4px;color:#94a3b8;font-size:12px;font-weight:600;text-transform:uppercase}
#side .cnt{color:#64748b}
.route-link{display:block;padding:4px 16px;color:#cbd5e1;text-decoration:none;white-space:nowrap;overflow:hidden;text-overflow:ellipsis;font-size:12px}
.route-link:hover,.route-link.active{background:#1e293b;color:#fff}
.m{display:inline-block;min-width:48px;padding:0 5px;border-radius:3px;font-size:11px;font-weight:700;text-align:center;color:#fff}
.m-get{background:#2563eb}.m-post{background:#16a34a}.m-put{background:#d97706}.m-delete{background:#dc2626}
main{margin-left:430px;padding:24px 36px;max-width:1100px}
.detail{background:#fff;border:1px solid #e5e7eb;border-radius:8px;padding:20px 24px;margin-bottom:28px;scroll-margin-top:12px}
.dhead{display:flex;align-items:center;gap:12px;border-bottom:1px solid #e5e7eb;padding-bottom:10px}
.detail h2{font-size:17px;margin:0;font-family:ui-monospace,Consolas,monospace}
.detail h3{font-size:15px;margin:18px 0 8px}
.detail h4{font-size:12px;color:#64748b;margin:12px 0 4px;text-transform:uppercase;letter-spacing:.03em}
pre{background:#0f172a;color:#e2e8f0;padding:12px;border-radius:6px;overflow:auto;font:12px/1.5 ui-monospace,Consolas,monospace}
table{border-collapse:collapse;width:100%;font-size:13px;margin:6px 0}
th,td{border:1px solid #e5e7eb;padding:6px 8px;text-align:left;vertical-align:top}
th{background:#f8fafc}
code{background:#f1f5f9;padding:1px 4px;border-radius:3px;font-family:ui-monospace,Consolas,monospace}
.desc{color:#334155}.src{color:#94a3b8;font-size:12px}
.req{color:#15803d}.opt{color:#94a3b8}
"""
    parts = []
    parts.append('<!DOCTYPE html><html lang="zh-CN"><head><meta charset="utf-8">')
    parts.append('<title>zcs_server 对外接口文档</title><style>%s</style></head><body>' % css)
    # sidebar
    parts.append('<nav id="side"><h1>zcs_server 对外接口文档</h1>')
    parts.append('<div class="cat">约定</div>')
    parts.append('<a class="route-link" href="#intro">baseUrl / secret / 响应码</a>')
    idx = 0
    for g in GROUPS:
        parts.append('<div class="cat">%s <span class="cnt">(%d)</span></div>' % (escape(g["title"]), len(g["items"])))
        for it in g["items"]:
            m = it["method"].lower()
            parts.append('<a class="route-link" href="#r%d"><span class="m m-%s">%s</span> %s</a>'
                         % (idx, m, it["method"], escape(it["path"])))
            idx += 1
    parts.append('</nav><main>')
    # intro
    parts.append('<section class="detail" id="intro"><div class="dhead"><h2>快速开始 / 通用约定</h2></div>')
    parts.append('<p class="desc">baseUrl：<code>http://&lt;host&gt;:&lt;http_port&gt;</code>（默认 8180）。'
                 '除 <code>/index/api/system/health</code> 外均需 secret：配置 <code>[api] secret</code> 非空时带 '
                 '<code>?secret=&lt;secret&gt;</code>；为空时仅接受本机连接。</p>')
    parts.append('<h4>统一响应</h4><table><thead><tr><th>字段</th><th>类型</th><th>说明</th></tr></thead><tbody>')
    for n, t, d in COMMON_RESP_FIELDS:
        parts.append('<tr><td><code>%s</code></td><td>%s</td><td>%s</td></tr>' % (n, t, d))
    parts.append('</tbody></table>')
    parts.append('<p class="src">Postman 集合：<code>docs/api/zcs_server-api.postman_collection.json</code>，导入后修改变量 '
                 'baseUrl / secret 即可。</p></section>')
    # details
    idx = 0
    for g in GROUPS:
        for it in g["items"]:
            m = it["method"].lower()
            parts.append('<section class="detail" id="r%d">' % idx)
            parts.append('<div class="dhead"><span class="m m-%s">%s</span><h2>%s</h2></div>'
                         % (m, it["method"], escape(it["path"])))
            parts.append('<p class="desc">%s</p>' % escape(it["desc"]).replace("\n", "<br>"))
            parts.append('<h3>请求</h3>')
            if "://" in it["path"]:
                parts.append('<h4>URL</h4><pre>%s</pre>' % escape(it["path"]))
            else:
                parts.append('<h4>URL</h4><pre>{{baseUrl}}%s</pre>' % escape(it["path"]))
            parts.append('<h4>Query 参数</h4>')
            if it["params"]:
                parts.append('<table><thead><tr><th>名称</th><th>必填</th><th>说明</th><th>示例</th></tr></thead><tbody>')
                for prm in it["params"]:
                    req = '<span class="req">是</span>' if prm["required"] else '<span class="opt">否</span>'
                    parts.append('<tr><td><code>%s</code></td><td>%s</td><td>%s</td><td><code>%s</code></td></tr>'
                                 % (escape(prm["name"]), req, escape(prm["desc"]), escape(prm["example"])))
                parts.append('</tbody></table>')
            else:
                parts.append('<p class="desc">无（仅需 secret，若已配置）。</p>')
            parts.append('<h3>响应</h3><pre>%s</pre>' % escape(it["response"]))
            parts.append('<h4>响应字段（通用）</h4><table><thead><tr><th>字段</th><th>类型</th><th>说明</th></tr></thead><tbody>')
            for n, t, d in COMMON_RESP_FIELDS:
                parts.append('<tr><td><code>%s</code></td><td>%s</td><td>%s</td></tr>' % (n, t, d))
            parts.append('</tbody></table>')
            parts.append('<p class="src">源码：%s</p>' % escape(it["source"]))
            parts.append('</section>')
            idx += 1
    parts.append('</main></body></html>')
    return "".join(parts)


def postman_collection():
    items = []
    for g in GROUPS:
        sub = []
        for it in g["items"]:
            path = it["path"]
            # 非 REST 的出流地址单独处理
            if path.startswith("rtsp://") or path.startswith("http://") or path.startswith("ws://"):
                raw = (path.replace("{host}", "{{host}}").replace("{stream}", "{{stream}}")
                           .replace("{start_ms}", "{{start}}").replace("{end_ms}", "{{end}}"))
                proto, rest = raw.split("://", 1)
                segments = rest.split("?", 1)[0].split("/")
                sub.append({
                    "name": it["name"],
                    "request": {
                        "method": "GET",
                        "header": [],
                        "url": {
                            "raw": raw,
                            "protocol": proto,
                            "host": [segments[0]],
                            "path": segments[1:],
                        },
                        "description": it["desc"],
                    },
                    "response": [],
                })
                continue
            params = list(it["params"])
            # 除 health 外，所有 /index/api/* 都需要 secret（统一注入，避免逐个重复）
            if path.startswith("/index/api/") and path != "/index/api/system/health":
                if not any(x["name"] == "secret" for x in params):
                    params.append(p("secret", "WebAPI 密钥（[api] secret，未配置则可省略）", "{{secret}}"))
            query = []
            raw_query = []
            for prm in params:
                if prm["name"] == "secret":
                    val = "{{secret}}"
                elif prm["example"]:
                    val = prm["example"]
                else:
                    val = "{{%s}}" % prm["name"]
                query.append({"key": prm["name"], "value": val,
                              "description": prm["desc"], "disabled": not prm["required"]})
                raw_query.append("%s=%s" % (prm["name"], val))
            raw = "{{baseUrl}}%s" % path
            if raw_query:
                raw += "?" + "&".join(raw_query)
            req = {
                "method": it["method"],
                "header": [],
                "url": {
                    "raw": raw,
                    "host": ["{{baseUrl}}"],
                    "path": [x for x in path.strip("/").split("/") if x],
                    "query": query,
                },
                "description": it["desc"],
            }
            # 成功响应样例
            resp = {
                "name": "成功示例",
                "originalRequest": {
                    "method": it["method"],
                    "header": [],
                    "url": {"raw": raw, "host": ["{{baseUrl}}"],
                            "path": [x for x in path.strip("/").split("/") if x]},
                },
                "status": "OK", "code": 200, "_postman_previewlanguage": "json",
                "header": [{"key": "Content-Type", "value": "application/json"}],
                "body": it["response"],
            }
            sub.append({"name": it["name"], "request": req, "response": [resp]})
        items.append({"name": g["title"], "item": sub})

    return {
        "info": {
            "name": "zcs_server 对外接口",
            "description": "云存储节点 zcs_server 控制面 API + 回放出流地址。导入后设置变量 baseUrl/secret 即可调用。",
            "schema": "https://schema.getpostman.com/json/collection/v2.1.0/collection.json",
        },
        "variable": [
            {"key": "baseUrl", "value": "http://127.0.0.1:8180"},
            {"key": "host", "value": "127.0.0.1"},
            {"key": "secret", "value": "YOUR_SECRET"},
            {"key": "channel", "value": "ch01"},
            {"key": "stream", "value": "ch01_12"},
            {"key": "slot", "value": "12"},
            {"key": "start", "value": "1700000000000"},
            {"key": "end", "value": "1700000060000"},
            {"key": "file_path", "value": "./www/record/ch01/2026-11-29/120000.mp4"},
        ],
        "item": items,
    }


def main():
    with open(os.path.join(OUT_DIR, "index.html"), "w", encoding="utf-8") as f:
        f.write(html_doc())
    with open(os.path.join(OUT_DIR, "zcs_server-api.postman_collection.json"), "w", encoding="utf-8") as f:
        json.dump(postman_collection(), f, ensure_ascii=False, indent=2)
    print("generated: docs/api/index.html")
    print("generated: docs/api/zcs_server-api.postman_collection.json")


if __name__ == "__main__":
    main()
