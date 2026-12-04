#!/usr/bin/env python3
"""三种录制形态：PS / MP4 / fMP4 的录制、查询、校验与删除。

PS 的完整回放由 zcs_record_playback_e2e 覆盖；这里重点验证：
  - format=2 写出可被 ffprobe 解析的 MP4，并可经 VOD HTTP-FLV 回放；
  - format=3 写出 init.mp4 + *.m4s + index.m3u8，ffprobe 能读取 HLS；
  - record/query 返回 format/object/locator；delete 按对象清理文件。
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

RTMP_PORT = 1939
HTTP_PORT = 8100
CHANNEL = "fmtch"
SOURCE = "fmtsrc"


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
        return json.loads(r.read().decode("utf-8", "replace"))


def wait_api(tries=60):
    last = None
    for _ in range(tries):
        try:
            return api("/index/api/system/config")
        except Exception as exc:  # noqa: BLE001
            last = exc
            time.sleep(0.25)
    raise RuntimeError("server unreachable: %s" % last)


def http_read(path, seconds=3.0, max_bytes=128 * 1024):
    url = "http://127.0.0.1:%d%s" % (HTTP_PORT, path)
    out = bytearray()
    deadline = time.time() + seconds
    try:
        with urllib.request.urlopen(url, timeout=5) as r:
            while time.time() < deadline and len(out) < max_bytes:
                chunk = r.read(4096)
                if not chunk:
                    break
                out.extend(chunk)
    except Exception:  # noqa: BLE001
        pass
    return bytes(out)


def write_config(path, work):
    storage = os.path.join(work, "storage")
    os.makedirs(storage, exist_ok=True)

    def q(s):
        return s.replace("\\", "/")

    with open(path, "w", encoding="utf-8") as f:
        f.write(
            f"""[general]
log_file={q(os.path.join(work, 'fmt.log'))}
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
port=18559
[http]
port={HTTP_PORT}

[protocol]
enable_rtmp=1
enable_rtsp=0
enable_srt=0
enable_hls=0
enable_audio=1

[storage]
enable=1
dir={q(storage)}
capacity_gb=1
retention_days=7
slot_size_mb=1
index_kb=64
slot_max_second=3
flush_ms=200
gap_seal_ms=500
pull_host=127.0.0.1
pull_port={RTMP_PORT}
default_format=1

