#!/usr/bin/env python3
"""ESP32Print V1.2.1 回归验证（零耗纸）。

用法：python verify_v12_regression.py [host]

覆盖四组判据：
  A 能力应答两态：media_ext=0/1 都能被严格 RFC 8010 解析器读回；
    media-col-default 的嵌套集合给出 A4 21000x29700；1284 ID 含 PAPER:A4。
  B 关闭 A4 锁定（lock=0）后，V1.0 三个基准 /lastout 逐字节一致、
    V1.1 八组新规格打印范围仍吻合纸面 600dpi 几何 —— 证明 V1.2 没破坏旧语义。
  C 开启 A4 锁定（lock=1）：同一份 Letter 作业输出变成 ESC&l26A + A4 光栅宽，
    而 A4 作业输出与 lock=0 时逐字节相同 —— 证明只纠正非 A4 输入。
  D 现场恢复：mode=0 / lock=1 / sim=false。

全程使用 /sim?on=1 模拟模式，不写 USB、不出纸。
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

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.102"
HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.path.abspath(os.path.join(HERE, "..", ".."))
BASE = os.path.join(PROJECT, "release", "v11_baseline")
sys.path.insert(0, PROJECT)
from verify_ipp_strict import parse_ipp  # noqa: E402

SLICE = 1024
FAILS = []


def check(cond, label, detail=""):
    print("  %-6s %-52s %s" % ("PASS" if cond else "FAIL", label, detail))
    if not cond:
        FAILS.append(label)


def get(path, timeout=8):
    with urllib.request.urlopen("http://%s%s" % (HOST, path), timeout=timeout) as r:
        return r.read()


def status():
    return json.loads(get("/status", 6).decode("utf-8", "replace"))


def fetch_doc(path):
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


# ---------------------------------------------------------------- IPP 能力
def ipp_attrs():
    def a(t, n, v):
        v = v.encode() if isinstance(v, str) else v
        return bytes([t]) + struct.pack(">H", len(n)) + n.encode() + struct.pack(">H", len(v)) + v
    body = struct.pack(">HHI", 0x0101, 0x000B, 0x77) + b"\x01"
    body += a(0x47, "attributes-charset", "utf-8")
    body += a(0x48, "attributes-natural-language", "en")
    body += a(0x45, "printer-uri", "ipp://%s:631/ipp/print" % HOST)
    body += a(0x44, "requested-attributes", "all")
    body += b"\x03"
    req = ("POST /ipp/print HTTP/1.1\r\nHost: %s\r\nContent-Type: application/ipp\r\n"
           "Content-Length: %d\r\nConnection: close\r\n\r\n" % (HOST, len(body))).encode() + body
    s = socket.create_connection((HOST, 631), timeout=8)
    s.settimeout(8)
    s.sendall(req)
    resp = b""
    try:
        while True:
            c = s.recv(4096)
            if not c:
                break
            resp += c
    except socket.timeout:
        pass
    s.close()
    ipp = resp.split(b"\r\n\r\n", 1)[1]
    return parse_ipp(ipp)


# ---------------------------------------------------------------- PWG 作业
def mk_header(W, H, bpp, bpl, dpi, wpt, hpt):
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
    return b"RaS2" + bytes(h)


def enc_line(W, value):
    o = bytearray()
    left = W
    while left > 0:
        k = min(128, left) - 1
        o.append(k)
        o.append(value)
        left -= k + 1
    return bytes(o)


def mk_rows(line_len, H, bands=None):
    bands = bands or [(40, 120, 0xFF)]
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


def send_doc(doc, reqid):
    def a(t, n, v):
        v = v.encode() if isinstance(v, str) else v
        return bytes([t]) + struct.pack(">H", len(n)) + n.encode() + struct.pack(">H", len(v)) + v
    b = struct.pack(">HHI", 0x0101, 0x0002, reqid) + b"\x01"
    b += a(0x47, "attributes-charset", "utf-8")
    b += a(0x48, "attributes-natural-language", "en")
    b += a(0x45, "printer-uri", "ipp://%s:631/ipp/print" % HOST)
    b += a(0x49, "document-format", "image/pwg-raster")
    b += b"\x03" + doc
    req = ("POST /ipp/print HTTP/1.1\r\nHost: %s\r\nContent-Type: application/ipp\r\n"
           "Content-Length: %d\r\nConnection: close\r\n\r\n" % (HOST, len(b))).encode() + b
    s = socket.create_connection((HOST, 631), timeout=15)
    s.settimeout(25)
    s.sendall(req)
    r = b""
    try:
        while True:
            c = s.recv(4096)
            if not c:
                break
            r += c
    except socket.timeout:
        pass
    s.close()
    time.sleep(0.7)
    return r.split(b"\r\n")[0].decode("latin-1", "replace")


def run_job(name, spec, reqid):
    W, H, bpp, bpl, dpi, wpt, hpt = spec
    doc = mk_header(W, H, bpp, bpl, dpi, wpt, hpt) + mk_rows(bpl, H)
    http = send_doc(doc, reqid)
    st = status()
    ex = str((st.get("ipp_last_job") or {}).get("extra", ""))
    out = fetch_doc("/lastout")
    return {"name": name, "http": http, "out": out, "extra": ex,
            "sha": hashlib.sha256(out).hexdigest()}


def pcl_of(out):
    def one(pat):
        m = re.search(pat, out)
        return int(m.group(1)) if m else -1
    return {
        "paper": one(rb"\x1b&l(-?\d+)A"),
        "width": one(rb"\x1b\*r(\d+)S"),
        "res": one(rb"\x1b\*t(\d+)R"),
    }


# ---------------------------------------------------------------- 用例矩阵
# 与 V1.1 回归脚本完全一致：前 3 个是 V1.0 逐字节基准，后 8 个是新规格。
BASELINE = [
    ("a4_300_8bpp",     2480, 3507, 8, 2480, 300, 595, 841),
    ("letter_300_8bpp", 2550, 3300, 8, 2550, 300, 612, 792),
    ("a4_300_1bpp",     2480, 3507, 1,  310, 300, 595, 842),
]
ADAPT = [
    ("a4_150dpi",     1240, 1754, 8, 1240, 150,  595, 841),
    ("a4_200dpi",     1654, 2339, 8, 1654, 200,  595, 841),
    ("a4_600dpi",     4960, 7014, 8, 4960, 600,  595, 841),
    ("a4_1200dpi",    1200, 1600, 8, 1200, 1200, 595, 841),
    ("letter_600dpi", 5100, 6600, 8, 5100, 600,  612, 792),
    ("legal_300dpi",  2550, 4200, 8, 2550, 300,  612, 1008),
    ("a5_300dpi",     1748, 2480, 8, 1748, 300,  420, 595),
    ("a4_300_small",   800, 1100, 8,  800, 300,  595, 841),
]


def main():
    st0 = status()
    print("HOST=%s fw_ver=%s media_ext=%s a4_lock=%s printer=%s sim=%s" % (
        HOST, st0.get("fw_ver"), st0.get("media_ext"), st0.get("a4_lock"),
        st0.get("printer_connected"), st0.get("sim")))
    check(st0.get("fw_ver") == "ESP32Print V1.2.1", "固件版本为 V1.2.1", str(st0.get("fw_ver")))
    check(st0.get("a4_lock") == 1, "A4 锁定默认开启", "a4_lock=%s" % st0.get("a4_lock"))

    get("/sim?on=1", 6)
    try:
        # ---------------- A 能力应答两态 ----------------
        print("\n=== A 能力应答（严格 RFC 8010 解析） ===")
        for mode, want_min in ((0, 107), (1, 124)):
            get("/paper?mode=%d" % mode, 6)
            attrs, err = ipp_attrs()
            check(err is None, "media_ext=%d 应答严格解析" % mode,
                  "PARSE_OK %d 项" % len(attrs) if err is None else str(err))
            if err:
                continue
            check(len(attrs) >= want_min, "media_ext=%d 属性项数" % mode,
                  "%d 项（V1.1 基线 94/111）" % len(attrs))
            d = dict(attrs)
            sizes = [v for n, v in attrs if n == "  member:x-dimension"]
            check(21000 in sizes and 29700 in [v for n, v in attrs if n == "  member:y-dimension"],
                  "media_ext=%d 含 A4 21000x29700" % mode, "")
            check("BEGIN-COLLECTION:media-col-default" in d and
                  "END-COLLECTION:media-col-default" in d,
                  "media_ext=%d 含 media-col-default" % mode, "")
            check("END-COLLECTION:media-size" in d,
                  "media_ext=%d media-size 嵌套集合闭合" % mode, "")
            did = str(d.get("printer-device-id", ""))
            check("PAPER:A4" in did, "media_ext=%d 1284 ID 含 PAPER:A4" % mode, did[:70])
            if mode == 0:
                check(b"na_letter" not in repr(attrs).encode(),
                      "默认态不声明 Letter", "")
        get("/paper?mode=0", 6)

        # ---------------- B lock=0 旧语义逐字节回归 ----------------
        print("\n=== B lock=0：V1.0 基准逐字节 + V1.1 八组规格 ===")
        get("/paper?lock=0", 6)
        check(status().get("a4_lock") == 0, "A4 锁定已关闭", "")
        a4_unlocked = None
        for i, (name, *spec) in enumerate(BASELINE):
            r = run_job(name, spec, 0x8100 + i)
            ref_path = os.path.join(BASE, name + ".bin")
            ref = open(ref_path, "rb").read() if os.path.exists(ref_path) else b""
            same = bool(ref) and ref == r["out"]
            check(same, "V1.0 基准 %s 逐字节一致" % name,
                  "out=%d ref=%d sha=%s" % (len(r["out"]), len(ref), r["sha"][:12]))
            if name == "a4_300_8bpp":
                a4_unlocked = r["out"]
        for i, (name, *spec) in enumerate(ADAPT):
            r = run_job(name, spec, 0x8200 + i)
            p = pcl_of(r["out"])
            want_w = int(round(spec[5] * 600 / 72.0))
            # 与 V1.1 原始回归脚本判据完全一致：只看打印范围宽是否吻合纸面
            # 600dpi 几何 + 转换是否完整。「原生铺满」型作业 adapt=false，本来
            # 就没有 v11: 诊断（600dpi、Legal、A5 等），不能把它当必要条件。
            ok = abs(p["width"] - want_w) <= 4 and "convert=OK" in r["extra"]
            mode = "自适应" if "v11:" in r["extra"] else "原生铺满"
            check(ok, "V1.1 新规格 %s 打印范围" % name,
                  "&l%dA *r%dS 期望%d [%s]" % (p["paper"], p["width"], want_w, mode))

        # ---------------- C lock=1 A4 锁定决定性对照 ----------------
        print("\n=== C lock=1：Letter 输入强制 A4，A4 输入不变 ===")
        get("/paper?lock=1", 6)
        check(status().get("a4_lock") == 1, "A4 锁定已开启", "")
        letter = run_job("letter_lock1", BASELINE[1][1:], 0x8300)
        lp = pcl_of(letter["out"])
        check(b"\x1b&l26A" in letter["out"], "Letter 作业输出 A4 页头 ESC&l26A",
              "count=%d" % letter["out"].count(b"\x1b&l26A"))
        check(b"\x1b&l2A" not in letter["out"], "Letter 页头 ESC&l2A 已消失", "")
        check(abs(lp["width"] - 4958) <= 4, "光栅宽按 A4 600dpi 几何",
              "*r%dS（期望≈4958）" % lp["width"])
        check("lock=1" in letter["extra"], "诊断串含 lock=1", "")
        check("code=26" in letter["extra"] and "px=4958x" in letter["extra"],
              "诊断串显示输入 Letter / 输出 A4", letter["extra"][:150])
        check("convert=OK" in letter["extra"], "Letter 作业完整转换", "")

        a4_locked = run_job("a4_lock1", BASELINE[0][1:], 0x8301)
        check(a4_unlocked is not None and a4_locked["out"] == a4_unlocked,
              "A4 作业在 lock=1 下逐字节不变",
              "sha lock1=%s lock0=%s" % (
                  a4_locked["sha"][:12],
                  hashlib.sha256(a4_unlocked).hexdigest()[:12] if a4_unlocked else "-"))
    finally:
        # ---------------- D 现场恢复 ----------------
        print("\n=== D 现场恢复 ===")
        get("/paper?mode=0&lock=1", 6)
        get("/sim?on=0", 6)
        st = status()
        check(st.get("sim") is False, "sim 已恢复 false", "")
        check(st.get("media_ext") == 0 and st.get("a4_lock") == 1,
              "现场开关恢复默认 mode=0 / lock=1",
              "media_ext=%s a4_lock=%s" % (st.get("media_ext"), st.get("a4_lock")))
        print("  最终: fw_ver=%s sta_ip=%s printer=%s usb_scan_count=%s printed_total=%s" % (
            st.get("fw_ver"), st.get("sta_ip"), st.get("printer_connected"),
            st.get("usb_scan_count"), st.get("printed_total")))

    print("\n==== 结论：%s（%d 项失败）====" % ("ALL PASS" if not FAILS else "FAIL", len(FAILS)))
    for f in FAILS:
        print("  FAILED:", f)
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
