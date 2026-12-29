#!/usr/bin/env python3
"""ESP32Print V1.0 → V1.1 回归验证。

用法：
  python verify_v11_regression.py <host> capture   # 在 V1.0 固件上抓基准输出
  python verify_v11_regression.py <host> check     # 烧 V1.1 后逐字节比对 + 新规格验证

基准作业（300dpi A4 / Letter，V1.0 已实机验收形态）要求输出字节流完全不变；
V1.1 只对「非基准规格」启用范围自适应（v11:...），并在 /status 暴露 fw_ver。

全程使用 /sim?on=1 模拟模式，不耗纸；结束时自动恢复 sim=false。
"""
import concurrent.futures
import hashlib
import json
import os
import re
import socket
import struct
import sys
import time
import urllib.request

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.104"
MODE = sys.argv[2] if len(sys.argv) > 2 else "check"
BASE = os.path.join(os.path.dirname(os.path.abspath(__file__)), "release", "v11_baseline")
SLICE = 1024

# ---------------------------------------------------------------- HTTP helpers
def get(path, timeout=8):
    with urllib.request.urlopen("http://%s%s" % (HOST, path), timeout=timeout) as r:
        return r.read()


def status():
    return json.loads(get("/status", 6).decode("utf-8", "replace"))


def fetch_doc(path):
    """按 X-Doc-Total 分片下载 /lastout 或 /lastjob 全文。"""
    with urllib.request.urlopen("http://%s%s?off=0&len=1" % (HOST, path), timeout=8) as r:
        total = int(r.headers.get("X-Doc-Total", "0"))
    if total <= 0:
        return b""
    n = (total + SLICE - 1) // SLICE

    def one(i):
        off = i * SLICE
        want = min(SLICE, total - off)
        for _ in range(4):
            try:
                with urllib.request.urlopen(
                    "http://%s%s?off=%d&len=%d" % (HOST, path, off, SLICE), timeout=8
                ) as r:
                    b = r.read()
                if len(b) == want:
                    return i, b
            except Exception:
                time.sleep(0.04)
        return i, b""

    parts = [b""] * n
    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
        for i, b in ex.map(one, range(n)):
            parts[i] = b
    return b"".join(parts)


# ---------------------------------------------------------------- PWG builders
def mk_header(W, H, bpp, bpl, dpi, wpt, hpt, first=True):
    h = bytearray(1796)
    h[0:9] = b"PwgRaster"
    struct.pack_into(">I", h, 276, dpi)
    struct.pack_into(">I", h, 280, dpi)
    struct.pack_into(">I", h, 352, wpt)
    struct.pack_into(">I", h, 356, hpt)
    struct.pack_into(">I", h, 372, W)
    struct.pack_into(">I", h, 376, H)
    struct.pack_into(">I", h, 388, bpp)
    struct.pack_into(">I", h, 392, bpl)
    return (b"RaS2" if first else b"") + bytes(h)


def enc_line(W, value):
    """PWG 5102.4 §4.4：n<128 时后随 1 字节颜色值重复 n+1 次。"""
    o = bytearray()
    left = W
    while left > 0:
        k = min(128, left) - 1
        o.append(k)
        o.append(value)
        left -= k + 1
    return bytes(o)


def mk_rows(line_len, H, bands):
    """bands=[(start,end,color)]；空缺区间填白色 0x00。

    注意行长度必须是【源行字节数 bpl】：8bpp 时 bpl=W，1bpp 时 bpl=(W+7)/8。
    每行结构 = 1B repetition count(值=重复次数-1) + PWG 5102.4 RLE 行数据。
    """
    out = bytearray()
    ranges, y = [], 0
    for a, b, color in bands:
        if a > y:
            ranges.append((y, a, 0x00))
        ranges.append((a, b, color))
        y = b
    if y < H:
        ranges.append((y, H, 0x00))
    for a, b, color in ranges:
        line = enc_line(line_len, color)
        cnt = b - a
        while cnt > 0:
            n = min(256, cnt)
            out.append(n - 1)
            out += line
            cnt -= n
    return bytes(out)


def mk_doc(W, H, bpp, bpl, dpi, wpt, hpt, bands=None, first=True):
    # 只放一条 80 行的黑带：其余全白行走 *bY 跳过，输出很小便于逐字节比对。
    bands = bands or [(40, 120, 0xFF)]
    return mk_header(W, H, bpp, bpl, dpi, wpt, hpt, first) + mk_rows(bpl, H, bands)


def ipp_wrap(doc, reqid=0x5100):
    def a(t, n, v):
        v = v.encode() if isinstance(v, str) else v
        return bytes([t]) + struct.pack(">H", len(n)) + n.encode() + struct.pack(">H", len(v)) + v

    b = struct.pack(">HHI", 0x0101, 0x0002, reqid) + b"\x01"
    b += a(0x47, "attributes-charset", "utf-8")
    b += a(0x48, "attributes-natural-language", "en")
    b += a(0x45, "printer-uri", "ipp://%s:631/ipp/print" % HOST)
    b += a(0x49, "document-format", "image/pwg-raster")
    b += b"\x03" + doc
    return b


def send(doc, reqid):
    b = ipp_wrap(doc, reqid)
    req = (
        "POST /ipp/print HTTP/1.1\r\nHost: %s:631\r\nContent-Type: application/ipp\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n" % (HOST, len(b))
    ).encode() + b
    s = socket.create_connection((HOST, 631), timeout=15)
    s.settimeout(30)
    s.sendall(req)
    r = b""
    try:
        while True:
            c = s.recv(4096)
            if not c:
                break
            r += c
    except Exception:
        pass
    s.close()
    time.sleep(0.7)
    return r.split(b"\r\n")[0].decode("latin-1", "replace")


