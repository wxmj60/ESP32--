#ifndef WIFI_MANAGER_H
#define WIFI_MANAGER_H

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// 双模 WiFi：
//  - 始终启动 SoftAP（ESP32-Printer / print1234），保证任意时刻都能连上做配网；
//  - 若 NVS 中已保存凭据，则以 STA 模式加入用户网络，打印机随之暴露在局域网。

#define WIFI_AP_SSID   "ESP32-Printer"
#define WIFI_AP_PASS   "print1234"     // 至少 8 位才能用 WPA2
// 【2026-11-06 修复：直连热点连上但拿不到 IP】
// AP+STA 双模共用一颗射频。硬编码信道 1 而路由器在信道 6 时，AP 的
// beacon/单播与 STA 的实际工作信道错位，客户端显示「已连接、信号 100%」
// 却收不到 DHCP Offer、ARP 也 Unreachable。设为 0 由 IDF 自动跟随 STA 信道。
#define WIFI_AP_CHANNEL 0
#define WIFI_AP_MAX_CONN 4

// 初始化 AP+STA、注册事件回调、按已存凭据尝试联网
esp_err_t wifi_manager_init(void);

// 主动（重）连接指定 WiFi（配网接口调用）
void wifi_manager_try_connect(const char *ssid, const char *pass);

// 注册 STA 状态变化回调（联网成功/丢失时通知，用于发现服务增删网卡）
// cb(connected=true, ip) 表示取得 IP；cb(connected=false, NULL) 表示断开
void wifi_manager_register_sta_cb(void (*cb)(bool connected, const char *ip));

// 触发一次主动扫描，返回附近 WiFi 列表的 JSON（[{"ssid","rssi","auth"},...]）
// 注意：扫描为阻塞式，约 2~4 秒；json_buf 由调用方提供。返回 ESP_OK 表示已写入。
esp_err_t wifi_manager_scan(char *json_buf, size_t json_cap);

// STA 是否已连上用户网络并取得 IP
bool wifi_manager_is_sta_connected(void);

// 获取 AP 的 IP（通常为 192.168.4.1）
const char *wifi_manager_get_ap_ip(void);

// 获取 STA 的 IP（未连接返回 NULL）
const char *wifi_manager_get_sta_ip(void);

// ---- SoftAP 直连诊断（/status 展示）----
int      wifi_manager_get_ap_channel(void);   // AP 实际工作信道
int      wifi_manager_get_ap_dhcp_result(void); // esp_netif_dhcps_start() 返回值
int      wifi_manager_get_ap_sta_count(void);  // 当前关联的直连客户端数
int      wifi_manager_get_ap_start_count(void); // WIFI_EVENT_AP_START 触发次数

// ---- STA 链路稳定性诊断（/status 展示）----
int      wifi_manager_get_sta_channel(void);      // STA 实际工作信道（APSTA 下 AP 同信道）
int      wifi_manager_get_sta_rssi(void);         // 最近一次关联的信号强度 dBm
unsigned wifi_manager_get_sta_disconnects(void);  // 连续「断开且未取得 IP」次数
bool     wifi_manager_is_bssid_locked(void);     // 重连是否锁定在固定 AP/信道

#ifdef __cplusplus
}
#endif

#endif // WIFI_MANAGER_H
