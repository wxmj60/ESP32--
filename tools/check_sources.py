#!/usr/bin/env python3
"""检查固件中使用的 FY-4B 云图直链是否实时可用。"""
import urllib.request
import datetime

BASE = "http://img.nsmc.org.cn/CLOUDIMAGE/FY4B/AGRI/THUMBNAIL"
TARGETS = [
    ("全圆盘真彩", f"{BASE}/FY4B_AGRI_DISK_GCLR.jpg"),
]
HEADERS = {
    "User-Agent": "ESP32S3-FY4-Clock/2.0",
    "Referer": "https://www.nsmc.org.cn/",
}

for name, url in TARGETS:
    try:
        req = urllib.request.Request(url, headers=HEADERS, method="HEAD")
        with urllib.request.urlopen(req, timeout=12) as r:
            lm = r.headers.get("Last-Modified", "-")
            size = int(r.headers.get("Content-Length", 0))
            print(f"[OK] {name}: {size/1024:.1f} KB | {lm} | {url}")
    except Exception as e:
        print(f"[FAIL] {name}: {e} | {url}")
