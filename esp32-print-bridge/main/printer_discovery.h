#ifndef PRINTER_DISCOVERY_H
#define PRINTER_DISCOVERY_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// 自研轻量 mDNS / DNS-SD 应答器（不依赖 ESP-IDF managed mdns 组件）。
// 在每块网卡上广播打印机服务，使手机/电脑的打印框架（Windows/macOS/Android/iOS）
// 能通过 Bonjour/Avahi 自动“发现”这台 ESP32 打印机。
//
// 广播的服务：
//   _ipp._tcp.local           端口 631  IPP 打印（macOS/Windows/Android/iOS）
//   _pdl-datastream._tcp.local 端口 9100  HP JetDirect 风格 RAW
//   _printer._tcp.local       端口 515  LPD
//   _http._tcp.local          端口 80   配置/打印网页
// 主机名：esp32-printer.local -> 各网卡 IP 的 A 记录

// 启动发现服务（在 AP 接口上广播），并启动后台应答任务
esp_err_t printer_discovery_start(void);

// STA 取得/丢失 IP 时调用：ip 非空则在对应网卡上增广播，NULL 则移除
void printer_discovery_set_sta(const char *ip);

// ---------------- 对外身份模式 ----------------
// mode 0（默认）：通用 IPP Everywhere 身份（WPS/Mopria/系统打印服务已验证可用）。
// mode 1：HP DeskJet 2130 series 身份 —— HP Print Service Plugin 只对 HP 型号
//         显示/打印；手机端 USB OTG 打印已证实其内置 PCL3 渲染管线，网络路径
//         走标准 IPP + PWG Raster，由桥转成 PCL3GUI。切换后立即生效（mDNS
//         TXT/IPP 属性均按当前模式动态生成，无需重启服务）。
void printer_discovery_set_identity_mode(int mode);
int  printer_discovery_get_identity_mode(void);

// 与当前身份模式匹配的 IPP 属性字符串（ipp_server.c 使用，保证 mDNS 与 IPP 一致）
const char *printer_discovery_make_model_str(void);
const char *printer_discovery_device_id_str(void);
const char *printer_discovery_printer_name_str(void);

// 最近收到的 mDNS 查询名（诊断：观察 HP Print Service/Mopria 到底在查什么）。
// 按从新到旧填充 out[0..max-1]（每条最长 63 字符），返回实际条数。
int printer_discovery_recent_queries(char out[][64], int max);

// QU/legacy 单播应答累计次数（诊断：>0 说明手机查询已被单播应答回达）
uint32_t printer_discovery_unicast_responses(void);

#ifdef __cplusplus
}
#endif

#endif // PRINTER_DISCOVERY_H
