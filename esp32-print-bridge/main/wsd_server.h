#ifndef WSD_SERVER_H
#define WSD_SERVER_H

#include "esp_err.h"
#include "esp_http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * wsd_server — Web Services on Devices (WS-Discovery) 发现器 + 最小化 WSD 打印服务
 *
 * 目的：
 *  - 让 Windows “添加打印机”向导通过 WS-Discovery（239.255.255.250:3702）自动“看到”
 *    这台 ESP32 打印机（Windows 原生只认 WSD，不认 mDNS/Bonjour）。
 *  - 提供 HTTP 设备元数据页（/wsd/metadata），供 Windows 抓取设备信息。
 *  - 在 WSD 端口上实现“尽力而为”的 WSD 打印服务（/wsd/print）：接收 CreateJob/
 *    SendDocument 等 SOAP，把文档（base64 内联或 MTOM 二进制）提取后转发给打印桥(USB)。
 *    这样即便用户走 WSD 自动发现的端口，也能真正出纸。
 *
 * 说明：WSD 打印服务为实验性实现，需在真实 Windows 上验证；若 WSD 路径异常，
 * 既有的 TCP/IP(RAW 9100)/IPP(631) 透传路径始终可用且最可靠。
 */

// 启动 WSD 发现（UDP 3702，绑定 AP 接口并启动应答/公告任务）
esp_err_t wsd_discovery_start(void);

// STA 取得/丢失 IP 时调用：ip 非空则在对应网卡上加入多播组，NULL 则移除
void wsd_set_sta(const char *ip);

// HTTP 设备元数据页（供 Windows 抓取）
esp_err_t wsd_metadata_handler(httpd_req_t *req);

// WSD Discovery Proxy 稳定端点（HTTP POST SOAP Probe -> ProbeMatches）
// 路径 /StableWSDiscoveryEndpoint/schemas-xmlsoap-org_ws_2005_04_discovery
esp_err_t wsd_probe_http_handler(httpd_req_t *req);

// HTTP WSD 打印服务（接收 SOAP 打印请求）
esp_err_t wsd_print_handler(httpd_req_t *req);

#ifdef __cplusplus
}
#endif

#endif // WSD_SERVER_H
