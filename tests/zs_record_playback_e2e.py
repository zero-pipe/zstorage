#!/usr/bin/env python3
"""收口后端到端：WebAPI record/start → ffmpeg 推流 → record/query → VOD HTTP-FLV 回放 → record/delete。

只在本机跑，使用独立端口；要求 PATH 或环境变量 FFMPEG/FFPROBE 指向 ffmpeg 工具。
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.parse
import urllib.request

RTMP_PORT = 1937
HTTP_PORT = 8098
CHANNEL = "e2ech"

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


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
    try:
        return json.loads(raw)
    except json.JSONDecodeError:
        print("BAD JSON from", path, ":", repr(raw))
        raise


def wait_api(path, tries=40, **params):
    last = None
    for _ in range(tries):
        try:
            return api(path, **params)
        except Exception as exc:  # noqa: BLE001 - 服务启动期重试
            last = exc
            time.sleep(0.25)
    raise RuntimeError("API %s unreachable: %s" % (path, last))


def http_read_bytes(path, seconds=3.0, max_bytes=128 * 1024):
    url = "http://127.0.0.1:%d%s" % (HTTP_PORT, path)
    deadline = time.time() + seconds
    out = bytearray()
    try:
        with urllib.request.urlopen(url, timeout=5) as r:
            while time.time() < deadline and len(out) < max_bytes:
                chunk = r.read(4096)
                if not chunk:
                    break
                out.extend(chunk)
    except Exception:  # noqa: BLE001 - 回放读取中途 EOF 也可接受，只看已读数据
        pass
    return bytes(out)


def write_config(path, storage_dir):
    def q(s):
        return s.replace("\\", "/")

    with open(path, "w", encoding="utf-8") as f:
        f.write(
            f"""[general]
log_file={q(os.path.join(os.path.dirname(path), 'zs_e2e.log'))}
log_level=debug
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
port=18557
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
dir={q(storage_dir)}
capacity_gb=1
retention_days=7
slot_size_mb=1
index_kb=64
slot_max_second=2
flush_ms=200
gap_seal_ms=500
pull_host=127.0.0.1
pull_port={RTMP_PORT}
"""
        )


def main():
    binary = os.environ.get("ZCS_SERVER_BIN", "")
    ffmpeg = tool("ffmpeg")
    ffprobe = tool("ffprobe")
    if not binary or not os.path.isfile(binary):
        print("FAIL: ZCS_SERVER_BIN not set")
        return 1
    if not ffmpeg or not ffprobe:
        print("SKIP: ffmpeg/ffprobe not found")
        return 0

    work = tempfile.mkdtemp(prefix="zs_e2e_")
    storage = os.path.join(work, "storage")
    os.makedirs(storage, exist_ok=True)
    cfg = os.path.join(work, "e2e.ini")
    write_config(cfg, storage)

    server = subprocess.Popen([binary, "--config", cfg], cwd=work,
                              stdout=open(os.path.join(work, 'server.stdout'), 'w', encoding='utf-8'), stderr=subprocess.STDOUT)
    pusher = None
    ok = False
    try:
        wait_api("/index/api/system/config")
        # 先推流再 record/start：拉取代理 play 时源已在，避免首连失败重试窗口。
        pusher = subprocess.Popen(
            [ffmpeg, "-hide_banner", "-loglevel", "error", "-re",
             "-f", "lavfi", "-i", "testsrc=size=320x240:rate=15",
             "-c:v", "libx264", "-preset", "ultrafast", "-g", "15",
             "-f", "flv", f"rtmp://127.0.0.1:{RTMP_PORT}/live/{CHANNEL}"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(1.0)
        r = api("/index/api/zstorage/record/start", channel=CHANNEL,
                url=f"rtmp://127.0.0.1:{RTMP_PORT}/live/{CHANNEL}")
        if r.get("code") != 0:
            print("FAIL: record/start:", r)
            return 1
        time.sleep(6.0)
        pusher.terminate()
        pusher.wait(timeout=10)
        pusher = None
        # 拉流代理把 URL 前缀并入 channel key（live/e2ech&url=rtmp://host:port）。
        channel_key = f"{CHANNEL}&url=rtmp://127.0.0.1:{RTMP_PORT}"
        api("/index/api/zstorage/record/stop", channel=channel_key)
        time.sleep(1.0)

        now = int(time.time() * 1000)
        r = api("/index/api/zstorage/record/query", start=0, end=now + 1000)
        segs = r.get("data", {}).get("segments", [])
        if not segs:
            print("FAIL: record/query 无槽位:", r)
            return 1
        seg = segs[0]
        print(f"E2E record segment: slot={seg['slot']} bytes={seg['size']} "
              f"start={seg['start']} end={seg['end']}")

        r = api("/index/api/zstorage/playback/start", slot=seg["slot"],
                app="playback", stream="pb1", start=seg["start"])
        if r.get("code") != 0:
            print("FAIL: playback/start:", r)
            return 1
        app = r["data"]["app"]
        stream = r["data"]["stream"]
        flv = http_read_bytes(f"/{app}/{stream}.flv")
        if len(flv) < 1024 or flv[:3] != b"FLV":
            print("FAIL: VOD HTTP-FLV 无有效数据 len=%d" % len(flv))
            return 1
        # ffprobe 校验 DTS 单调（把已抓到的字节写入临时文件）
        clip = os.path.join(work, "clip.flv")
        with open(clip, "wb") as f:
            f.write(flv)
        out = subprocess.run(
            [ffprobe, "-v", "error", "-show_entries", "packet=dts_time",
             "-of", "csv=p=0", clip], capture_output=True, text=True, timeout=20)
        dts = []
        for line in out.stdout.splitlines():
            try:
                dts.append(float(line.strip().rstrip(",")))
            except ValueError:
                continue
        if len(dts) >= 2 and any(b < a for a, b in zip(dts, dts[1:])):
            print("FAIL: VOD FLV DTS 非单调")
            return 1
        print(f"E2E playback: packets={len(dts)} flv_bytes={len(flv)}")

        r = api("/index/api/zstorage/playback/stop", app="playback", stream=stream)
        if r.get("code") != 0:
            print("FAIL: playback/stop:", r)
            return 1
        r = api("/index/api/zstorage/record/delete", slots=str(seg["slot"]))
        if r.get("code") != 0:
            print("FAIL: record/delete:", r)
            return 1
        print("E2E record/delete: OK")
        ok = True
        return 0
    finally:
        if pusher:
            pusher.terminate()
            try:
                pusher.wait(timeout=10)
            except subprocess.TimeoutExpired:
                pusher.kill()
        server.terminate()
        try:
            server.wait(timeout=10)
        except subprocess.TimeoutExpired:
            server.kill()
        log = os.path.join(work, "zs_e2e.log")
        if not ok and os.path.isfile(log):
            with open(log, encoding="utf-8", errors="replace") as f:
                print("--- server log tail ---")
                print("".join(f.readlines()[-40:]))
        # 成功时清理；失败保留 workdir 供排查
        if ok and os.path.isdir(work):
            shutil.rmtree(work, ignore_errors=True)
        elif not ok:
            print("workdir:", work)


if __name__ == "__main__":
    sys.exit(main())
