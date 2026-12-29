#!/usr/bin/env python3
"""ESP32Print V1.2.2 专项验收：Print-Job 的 job template 属性诊断捕获。

目的：验证 /status 的 ipp_job_attrs 能如实反映客户端在 IPP 层声明的纸型，
并且 chunked 与非 chunked 两条请求路径都能抓到（WPS 自动发现条目走 chunked）。

四个用例：
  A 非 chunked + media=iso_a4_210x297mm  -> 应读到该值
  B 非 chunked + media=na_letter_8.5x11in -> 应读到该值
  C 非 chunked + 完全不带 media 属性      -> 应以 NO_MEDIA_ATTR 结尾
  D chunked    + media=iso_a4_210x297mm  -> 应读到该值（关键：覆盖 WPS 路径）

零耗纸：调用方需先开 /sim?on=1；本脚本自身不切换 sim。
用法：python verify_v122_job_attrs.py [HOST]
"""
import json
import socket
import struct
import sys
import time
import urllib.request

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.102"
FAILS = []


def check(cond, label, detail=""):
    print("  %-6s %-56s %s" % ("PASS" if cond else "FAIL", label, detail))
    if not cond:
        FAILS.append(label)


def get(path, timeout=8):
    with urllib.request.urlopen("http://%s%s" % (HOST, path), timeout=timeout) as r:
        return r.read()


def status():
    return json.loads(get("/status", 6).decode("utf-8", "replace"))


def attr(tag, name, value):
    v = value.encode() if isinstance(value, str) else value
    return (bytes([tag]) + struct.pack(">H", len(name)) + name.encode()
            + struct.pack(">H", len(v)) + v)


# PWG Raster 构造器与 verify_v122_regression.py 完全一致（已验证可让桥正常接收）。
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


def mk_rows(line_len, H):
    """256 行、中间一段彩色带的合法 PWG PackBits 扫描行。"""
    out = bytearray()
    ranges = [(0, 40, 0x00), (40, 120, 0xFF), (120, H, 0x00)]
    for a, b, color in ranges:
        line = enc_line(line_len, color)
        cnt = b - a
        while cnt > 0:
            n = min(256, cnt)
            out.append(n - 1)
            out += line
            cnt -= n
    return bytes(out)


def mk_doc(W=256, H=256):
    return mk_header(W, H, 8, W, 300, 595, 842) + mk_rows(W, H)


def build_ipp(reqid, media=None):
    b = struct.pack(">HHI", 0x0101, 0x0002, reqid) + b"\x01"
    b += attr(0x47, "attributes-charset", "utf-8")
    b += attr(0x48, "attributes-natural-language", "en")
    b += attr(0x45, "printer-uri", "ipp://%s:631/ipp/print" % HOST)
    b += attr(0x49, "document-format", "image/pwg-raster")
    if media is not None:
        b += b"\x02"                                   # job-attributes-tag
        b += attr(0x44, "media", media)                 # keyword
    b += b"\x03"                                       # end-of-attributes
    return b + mk_doc()


def send_ipp(body, chunked=False):
    doc = body
    if chunked:
        # 第一个 chunk 必须含完整 IPP 属性段 + end-of-attributes + 部分文档，
        # 与 WPS 自动发现条目的 chunked 行为一致。
        cut = doc.find(b"\x03")
        cut = cut + 1 if cut >= 0 else min(256, len(doc))
        split = cut + 512
        parts = [doc[:split], doc[split:]]
        chunks = b""
        for p in parts:
            if p:
                chunks += ("%X\r\n" % len(p)).encode() + p + b"\r\n"
        chunks += b"0\r\n\r\n"
        head = ("POST /ipp/print HTTP/1.1\r\nHost: %s\r\nContent-Type: application/ipp\r\n"
                "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n" % HOST).encode()
        payload = head + chunks
    else:
        head = ("POST /ipp/print HTTP/1.1\r\nHost: %s\r\nContent-Type: application/ipp\r\n"
                "Content-Length: %d\r\nConnection: close\r\n\r\n" % (HOST, len(doc))).encode()
        payload = head + doc
    s = socket.create_connection((HOST, 631), timeout=15)
    s.settimeout(20)
    s.sendall(payload)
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
    time.sleep(1.0)
    return resp.split(b"\r\n")[0].decode("latin-1", "replace")


def main():
    print("HOST=%s  V1.2.2 job-attrs 专项验收" % HOST)
    st = status()
    print("初始: fw_ver=%s sim=%s a4_lock=%s printer=%s" % (
        st.get("fw_ver"), st.get("sim"), st.get("a4_lock"), st.get("printer_connected")))
    check(st.get("fw_ver") == "ESP32Print V1.2.2", "固件版本为 V1.2.2", str(st.get("fw_ver")))
    check("ipp_job_attrs" in st, "/status 含 ipp_job_attrs 字段", "")
    check(st.get("sim") is True, "零耗纸模拟已开启（不出纸）", str(st.get("sim")))

    cases = [
        ("A 非chunked + A4 media",     "iso_a4_210x297mm",   False, "media=iso_a4_210x297mm"),
        ("B 非chunked + Letter media", "na_letter_8.5x11in", False, "media=na_letter_8.5x11in"),
        ("C 非chunked + 无 media",     None,                  False, "NO_MEDIA_ATTR"),
        ("D chunked + A4 media",       "iso_a4_210x297mm",   True,  "media=iso_a4_210x297mm"),
    ]
    for i, (name, media, chunked, expect) in enumerate(cases):
        print("\n--- %s ---" % name)
        http = send_ipp(build_ipp(9100 + i, media), chunked=chunked)
        st = status()
        got = str(st.get("ipp_job_attrs", ""))
        print("  HTTP : %s" % http[:80])
        print("  attrs: %s" % got[:400])
        check(expect in got, "捕获到 %s" % expect, got[:220])
        if media is None:
            check("media=" not in got, "无 media 属性时不含 media=", got[:220])
        else:
            check("NO_MEDIA_ATTR" not in got, "有 media 时不误报 NO_MEDIA_ATTR", got[:220])
        ex = str((st.get("ipp_last_job") or {}).get("extra", ""))
        check("mode=PWG" in ex or "hdr=" in ex, "作业已被桥正常接收", ex[:160])

    print("\n================ 结果 ================")
    print("FAILS = %d" % len(FAILS))
    for f in FAILS:
        print("  - " + f)
    print("ALL PASS" if not FAILS else "SOME FAILED")
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
