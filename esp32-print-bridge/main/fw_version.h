// ESP32Print 固件版本标识。
// V1.0 为 2026-11-07 字节级冻结的「多页修复稳定版」，当时固件内无版本字段，
// 通过 release/ESP32Print_V1.0/manifest.json 的 SHA256 识别。
// 自 V1.1 起 /status 增加 fw_ver，便于现场确认运行的版本。
// V1.2：桥侧修复 A4 渲染错配——补 media-col-default 集合 + 1284 ID PAPER:A4，
// 并新增「A4 锁定」开关（默认开），非 A4 输入也按 A4 打印范围输出。
// V1.2.1：USB Host 自愈加固（不改变任何打印/渲染语义）——
//   ① root port 电源循环检查返回值并强制重新上电，失败重试且暴露错误码；
//   ② 总线完全为空且曾连上过打印机时，允许有限次运行时掉线自愈；
//   ③ 连续 ESP_ERR_NOT_FOUND(263) 时立即清除假在线状态并请求重枚举。
//   /status 新增 bus_pwr_fail / bus_pwr_err / offline_resets 三个诊断字段。
// V1.2.2：新增 IPP job template 属性诊断（不改变任何打印/渲染语义）——
//   抓取 Print-Job 请求里的属性名与 media*/PageSize/resolution 等可读值，
//   经 /status 的 ipp_job_attrs 暴露，用于查实客户端是否在 IPP 层声明纸型。
//   覆盖 chunked 与非 chunked 两条请求路径；属性段此前被整体丢弃。
#ifndef ESP32PRINT_FW_VERSION_H
#define ESP32PRINT_FW_VERSION_H

#define ESP32PRINT_PRODUCT   "ESP32Print"
#define ESP32PRINT_VER_MAJOR 1
#define ESP32PRINT_VER_MINOR 2
#define ESP32PRINT_VER_PATCH 2
#define ESP32PRINT_VERSION   "V1.2.2"
#define ESP32PRINT_FW_VER    "ESP32Print V1.2.2"

#endif // ESP32PRINT_FW_VERSION_H
