"""逐像素定位屏显噪点：生成固件同算法参考帧，并解析设备串口 dump 做对比。"""
import io
import math
import os
import re
import sys
import urllib.request
from PIL import Image

URL = "http://img.nsmc.org.cn/CLOUDIMAGE/FY4B/AGRI/THUMBNAIL/FY4B_AGRI_DISK_GCLR.jpg"
UA = {"User-Agent": "ESP32S3-FY4-Clock/2.0", "Referer": "https://www.nsmc.org.cn/"}
W, H, IMG_H = 128, 160, 128
OUT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))


def rgb565_to_rgb(p):
    return ((p >> 11) & 0x1F) << 3, ((p >> 5) & 0x3F) << 2, (p & 0x1F) << 3


def save_png(buf, path, scale=3):
    im = Image.new("RGB", (W, IMG_H))
    im.putdata([rgb565_to_rgb(buf[y * W + x]) for y in range(IMG_H) for x in range(W)])
    im.resize((W * scale, IMG_H * scale), Image.NEAREST).save(path)
    return path


def make_ref():
    data = urllib.request.urlopen(urllib.request.Request(URL, headers=UA), timeout=25).read()
    src = Image.open(io.BytesIO(data)).convert("RGB")
    sw, sh = src.size
    # 与 JPEGDEC 输出一致：RGB565 小端（高 5 位 R、中 6 位 G、低 5 位 B）
    pix = src.load()
    raw = [0] * (sw * sh)
    for y in range(sh):
        for x in range(sw):
            r, g, b = pix[x, y]
            raw[y * sw + x] = ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)

    scale = min(W / sw, IMG_H / sh)
    dw = max(1, round(sw * scale))
    dh = max(1, round(sh * scale))
    ox = (W - dw) // 2
    oy = (IMG_H - dh) // 2
    inv_x, inv_y = sw / dw, sh / dh
    out = [0] * (W * IMG_H)
    for y in range(IMG_H):
        if y < oy or y >= oy + dh:
            continue
        sy0 = max(0, math.floor((y - oy) * inv_y))
        sy1 = min(sh, max(sy0 + 1, math.ceil((y + 1 - oy) * inv_y)))
        for x in range(W):
            if x < ox or x >= ox + dw:
                continue
            sx0 = max(0, math.floor((x - ox) * inv_x))
            sx1 = min(sw, max(sx0 + 1, math.ceil((x + 1 - ox) * inv_x)))
            r = g = b = n = 0
            for sy in range(sy0, sy1):
                row = sy * sw
                for sx in range(sx0, sx1):
                    p = raw[row + sx]
                    r += (p >> 11) & 0x1F
                    g += (p >> 5) & 0x3F
                    b += p & 0x1F
                    n += 1
            out[y * W + x] = ((r // n) << 11) | ((g // n) << 5) | (b // n)
    path = save_png(out, os.path.join(OUT, "diag_ref.png"))
    print("REF", path, "src", sw, sh, "->", dw, dh, "@", ox, oy, "jpeg_bytes", len(data))
    return out


def parse_dump(text):
    buf = [0] * (W * IMG_H)
    found = 0
    for m in re.finditer(r"(?:^|\n)(\d{3}):([0-9A-Fa-f:\s]+?)(?=\n\d{3}:|\n\[DUMP\] END|\Z)", text, re.S):
        y = int(m.group(1))
        hexs = re.sub(r"[^0-9A-Fa-f]", "", m.group(2))
        if len(hexs) != W * 4:
            print("WARN row", y, "hex len", len(hexs))
            continue
        for x in range(W):
            lo = int(hexs[x * 4:x * 4 + 2], 16)
            hi = int(hexs[x * 4 + 2:x * 4 + 4], 16)
            buf[y * W + x] = lo | (hi << 8)
        found += 1
    if found != IMG_H:
        print("WARN rows parsed", found, "expected", IMG_H)
    return buf


if __name__ == "__main__":
    ref = make_ref()
    if len(sys.argv) > 1:
        got = parse_dump(open(sys.argv[1], encoding="utf-8", errors="ignore").read())
        save_png(got, os.path.join(OUT, "diag_device.png"))
        diff = [abs(a - b) for a, b in zip(ref, got)]
        nonzero = sum(1 for d in diff if d > 0)
        big = sum(1 for d in diff if d > 0x1000)
        print("CMP: mean_abs_diff=%.1f nonzero=%d/%d big=%d" %
              (sum(diff) / len(diff), nonzero, len(diff), big))
        # 输出中心 8x8 对比
        print("center ref  :", ["%04X" % ref[64 * W + x] for x in range(60, 68)])
        print("center dev  :", ["%04X" % got[64 * W + x] for x in range(60, 68)])
