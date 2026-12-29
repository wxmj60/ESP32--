#!/usr/bin/env python3
"""R10 决定性对照实验（零耗纸，需先 /sim?on=1）。

回答三个问题：
  Q1  /status 里 media-col=..R. / ..t. 到底是不是 21000 / 29700（A4，1/100mm）？
      做法：构造已知整数的 RFC 8010 集合发给桥，看固件读出的字符串是否吻合。
  Q2  桥按哪一层判纸型？
      做法：故意让 IPP media-col 与 PWG 页头 PageSize 互相冲突，看 extra 的
            v11:paper 跟谁走。
  Q3  客户端声明 A4 却生成 Letter 光栅时，桥侧有无能力纠正？
      由 Q2 结果直接给出结论。

用例：
  P1 media-col=A4(21000x29700) + PWG PageSize=Letter(612x792pt)  -> 复现 WPS 现象
  P2 media-col=Letter(21590x27940) + PWG PageSize=A4(595x842pt)  -> 反向对照

用法：python r10_mediacol_probe.py [HOST]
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
    print("  %-6s %-58s %s" % ("PASS" if cond else "FAIL", label, detail))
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


def mediacol(x, y):
    """RFC 8010 嵌套集合：0x34 beginCollection(vlen=0) / 0x4A memberAttrName /
    0x21 integer / 0x37 endCollection。与固件 ipp_add_coll_int2() 同构。"""
    b = b"\x34" + struct.pack(">H", len("media-col")) + b"media-col" + struct.pack(">H", 0)
    for m, v in (("x-dimension", x), ("y-dimension", y)):
        b += b"\x4a" + struct.pack(">H", 0) + struct.pack(">H", len(m)) + m.encode()
        b += b"\x21" + struct.pack(">H", 0) + struct.pack(">H", 4) + struct.pack(">i", v)
    b += b"\x37" + struct.pack(">H", 0) + struct.pack(">H", 0)
    return b


def mk_header(W, H, dpi, wpt, hpt):
    h = bytearray(1796)
    h[0:9] = b"PwgRaster"
    struct.pack_into(">I", h, 276, dpi)
    struct.pack_into(">I", h, 280, dpi)
    struct.pack_into(">I", h, 352, wpt)   # PageSize[0] in points
    struct.pack_into(">I", h, 356, hpt)   # PageSize[1] in points
    struct.pack_into(">I", h, 372, W)
    struct.pack_into(">I", h, 376, H)
    struct.pack_into(">I", h, 388, 8)     # bpp
    struct.pack_into(">I", h, 392, W)     # bytes-per-line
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


def mk_rows(W, H):
    out = bytearray()
    for a, b, color in ((0, 40, 0x00), (40, 120, 0xFF), (120, H, 0x00)):
        line = enc_line(W, color)
        cnt = b - a
        while cnt > 0:
            n = min(256, cnt)
            out.append(n - 1)
            out += line
            cnt -= n
    return bytes(out)


def build_ipp(reqid, x_dim, y_dim, W, H, wpt, hpt):
    b = struct.pack(">HHI", 0x0101, 0x0002, reqid) + b"\x01"
    b += attr(0x47, "attributes-charset", "utf-8")
    b += attr(0x48, "attributes-natural-language", "en")
    b += attr(0x45, "printer-uri", "ipp://%s:631/ipp/print" % HOST)
    b += attr(0x49, "document-format", "image/pwg-raster")
    b += b"\x02"                                  # job-attributes-tag
    b += mediacol(x_dim, y_dim)
    b += b"\x03"                                  # end-of-attributes
    return b + mk_header(W, H, 300, wpt, hpt) + mk_rows(W, H)


def send_ipp(body):
    head = ("POST /ipp/print HTTP/1.1\r\nHost: %s\r\n"
            "Content-Type: application/ipp\r\nContent-Length: %d\r\n"
            "Connection: close\r\n\r\n" % (HOST, len(body))).encode()
    s = socket.create_connection((HOST, 631), timeout=15)
    s.settimeout(10)
    try:
        s.sendall(head + body)
        buf = b""
        while len(buf) < 8192:
            try:
                chunk = s.recv(4096)
            except socket.timeout:
                break
            if not chunk:
                break
            buf += chunk
            if b"\r\n\r\n" in buf and len(buf) > 200:
                break
    finally:
        s.close()
    return buf


def run_case(label, reqid, x_dim, y_dim, W, H, wpt, hpt, expect_val, expect_pt_letter):
    body = build_ipp(reqid, x_dim, y_dim, W, H, wpt, hpt)
    send_ipp(body)
    time.sleep(1.2)
    d = status()
    a = str(d.get("ipp_job_attrs", ""))
    ex = str((d.get("ipp_last_job") or {}).get("extra", ""))
    print("\n[%s] media-col=%dx%d, PWG PageSize=%dx%dpt" % (label, x_dim, y_dim, wpt, hpt))
    print("  ipp_job_attrs = %s" % a[:260])
    print("  extra         = %s" % ex[:300])
    check(("media-col=%s" % expect_val[0]) in a, label + " x-dimension 值指纹", expect_val[0])
    check(("media-col=%s" % expect_val[1]) in a, label + " y-dimension 值指纹", expect_val[1])
    check("NO_MEDIA_ATTR" not in a, label + " 未误判为无 media 声明")
    has_letter_pt = "v11:paper=612x792pt" in ex
    check(has_letter_pt == expect_pt_letter,
          label + " 桥按 PWG 页头判纸型（而非 IPP media-col）",
          "期望 v11:paper=612x792pt 出现=%s，实际=%s" % (expect_pt_letter, has_letter_pt))
    return a, ex


def main():
    st0 = status()
    print("前置：fw_ver=%s sim=%s a4_lock=%s printer_connected=%s seq=%s" % (
        st0.get("fw_ver"), st0.get("sim"), st0.get("a4_lock"),
        st0.get("printer_connected"), (st0.get("ipp_last_job") or {}).get("seq")))
    if not st0.get("sim"):
        print("  !! 警告：sim=false，本次实验会真实出纸；请先 /sim?on=1")
    print("\n说明：media-col 是 RFC 8010 整数（1/100mm），固件把 4 字节值按可打印字符显示。")
    print("      21000=0x00005208 -> '..R.'   29700=0x00007404 -> '..t.'")
    print("      21590=0x00005456 -> '..TV'  27940=0x00006D24 -> '..m$'")

    # P1: IPP 说 A4，光栅页头说 Letter —— 完全复现 WPS 自动发现条目
    run_case("P1 复现WPS", 9001, 21000, 29700, 510, 660, 612, 792,
             ("..R.", "..t."), True)
    # P2: IPP 说 Letter，光栅页头说 A4 —— 反向对照
    run_case("P2 反向", 9002, 21590, 27940, 496, 701, 595, 842,
             ("..TV", "..m$"), False)

    print("\n" + "=" * 78)
    if FAILS:
        print("结果：FAIL %d 项 -> %s" % (len(FAILS), FAILS))
        return 1
    print("结果：ALL PASS（0 项失败）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
