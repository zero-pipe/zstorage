#!/usr/bin/env python3
"""崩溃恢复端到端：录制中强杀 zcs_server → 重启自动续录 → 停止后重启不再恢复。

验证点：
  1. 崩溃前正在写的槽位在重启时被封口并进入 DB/查询结果；
  2. record_task want=1 的任务不依赖 web 平台重下发，自动重建拉流并继续录；
  3. 显式 record/stop（want=0）后重启不再自动恢复。
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.parse
import urllib.request

RTMP_PORT = 1938
HTTP_PORT = 8099
CHANNEL = "crashch"
CHANNEL_MP4 = "crashmp4"
SOURCE = "crashsrc"


def tool(name):
    p = os.environ.get(name.upper(), "")
    if p and os.path.isfile(p):
        return p
    return shutil.which(name) or ""


def api(path, **params):
    url = "http://127.0.0.1:%d%s" % (HTTP_PORT, path)
    if params:
        url += "?" + urllib.parse.urlencode(params)
    with urllib.request.urlopen(url, timeout=5) as r:
        raw = r.read().decode("utf-8", "replace")
    return json.loads(raw)


def wait_api(tries=60):
    last = None
    for _ in range(tries):
        try:
            return api("/index/api/system/config")
        except Exception as exc:  # noqa: BLE001 - 启动期重试
            last = exc
            time.sleep(0.25)
    raise RuntimeError("server unreachable: %s" % last)


def wait_query_segments(channel, min_count, timeout=25):
    deadline = time.time() + timeout
    last = []
    while time.time() < deadline:
        try:
            r = api("/index/api/zcs_server/record/query", channel=channel, start=0,
                    end=int(time.time() * 1000) + 2000)
            last = r.get("data", {}).get("segments", [])
            if len(last) >= min_count:
                return last
        except Exception:  # noqa: BLE001 - 服务重启窗口
            pass
        time.sleep(0.5)
    return last


def write_config(path, work):
    storage = os.path.join(work, "storage")
    os.makedirs(storage, exist_ok=True)

    def q(s):
        return s.replace("\\", "/")

    with open(path, "w", encoding="utf-8") as f:
        f.write(
            f"""[general]
log_file={q(os.path.join(work, 'zcs_crash.log'))}
log_level=info
poller_threads=2
listen_host=127.0.0.1
externIP=127.0.0.1

[hook]
enable=0
[auth]
enable=0

[rtmp]
port={RTMP_PORT}
[rtsp]
port=18558
[http]
port={HTTP_PORT}

[protocol]
enable_rtmp=1
enable_rtsp=0
enable_srt=0
enable_hls=0
enable_audio=0

[storage]
enable=1
dir={q(storage)}
capacity_gb=1
retention_days=7
slot_size_mb=1
index_kb=64
slot_max_second=2
flush_ms=200
gap_seal_ms=500
pull_host=127.0.0.1
pull_port={RTMP_PORT}