[db]
path={q(os.path.join(storage, 'zcs_server.db'))}
auto_resume=1
"""
        )


def start_pusher(ffmpeg):
    return subprocess.Popen(
        [ffmpeg, "-hide_banner", "-loglevel", "error", "-re",
         "-f", "lavfi", "-i", "testsrc=size=320x240:rate=15",
         "-f", "lavfi", "-i", "sine=frequency=440:sample_rate=48000",
         "-c:v", "libx264", "-preset", "ultrafast", "-g", "15",
         "-c:a", "aac", "-ar", "48000", "-ac", "2", "-b:a", "64k",
         "-f", "flv", f"rtmp://127.0.0.1:{RTMP_PORT}/live/{SOURCE}"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def query(channel):
    r = api("/index/api/zcs_server/record/query", channel=channel, start=0,
            end=int(time.time() * 1000) + 3600 * 1000)
    return r.get("data", {}).get("segments", [])


def record_format(fmt):
    r = api("/index/api/zcs_server/record/start", channel=CHANNEL, format=fmt,
            url=f"rtmp://127.0.0.1:{RTMP_PORT}/live/{SOURCE}")
    if r.get("code") != 0:
        raise RuntimeError("record/start format=%s: %s" % (fmt, r))
    time.sleep(5.0)
    r = api("/index/api/zcs_server/record/stop", channel=CHANNEL)
    if r.get("code") != 0:
        raise RuntimeError("record/stop: %s" % r)
    time.sleep(1.0)
    segs = [s for s in query(CHANNEL) if s.get("format") == fmt]
    if not segs:
        raise RuntimeError("format=%s 无录像对象" % fmt)
    return segs[-1]


def probe_streams(ffprobe, path):
    out = subprocess.run(
        [ffprobe, "-v", "error", "-show_entries", "stream=codec_type", "-of", "csv=p=0", path],
        capture_output=True, text=True, timeout=30)
    return [ln.strip() for ln in out.stdout.splitlines() if ln.strip()]


def probe_packets(ffprobe, path):
    out = subprocess.run(
        [ffprobe, "-v", "error", "-show_entries", "packet=dts_time", "-of", "csv=p=0", path],
        capture_output=True, text=True, timeout=30)
    return [ln for ln in out.stdout.splitlines() if ln.strip()]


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

    work = tempfile.mkdtemp(prefix="zcs_fmt_")
    cfg = os.path.join(work, "fmt.ini")
    write_config(cfg, work)
    server = None
    pusher = None
    ok = False
    try:
        server = subprocess.Popen(
            [binary, "--config", cfg], cwd=work,
            stdout=open(os.path.join(work, "server.stdout"), "w", encoding="utf-8"),
            stderr=subprocess.STDOUT)
        wait_api()
        pusher = start_pusher(ffmpeg)
        time.sleep(1.2)

        # ── MP4 ──
        seg = record_format(2)
        loc = seg.get("locator", "")
        if seg.get("object", 0) <= 0 or not loc.endswith(".mp4") or not os.path.isfile(loc):
            print("FAIL: MP4 对象无效:", seg)
            return 1
        packets = probe_packets(ffprobe, loc)
        if not packets:
            print("FAIL: ffprobe 读不出 MP4:", loc)
            return 1
        streams = probe_streams(ffprobe, loc)
        if "video" not in streams or "audio" not in streams:
            print("FAIL: MP4 缺少音视频轨:", streams, loc)
            return 1
        print(f"format=mp4 ok: object={seg['object']} bytes={seg['size']} "
              f"packets={len(packets)} streams={streams}")
        r = api("/index/api/zcs_server/playback/start", object=seg["object"],
                app="playback", stream="fmtpb")
        if r.get("code") != 0:
            print("FAIL: MP4 playback/start:", r)
            return 1
        flv = http_read(f"/{r['data']['app']}/{r['data']['stream']}.flv")
        if len(flv) < 1024 or flv[:3] != b"FLV":
            print("FAIL: MP4 VOD FLV 无数据 len=%d" % len(flv))
            return 1
        print(f"format=mp4 playback ok: flv={len(flv)}")
        api("/index/api/zcs_server/playback/stop", app=r["data"]["app"],
            stream=r["data"]["stream"])
        time.sleep(0.3)
        r = api("/index/api/zcs_server/record/delete", objects=str(seg["object"]))
        if r.get("code") != 0 or os.path.exists(loc):
            print("FAIL: MP4 delete:", r, "exists=", os.path.exists(loc))
            return 1

        # ── fMP4 ──
        seg = record_format(3)
        loc = seg.get("locator", "")
        m3u8 = os.path.join(loc, "index.m3u8")
        init = os.path.join(loc, "init.mp4")
        if seg.get("object", 0) <= 0 or not os.path.isfile(m3u8) or not os.path.isfile(init):
            print("FAIL: fMP4 目录不完整:", seg, "dir=", loc)
            return 1
        m4s = [f for f in os.listdir(loc) if f.endswith(".m4s")]
        if not m4s:
            print("FAIL: fMP4 无 .m4s:", os.listdir(loc))
            return 1
        packets = probe_packets(ffprobe, m3u8)
        if not packets:
            print("FAIL: ffprobe 读不出 fMP4 HLS:", m3u8)
            return 1
        base = f"/zcs_server/hls/{seg['object']}"
        r = api("/index/api/zcs_server/playback/start", object=seg["object"])
        if r.get("code") != 0 or not r.get("data", {}).get("hls"):
            print("FAIL: fMP4 playback/start 未返回 HLS 地址:", r)
            return 1
        base = os.path.dirname(r["data"]["hls"])
        playlist = http_read(base + "/index.m3u8")
        init_bytes = http_read(base + "/init.mp4")
        seg_bytes = http_read(base + "/" + sorted(m4s)[0])
        if b"#EXTM3U" not in playlist or b"EXT-X-MAP" not in playlist:
            print("FAIL: HTTP HLS 清单无效:", playlist[:200])
            return 1
        if len(init_bytes) < 16 or len(seg_bytes) < 16:
            print("FAIL: HTTP HLS 分片为空 init=%d seg=%d" % (len(init_bytes), len(seg_bytes)))
            return 1
        print(f"format=fmp4 hls ok: playlist={len(playlist)} init={len(init_bytes)} "
              f"seg={len(seg_bytes)}")
        streams = probe_streams(ffprobe, m3u8)
        if "video" not in streams or "audio" not in streams:
            print("FAIL: fMP4 缺少音视频轨:", streams, loc)
            return 1
        print(f"format=fmp4 ok: object={seg['object']} segments={len(m4s)} "
              f"packets={len(packets)} streams={streams}")
        r = api("/index/api/zcs_server/record/delete", objects=str(seg["object"]))
        if r.get("code") != 0 or os.path.exists(loc):
            print("FAIL: fMP4 delete:", r, "exists=", os.path.exists(loc))
            return 1
        ok = True
        return 0
    finally:
        if pusher:
            pusher.terminate()
            try:
                pusher.wait(timeout=10)
            except subprocess.TimeoutExpired:
                pusher.kill()
        if server:
            server.terminate()
            try:
                server.wait(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
        log = os.path.join(work, "fmt.log")
        if not ok and os.path.isfile(log):
            with open(log, encoding="utf-8", errors="replace") as f:
                print("--- server log tail ---")
                print("".join(f.readlines()[-60:]))
        if ok:
            shutil.rmtree(work, ignore_errors=True)
        else:
            print("workdir:", work)


if __name__ == "__main__":
    sys.exit(main())
