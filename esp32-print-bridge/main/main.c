#include "nvs_config.h"
#include "print_bridge.h"
#include "usb_printer_host.h"
#include "wifi_manager.h"
#include "net_print.h"
#include "bt_spp.h"
#include "printer_discovery.h"
#include "ipp_server.h"
#include "lpd_server.h"
#include "wsd_server.h"
#include "snmp_responder.h"
#include "esp_log.h"

static const char *TAG = "print_bridge_main";

// STA 联网状态变化：发现服务据此在对应网卡上增删打印机广播
static void on_sta_change(bool connected, const char *ip)
{
    printer_discovery_set_sta(connected ? ip : NULL);
    wsd_set_sta(connected ? ip : NULL);
}

void app_main(void)
{
    esp_log_level_set("*", ESP_LOG_INFO);
    ESP_LOGI(TAG, "=== ESP32-S3 无线打印桥 启动 ===");

    // 1) NVS（保存 WiFi 凭据等）
    ESP_ERROR_CHECK(nvs_config_init());

    // 2) 打印桥（环形缓冲 + 消费任务）
    ESP_ERROR_CHECK(print_bridge_init());

    // 3) USB Host 打印机驱动
    ESP_ERROR_CHECK(usb_printer_host_init());
#ifdef CONFIG_BOARD_DEVKITC1_V11
    ESP_LOGI(TAG, "板型=DevKitC-1 v1.1：请将 GPIO19/20(D-/D+) 各串 22Ω 接到外接 USB-A 母座，"
                  "母座 VBUS 接板载 5V，打印机用 A->B 线直连（勿经 Type-C Hub）");
#elif defined(CONFIG_BOARD_DUALTYPEC_OTG)
    ESP_LOGI(TAG, "板型=双Type-C N16R8(DevKitC-1 克隆)：本板只有 IN-OUT 焊盘(已短接)，"
                  "它把板载 5V 引到 OTG 口 VBUS，使 OTG 口可作 USB Host；USB-OTG 数据线默认连通(本板无此焊盘)。"
                  "用 CH343 那颗 Type-C 供电/烧录/日志；DJ2130 用 Type-C->B 线直连另一颗 OTG Type-C，或经 USB Hub 接入。"
                  "若板子重启后打印机未出现，请把打印机/Hub 从 OTG 口拔插一次以触发重新枚举。");
#endif

    // 4) 双模 WiFi（SoftAP + STA）
    ESP_ERROR_CHECK(wifi_manager_init());

    // 5) 打印机发现服务（mDNS/DNS-SD + WSD）：让手机/电脑原生发现本打印机
    wifi_manager_register_sta_cb(on_sta_change);
    printer_discovery_start();
    wsd_discovery_start();
    if (wifi_manager_is_sta_connected()) {
        printer_discovery_set_sta(wifi_manager_get_sta_ip());
        wsd_set_sta(wifi_manager_get_sta_ip());
    }

    // 6) 打印协议服务：IPP(631)/LPD(515)/RAW(9100) 供各系统“添加打印机”
    ESP_ERROR_CHECK(ipp_server_start());
    ESP_ERROR_CHECK(lpd_server_start());

    // 7) 网络打印服务（HTTP 配网/打印页 + TCP/9100）
    ESP_ERROR_CHECK(net_print_start());

    // 7.5) SNMP 应答器（UDP 161）：让 Windows 标准 TCP/IP 端口状态轮询得到“就绪”，
    // 消除「打印机状态错误、无法打印测试页」
    snmp_responder_start();

    // 8) 蓝牙 BLE 打印服务（手机 BLE 直连发数据）
    // 【2026-11-06 紧急修复：上电约 1.8s 必现软件复位，AP/STA 全部起不来】
    // 串口实测：BLE_INIT 输出后立刻
    //   assert failed: vQueueDelete queue.c:2355 (pxQueue) → Rebooting...
    // backtrace 经 addr2line 定位到 bt/common/osi/thread.c:253
    // (xTaskCreatePinnedToCore 失败后的 _err 清理路径对空队列句柄调用 vQueueDelete)
    // ← BTU_StartUp / config_save，即 esp_bluedroid_enable() 内部。
    // 本板内部 DRAM 约 283 KiB，WiFi APSTA + USB Host + mDNS(12K)/httpd(8K) 任务栈
    // 已占大半，Bluedroid 再起多个任务栈时创建失败，IDF 的清理代码反而把整机带崩。
    // 当前主线是 WiFi/Mopria 无线打印，BLE 串口非必需：暂不初始化 BT 控制器，
    // 既根除 bootloop，也省下 Bluedroid 的内部 DRAM 占用，APSTA 更稳。
    // bt_spp_is_connected() 仅返回静态标志，未初始化时恒为 false，/status 安全。
    // 恢复条件：查清 BT 线程创建失败根因并验证后再重新启用本行。
    ESP_LOGW(TAG, "BLE 打印服务暂未启用（规避 Bluedroid 启动断言 / bootloop）");
    // ESP_ERROR_CHECK(bt_spp_init());

    ESP_LOGI(TAG, "全部模块启动完成。");
    ESP_LOGI(TAG, "配网/打印页：连接热点 %s 后访问 http://%s/", WIFI_AP_SSID, wifi_manager_get_ap_ip());
    ESP_LOGI(TAG, "局域网打印机发现：mDNS esp32-printer.local + WSD(3702)（IPP/LPD/RAW/WSD 均已开启）");
    ESP_LOGI(TAG, "Windows 添加：设置->打印机->手动 TCP/IP 地址填 LAN IP -> RAW 9100 -> HP DeskJet 2130 驱动");
    ESP_LOGI(TAG, "SNMP 应答器(UDP 161)已开启：Windows 标准 TCP/IP 端口状态轮询将得到“就绪”，消除“打印机状态错误”。若仍报错可在添加端口时取消勾选“SNMP 状态已启用”。");
}
