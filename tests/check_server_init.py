#!/usr/bin/env python3
"""检查服务启动时必须完成的全局初始化。

背景：HLS 裁剪时误删了 zcs_http_hls_init()，它顺带调用
zcs_media_events_set() 注册 poller；删掉后录像与回放都拿不到 poller。
这里把这类"藏在被裁剪模块里的副作用"固定为显式检查。

用法：python3 check_server_init.py <zcs_server.c>
退出码：0 = 通过；1 = 缺少必需的初始化调用。
"""
import re
import sys

# server_runtime_boot() 中必须直接出现的初始化调用（收口后调用 zms_* API）。
# 保留旧名以兼容尚未切换的历史分支配置。
REQUIRED_CALLS = (
    (("zms_media_events_set(", "zcs_media_events_set("), "全局 events poller（录像/回放依赖）"),
    (("zms_media_events_set_continue_push_ms(", "zcs_media_events_set_continue_push_ms("),
     "断流保留时长"),
    (("zms_auth_init(", "zcs_auth_init("), "鉴权配置"),
    (("zms_webhook_init(", "zcs_webhook_init("), "平台回调"),
)


# server_runtime_boot() 中必须出现的初始化调用；顺序也受约束：
# 先打开 DB 再对账，DB 是任务/对象的本地权威。
BOOT_CALLS = (
    ("zcs_db_open(", "本地 SQLite 打开"),
    ("zcs_record_task_db_recover(", "监听前对账/续做删除"),
    ("zcs_webapi_host_dispatch_install(", "zcs_server 业务 WebAPI 派发"),
    ("zcs_hls_route_install(", "fMP4 HLS 只读路由"),
)
BOOT_ORDER = ("zcs_db_open(", "zcs_record_task_db_recover(")


def extract_body(text, name):
    m = re.search(r"static\s+zn_err_t\s+" + name + r"\s*\([^)]*\)\s*\{", text)
    if not m:
        return None
    # 简单括号配平提取函数体，足够覆盖本项目代码风格。
    start = m.end() - 1
    depth = 0
    for i in range(start, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[start:i]
    return None


def main():
    if len(sys.argv) != 2:
        print("usage: check_server_init.py <zcs_server.c>", file=sys.stderr)
        return 1
    try:
        text = open(sys.argv[1], encoding="utf-8", errors="replace").read()
    except OSError as exc:
        print(f"无法读取 {sys.argv[1]}: {exc}", file=sys.stderr)
        return 1

    body = extract_body(text, "server_start_services")
    if body is None:
        print("FAIL: 找不到 server_start_services() 定义", file=sys.stderr)
        return 1

    bad = 0
    for calls, desc in REQUIRED_CALLS:
        if not any(call in body for call in calls):
            print(f"FAIL: server_start_services() 缺少 {calls[0]}  # {desc}", file=sys.stderr)
            bad += 1

    boot = extract_body(text, "server_runtime_boot")
    if boot is None:
        print("FAIL: 找不到 server_runtime_boot() 定义", file=sys.stderr)
        return 1
    for call, desc in BOOT_CALLS:
        if call not in boot:
            print(f"FAIL: server_runtime_boot() 缺少 {call}  # {desc}", file=sys.stderr)
            bad += 1
    first, second = BOOT_ORDER
    if first in boot and second in boot and boot.index(first) > boot.index(second):
        print(f"FAIL: server_runtime_boot() 中 {first} 必须在 {second} 之前", file=sys.stderr)
        bad += 1
    if bad:
        return 1
    print("OK: 服务启动初始化完整（全局事件 + SQLite 对账 + 业务路由）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