[db]
path={q(os.path.join(storage, 'zcs_server.db'))}
auto_resume=1
"""
        )


def start_server(binary, cfg, work):
    return subprocess.Popen(
        [binary, "--config", cfg], cwd=work,
        stdout=open(os.path.join(work, "server.stdout"), "a", encoding="utf-8"),
        stderr=subprocess.STDOUT)


def start_pusher(ffmpeg, log):
    return subprocess.Popen(
        [ffmpeg, "-hide_banner", "-loglevel", "error", "-re",
         "-f", "lavfi", "-i", "testsrc=size=320x240:rate=15",
         "-c:v", "libx264", "-preset", "ultrafast", "-g", "15",
         "-f", "flv", f"rtmp://127.0.0.1:{RTMP_PORT}/live/{SOURCE}"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def kill_hard(proc):
    if not proc:
        return
    try:
        proc.kill()
        proc.wait(timeout=10)
    except Exception:  # noqa: BLE001
        pass


def main():
    binary = os.environ.get("ZCS_SERVER_BIN", "")
    ffmpeg = tool("ffmpeg")
    if not binary or not os.path.isfile(binary):
        print("FAIL: ZCS_SERVER_BIN not set")
        return 1
    if not ffmpeg:
        print("SKIP: ffmpeg not found")
        return 0

    work = tempfile.mkdtemp(prefix="zcs_crash_")
    cfg = os.path.join(work, "crash.ini")
    write_config(cfg, work)
    server = None
    pusher = None
    ok = False
    try:
        server = start_server(binary, cfg, work)
        wait_api()
        pusher = start_pusher(ffmpeg, work)
        time.sleep(1.0)
        for ch, fmt in ((CHANNEL, ""), (CHANNEL_MP4, "2")):
            params = {"channel": ch, "url": f"rtmp://127.0.0.1:{RTMP_PORT}/live/{SOURCE}"}
            if fmt:
                params["format"] = fmt
            r = api("/index/api/zcs_server/record/start", **params)
            if r.get("code") != 0:
                print("FAIL: record/start:", ch, r)
                return 1
        # 录够 6s：PS 与 MP4 都应至少封口一个对象（MP4 切段边界 2s）。
        time.sleep(6.0)

        # 强杀（模拟掉电/崩溃）：不给收尾机会。
        kill_hard(pusher)
        pusher = None
        kill_hard(server)
        server = None
        time.sleep(0.5)

        # 重启：不启平台、不重发 record/start，应自动封口上次写入并恢复任务。
        server = start_server(binary, cfg, work)
        wait_api()
        recovered = {}
        for ch in (CHANNEL, CHANNEL_MP4):
            segs = wait_query_segments(ch, 1, timeout=15)
            if not segs:
                print(f"FAIL: 重启后 {ch} 没有恢复出已封口段")
                return 1
            recovered[ch] = segs
            print(f"crash recover: {ch} recovered segments={len(segs)} "
                  f"format={segs[0].get('format')} locator={segs[0].get('locator')}")

        r = api("/index/api/zcs_server/record/list")
        items = r.get("data", {}).get("items", [])
        for ch in (CHANNEL, CHANNEL_MP4):
            if not any(it.get("channel") == ch for it in items):
                print(f"FAIL: 任务 {ch} 未自动恢复:", r)
                return 1
        print("crash recover: tasks auto-resumed")

        # 源恢复后应继续产生新段。
        pusher = start_pusher(ffmpeg, work)
        for ch in (CHANNEL, CHANNEL_MP4):
            segs = wait_query_segments(ch, len(recovered[ch]) + 1, timeout=25)
            if len(segs) <= len(recovered[ch]):
                print(f"FAIL: {ch} 自动续录未产生新段:", segs)
                return 1
            print(f"crash recover: {ch} continued recording, segments={len(segs)}")

        for ch in (CHANNEL, CHANNEL_MP4):
            r = api("/index/api/zcs_server/record/stop", channel=ch)
            if r.get("code") != 0:
                print(f"FAIL: record/stop {ch}:", r)
                return 1
        time.sleep(0.5)

        # 显式停止后强杀再重启：不应自动恢复该任务。
        kill_hard(pusher)
        pusher = None
        kill_hard(server)
        server = None
        server = start_server(binary, cfg, work)
        wait_api()
        time.sleep(1.0)
        r = api("/index/api/zcs_server/record/list")
        items = r.get("data", {}).get("items", [])
        if items:
            print("FAIL: want=0 的任务重启后仍被恢复:", r)
            return 1
        print("crash recover: stopped task stays stopped")
        ok = True
        return 0
    finally:
        kill_hard(pusher)
        kill_hard(server)
        log = os.path.join(work, "zcs_crash.log")
        if not ok and os.path.isfile(log):
            with open(log, encoding="utf-8", errors="replace") as f:
                print("--- server log tail ---")
                print("".join(f.readlines()[-50:]))
        if ok:
            shutil.rmtree(work, ignore_errors=True)
        else:
            print("workdir:", work)


if __name__ == "__main__":
    sys.exit(main())
