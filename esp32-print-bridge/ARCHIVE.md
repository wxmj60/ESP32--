# ESP32 Print USB2Wireless 无线打印机桥（DJ2130）· 归档说明

将有线 USB 打印机（目标机型 HP DeskJet 2130 / DJ2130）接入无线：ESP32-S3 作为 USB Host，提供 WiFi（Web 页 / RAW 9100 / IPP 631 / LPD 515 / mDNS / AirPrint）与蓝牙 SPP 入口，让电脑和安卓手机（含 Office / WPS）直接打印。完整说明见 [`README.md`](README.md)。

## 归档内容

| 路径 | 说明 |
|---|---|
| `main/` | ESP-IDF 固件源码（USB Host、IPP/LPD/WSD/SNMP/SSE/NVS/WiFi/蓝牙） |
| `android/` | Android 客户端工程（Kotlin） |
| `pc_client/` | PC 端测试客户端 |
| `ref/` | HPLIP PCL3GUI 参考实现（授权参考源码） |
| `release/` | V1.0 / V1.1 / V1.2 / V1.2.1 / V1.2.2 发布固件（bootloader、partition-table、应用 bin、manifest） |
| `docs/` | AVD 打印服务诊断报告、双通道打印等价验证报告、日常打印操作卡、项目收尾归档 |

## 未入仓内容

- `build/` 下约 180 MB 的 ESP-IDF 编译产物
- 临时诊断日志、抓包 XML、测试截图与中间 bin 文件
- 含明文 WiFi 凭据的 Windows WLAN 配置文件（`ap_profile.xml`、`esp32_printer_profile.xml`）

## 编译与运行

```bash
cd esp32-print-bridge
idf.py set-target esp32s3
idf.py menuconfig   # 选择板型、配置 WiFi
idf.py build flash monitor
```

默认 SoftAP 为 `ESP32-Printer / print1234`（仅用于本地配网，可在 `menuconfig` 中修改）。硬件接线与跳线说明见 `README.md` 第 1 节。
