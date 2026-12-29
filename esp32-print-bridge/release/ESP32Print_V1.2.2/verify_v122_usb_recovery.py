#!/usr/bin/env python3
"""ESP32Print V1.2.2 USB 自愈专项验收（不耗纸，但会真实触发一次 root port 电源循环）。

用法：python verify_v121_usb_recovery.py [host]

背景：2026-11-08 现场故障 —— 手动 /busreset 之后整条 USB 总线（含 HUB）从 3 个
设备变成 0 个且再也不回来，只能整机硬复位。V1.2.2 修复了 POWER_ON 失败无人兜底、
以及开机自愈把「总线全空」排除在外这两个问题。本脚本复现该操作路径并验收。

判据：
  1) /status 版本为 V1.2.2，且含 bus_pwr_fail / bus_pwr_err / offline_resets 新字段；
  2) /busreset 后 20 秒内打印机重新枚举（usb_devices>=3、清单含 03F0:E111）；
  3) POWER_ON 成功：bus_pwr_fail 不增加、bus_pwr_err 保持 0；
  4) 恢复后 printer_connected=true 且 /wake 返回 ok:true。
注意：脚本会短暂断开 USB 总线约 1 秒，期间不要提交打印作业。
"""
import json
import sys
import time
import urllib.request

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.0.102"
FAILS = []


def get(path, timeout=8):
    with urllib.request.urlopen("http://%s%s" % (HOST, path), timeout=timeout) as r:
        return r.read().decode("utf-8", "replace")


def status():
    return json.loads(get("/status", 6))


def check(cond, label, detail=""):
    print("  %-6s %-50s %s" % ("PASS" if cond else "FAIL", label, detail))
    if not cond:
        FAILS.append(label)


def main():
    print("HOST=%s" % HOST)
    st = status()
    print("初始: fw_ver=%s printer=%s usb_devices=%s list=%s bus_reset=%s" % (
        st.get("fw_ver"), st.get("printer_connected"), st.get("usb_devices"),
        st.get("usb_dev_list"), st.get("bus_reset")))

    check(st.get("fw_ver") == "ESP32Print V1.2.2", "固件版本为 V1.2.2",
          str(st.get("fw_ver")))
    for key in ("bus_pwr_fail", "bus_pwr_err", "offline_resets"):
        check(key in st, "/status 含新增字段 %s" % key, str(st.get(key)))

    before = {
        "bus_reset": st.get("bus_reset", 0),
        "bus_pwr_fail": st.get("bus_pwr_fail", 0),
        "offline_resets": st.get("offline_resets", 0),
    }

    print("\n--- 触发 /busreset ---")
    print(get("/busreset", 10))

    recovered = None
    for i in range(20):
        time.sleep(1)
        cur = status()
        if cur.get("printer_connected") and cur.get("usb_devices", 0) >= 3 \
                and "03F0:E111" in cur.get("usb_dev_list", ""):
            recovered = (i + 1, cur)
            break
    print("恢复耗时: %s 秒" % (recovered[0] if recovered else ">20（未恢复）"))

    final = status()
    print("最终: printer=%s usb_devices=%s list=%s bus_reset=%s "
          "bus_pwr_fail=%s bus_pwr_err=%s offline_resets=%s" % (
              final.get("printer_connected"), final.get("usb_devices"),
              final.get("usb_dev_list"), final.get("bus_reset"),
              final.get("bus_pwr_fail"), final.get("bus_pwr_err"),
              final.get("offline_resets")))
    print()

    check(recovered is not None, "busreset 后打印机自动重新枚举",
          "%s 秒" % (recovered[0] if recovered else "超时"))
    check(final.get("printer_connected") is True, "printer_connected 恢复 true")
    check(final.get("usb_devices", 0) >= 3, "USB 总线设备数恢复 >=3",
          str(final.get("usb_devices")))
    check("03F0:E111" in final.get("usb_dev_list", ""), "清单含打印机 03F0:E111")
    check(final.get("bus_reset", 0) > before["bus_reset"], "bus_reset 计数递增",
          "%s -> %s" % (before["bus_reset"], final.get("bus_reset")))
    check(final.get("bus_pwr_fail", 0) == before["bus_pwr_fail"],
          "POWER_ON 未失败（bus_pwr_fail 不增）",
          "%s -> %s" % (before["bus_pwr_fail"], final.get("bus_pwr_fail")))
    check(final.get("bus_pwr_err", 0) == 0, "bus_pwr_err 为 0",
          str(final.get("bus_pwr_err")))
    check(final.get("offline_resets", 0) == before["offline_resets"],
          "未触发掉线自愈兜底（一次电源循环即恢复）",
          "%s -> %s" % (before["offline_resets"], final.get("offline_resets")))

    wake = get("/wake", 12)
    print("  /wake -> %s" % wake)
    try:
        check(json.loads(wake).get("ok") is True, "/wake bulk OUT 可用", wake)
    except Exception as exc:  # noqa: BLE001
        check(False, "/wake bulk OUT 可用", str(exc))

    print("\n结果: %s（%d 项失败）" % ("ALL PASS" if not FAILS else "FAIL", len(FAILS)))
    return 1 if FAILS else 0


if __name__ == "__main__":
    sys.exit(main())
