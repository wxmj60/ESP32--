#!/usr/bin/env python3
"""R10 现场取证轮询：记录每次 Print-Job 的 ipp_job_attrs / 页头 / 请求形态。

在 sim=true（零耗纸）时后台运行；用户依次用 WPS 自动发现条目与 Mopria
手填条目各打一页，本脚本把每次变化追加到 r10_capture.jsonl，避免
ipp_job_attrs 只保留最近一次作业而丢失第一条记录。

用法：python r10_capture.py [HOST] [DURATION_SEC]
"""
import json
import sys
import time
import datetime
import urllib.request

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.102"
DURATION = int(sys.argv[2]) if len(sys.argv) > 2 else 600
OUT = "release/ESP32Print_V1.2.2/r10_capture.jsonl"


def fetch():
    with urllib.request.urlopen("http://%s/status" % HOST, timeout=5) as r:
        return json.loads(r.read().decode("utf-8", "replace"))


def summarize(d):
    j = d.get("ipp_last_job") or {}
    ex = str(j.get("extra", ""))
    hdr = ""
    for tok in ex.split(";"):
        if tok.startswith("hdr="):
            hdr = tok
            break
    return {
        "ts": datetime.datetime.now().isoformat(timespec="seconds"),
        "seq": j.get("seq"),
        "ipp_job_attrs": d.get("ipp_job_attrs", ""),
        "hdr": hdr,
        "paper_lock": d.get("a4_lock"),
        "sim": d.get("sim"),
        "fw_ver": d.get("fw_ver"),
        "out_src": d.get("out_src"),
        "ipp_http_last": str(d.get("ipp_http", "")).split(" | ")[-1][:180],
        "extra": ex[:400],
    }


def main():
    print("R10 取证轮询启动 HOST=%s 持续 %d 秒 -> %s" % (HOST, DURATION, OUT), flush=True)
    open(OUT, "w", encoding="utf-8").close()
    try:
        st0 = fetch()
        r0 = summarize(st0)
        r0["note"] = "BASELINE"
        with open(OUT, "a", encoding="utf-8") as f:
            f.write(json.dumps(r0, ensure_ascii=False) + "\n")
        print("BASELINE seq=%s attrs=%r sim=%s" % (r0["seq"], r0["ipp_job_attrs"], r0["sim"]), flush=True)
    except Exception as e:
        print("初始读取失败: %s" % e, flush=True)

    last = None
    t0 = time.time()
    while time.time() - t0 < DURATION:
        try:
            d = fetch()
            r = summarize(d)
            key = (r["seq"], r["ipp_job_attrs"], r["hdr"])
            if key != last:
                if last is not None:   # 忽略启动后的第一条重复基线
                    with open(OUT, "a", encoding="utf-8") as f:
                        f.write(json.dumps(r, ensure_ascii=False) + "\n")
                    print("[CHANGE] seq=%s attrs=%s hdr=%s" % (
                        r["seq"], r["ipp_job_attrs"][:160], r["hdr"][:80]), flush=True)
                last = key
        except Exception as e:
            print("轮询异常(忽略): %s" % e, flush=True)
        time.sleep(1.5)
    print("R10 取证轮询结束，共运行 %d 秒" % DURATION, flush=True)


if __name__ == "__main__":
    main()