# ---------------------------------------------------------------- job matrix
# 基准：全部是 300dpi + A4/Letter，V1.1 必须 adapt=false、输出逐字节相同。
BASELINE = [
    ("a4_300_8bpp", 2480, 3507, 8, 2480, 300, 595, 841),
    ("letter_300_8bpp", 2550, 3300, 8, 2550, 300, 612, 792),
    ("a4_300_1bpp", 2480, 3507, 1, 310, 300, 595, 842),
]
# V1.1 新规格：这些在 V1.0 会「半页/溢出/错误纸型」，V1.1 应出现 v11: 诊断。
ADAPT = [
    ("a4_150dpi", 1240, 1754, 8, 1240, 150, 595, 841),
    ("a4_200dpi", 1654, 2339, 8, 1654, 200, 595, 841),
    ("a4_600dpi", 4960, 7014, 8, 4960, 600, 595, 841),
    ("a4_1200dpi", 1200, 1600, 8, 1200, 1200, 595, 841),
    ("letter_600dpi", 5100, 6600, 8, 5100, 600, 612, 792),
    ("legal_300dpi", 2550, 4200, 8, 2550, 300, 612, 1008),
    ("a5_300dpi", 1748, 2480, 8, 1748, 300, 420, 595),
    # 关键反例：300dpi 且页宽 595pt（旧白名单会误判为「基准」），
    # 但内容只有 800x1100，V1.0 只铺半页；V1.1 必须自适应补白到整张 A4。
    ("a4_300_small", 800, 1100, 8, 800, 300, 595, 841),
]


def row_stats(out):
    """统计 PCL3GUI 输出推进的光栅行数：*b#Y 跳过 + *b#W 实发行。"""
    ys = sum(int(x) for x in re.findall(rb"\x1b\*b(\d+)Y", out))
    ws = len(re.findall(rb"\x1b\*b(\d+)W", out))
    return ys, ws, ys + ws


def pcl_of(out):
    def one(pat):
        m = re.search(pat, out)
        return m.group(1).decode() if m else "?"
    return {
        "unit": one(rb"\x1b&u(\d+)D"),
        "res": one(rb"\x1b\*t(\d+)R"),
        "paper": one(rb"\x1b&l(-?\d+)A"),
        "width": one(rb"\x1b\*r(\d+)S"),
    }


def run_job(name, spec, reqid):
    W, H, bpp, bpl, dpi, wpt, hpt = spec
    doc = mk_doc(W, H, bpp, bpl, dpi, wpt, hpt)
    http = send(doc, reqid)
    st = status()
    ex = str(st.get("ipp_last_job", {}).get("extra", ""))
    out = fetch_doc("/lastout")
    return {
        "name": name, "http": http, "out_len": len(out), "sha": hashlib.sha256(out).hexdigest(),
        "out": out, "extra": ex, "pcl": pcl_of(out),
        "adapt": ("v11:" in ex), "convert": ("convert=OK" in ex),
    }


def main():
    os.makedirs(BASE, exist_ok=True)
    st0 = status()
    print("HOST=%s fw_ver=%s media_ext=%s printer=%s sim=%s" % (
        HOST, st0.get("fw_ver", "(V1.0 无字段)"), st0.get("media_ext", "-"),
        st0.get("printer_connected"), st0.get("sim")))
    get("/sim?on=1", 5)
    results = {}
    try:
        for i, (name, *spec) in enumerate(BASELINE):
            r = run_job(name, spec, 0x6100 + i)
            results[name] = r
            p = os.path.join(BASE, name + ".bin")
            if MODE == "capture":
                with open(p, "wb") as f:
                    f.write(r["out"])
                print("CAPTURE %-20s out=%7d sha=%s pcl=%s" % (
                    name, r["out_len"], r["sha"][:16], r["pcl"]))
            else:
                ref = open(p, "rb").read() if os.path.exists(p) else b""
                same = (ref == r["out"]) and len(ref) == r["out_len"]
                print("%-8s %-20s out=%7d V1.0=%7d pcl=%s extra_v11=%s convert=%s" % (
                    "PASS" if same else "FAIL", name, r["out_len"], len(ref),
                    r["pcl"], r["adapt"], r["convert"]))
                if not same:
                    print("        sha now=%s ref=%s" % (r["sha"][:16],
                          hashlib.sha256(ref).hexdigest()[:16]))
        if MODE == "check":
            print("\n--- V1.1 打印范围（width 应等于纸面 600dpi 宽；行数应等于纸面高） ---")
            for i, (name, *spec) in enumerate(ADAPT):
                r = run_job(name, spec, 0x7100 + i)
                rng = re.search(r"v11:range=(\d+)x(\d+),scale=(\d+)/(\d+)", r["extra"])
                ys, ws, total = row_stats(r["out"])
                want_w = int(round(spec[5] * 600 / 72.0))
                want_h = int(round(spec[6] * 600 / 72.0))
                ok_w = abs(int(r["pcl"]["width"]) - want_w) <= 4
                print("%-16s dpi=%-5d src=%-5dx%-5d &l%sA *r%sS  行数=%5d(Y%d+W%d) 纸面=%dx%d  %s %s" % (
                    name, spec[4], spec[0], spec[1], r["pcl"]["paper"], r["pcl"]["width"],
                    total, ys, ws, want_w, want_h,
                    ("自适应" if r["adapt"] else "原生铺满"),
                    "OK" if (r["convert"] and ok_w) else "CHECK"))
    finally:
        get("/sim?on=0", 5)
        st = status()
        print("\n现场恢复: sim=%s prnid=%s y_mode=%s printer=%s" % (
            st.get("sim"), st.get("prnid"), st.get("y_mode"), st.get("printer_connected")))


if __name__ == "__main__":
    main()
