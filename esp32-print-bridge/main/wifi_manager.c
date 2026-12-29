#include "wifi_manager.h"
#include "nvs_config.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include <string.h>
#include <stdlib.h>

static const char *TAG = "wifi_mgr";

static EventGroupHandle_t s_wifi_evt = NULL;
#define WIFI_STA_CONNECTED_BIT BIT0

// ---------- 断线重连（2026-11-06 修复「一会儿就下线」）----------
// 旧实现在 esp_event 回调里 vTaskDelay(3000) 阻塞系统事件循环，且
// esp_wifi_connect() 的返回值完全没有检查。一旦某次连接请求被底层拒绝
// （AP 重启 / 认证超时 / 射频忙 / DHCP 超时），此后不再产生
// WIFI_EVENT_STA_DISCONNECTED 事件，重连链就彻底断掉：固件仍在跑、USB
// 打印机仍 connected=1，但 WiFi 永久下线且日志一片安静。实测 2026-11-06
// 设备连续运行 22 分钟、ARP 无条目、80/631/9100 全不可达，正是此状态。
// 现在：断开事件只启动一次性定时器（不阻塞事件循环）；另加独立看门狗
// 任务周期性兜底，任何原因造成的静默掉线都能被主动拉回。
static esp_timer_handle_t s_reconn_timer = NULL;
static volatile uint32_t s_last_connect_attempt_ms = 0;
static uint32_t s_connect_fail_count = 0;
// SoftAP 直连诊断快照
static int s_ap_channel = 0;
static int s_ap_dhcp_result = -1;

// ---- STA 稳定性：锁定首次成功关联的 AP（BSSID + 信道）----
// APSTA 只有一颗射频，SoftAP 必须与 STA 工作在同一信道。原配置
// WIFI_CONNECT_AP_BY_SIGNAL 会在每次重连时重新按信号强度挑 BSSID，若挑到
// 另一个信道，Wi-Fi 驱动会强制把 SoftAP 切过去，已关联的热点客户端被集体踢掉
// —— 这就是「热点时有时无、自动退网」，同时 LAN 侧 mDNS/HTTP/IPP 也被打断，
// APP 缓存的地址时通时不通，最终显示「打印机连接异常」。
// 锁定后重连始终回到同一个 AP/信道，射频不再切换；若该 AP 真的消失，
// 连续 6 次握手失败后自动解除锁定、恢复全信道扫描，不会永久失联。
static uint8_t  s_locked_bssid[6] = {0};
static uint8_t  s_locked_channel  = 0;
static bool     s_bssid_locked    = false;
static uint32_t s_disconnect_count = 0;   // 连续「断开且未取得 IP」次数
static int      s_sta_rssi = 0;

bool wifi_manager_is_sta_connected(void);   // 本文件后部实现，供上面的回调使用

static uint32_t wd_now_ms(void)
{ return (uint32_t)(esp_timer_get_time() / 1000); }

// 重连退避：3s -> 6s -> 12s 封顶。避免断线风暴反复打断 APSTA 射频，
// 又不至于像上一版那样用固定 10s 看门狗绕过退避。
static uint32_t reconn_gap_ms(void)
{
    uint32_t d = s_disconnect_count;
    if (d > 2) d = 2;
    return 3000u << d;
}

static void wifi_do_connect(const char *why)
{
    // 沿用上次成功关联的 BSSID + 信道，重连不再触发 SoftAP 信道切换
    if (s_bssid_locked) {
        wifi_config_t cfg = {0};
        if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK) {
            cfg.sta.bssid_set = true;
            memcpy(cfg.sta.bssid, s_locked_bssid, 6);
            cfg.sta.channel = s_locked_channel;
            esp_wifi_set_config(WIFI_IF_STA, &cfg);
        }
    }
    s_last_connect_attempt_ms = wd_now_ms();
    esp_err_t r = esp_wifi_connect();
    if (r != ESP_OK) {
        s_connect_fail_count++;
        ESP_LOGW(TAG, "%s: esp_wifi_connect() 返回 0x%x (累计失败 %u 次)",
                 why, (int)r, (unsigned)s_connect_fail_count);
    } else {
        ESP_LOGI(TAG, "%s: 已发起 WiFi 连接", why);
    }
}

static void reconn_timer_cb(void *arg)
{
    if (!wifi_manager_is_sta_connected()) wifi_do_connect("断线定时器");
}

// 兜底看门狗：即使 DISCONNECTED 事件丢失/连接请求被拒，也能周期性补发。
static void wifi_watchdog_task(void *arg)
{
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        if (wifi_manager_is_sta_connected()) continue;
        // 与一次性定时器共用同一退避节奏，避免 10s 看门狗把退避击穿
        if (wd_now_ms() - s_last_connect_attempt_ms < reconn_gap_ms()) continue;
        wifi_do_connect("看门狗兜底");
    }
}

// STA 状态变化回调（发现服务据此增删网卡广播）
static void (*s_sta_cb)(bool connected, const char *ip) = NULL;

static esp_netif_t *s_ap_netif = NULL;
static esp_netif_t *s_sta_netif = NULL;
static char s_ap_ip[16] = "0.0.0.0";
static char s_sta_ip[16] = "0.0.0.0";
static int  s_ap_start_seen = 0;

// 配置 SoftAP 固定 IP 并（重新）启动 DHCP 服务器。可在 AP_START 事件里
// 与初始化兜底路径重复调用，操作是幂等的。
static void ap_bringup_ip_and_dhcp(void)
{
    if (!s_ap_netif) return;
    esp_netif_ip_info_t ap_fixed = {0};
    ap_fixed.ip.addr      = esp_ip4addr_aton("192.168.4.1");
    ap_fixed.netmask.addr = esp_ip4addr_aton("255.255.255.0");
    ap_fixed.gw.addr      = esp_ip4addr_aton("192.168.4.1");
    esp_netif_dhcps_stop(s_ap_netif);          // 首次调用本就未启动，返回值忽略
    esp_netif_set_ip_info(s_ap_netif, &ap_fixed);
    esp_err_t dhcp_r = esp_netif_dhcps_start(s_ap_netif);
    s_ap_dhcp_result = (int)dhcp_r;
    esp_ip4addr_ntoa(&ap_fixed.ip, s_ap_ip, sizeof(s_ap_ip));
    wifi_config_t ap_cur = {0};
    if (esp_wifi_get_config(WIFI_IF_AP, &ap_cur) == ESP_OK)
        s_ap_channel = ap_cur.ap.channel;
    ESP_LOGI(TAG, "AP 上线: IP=%s DHCPS=%d 配置信道=%d AP_START次数=%d",
             s_ap_ip, (int)dhcp_r, s_ap_channel, s_ap_start_seen);
}

static void wifi_event_handler(void *arg, esp_event_base_t base,
                              int32_t id, void *event_data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        // 【2026-11-06 修复：直连热点连上却拿不到 IP】
        // 旧实现紧跟 esp_wifi_start() 同步调用 esp_netif_dhcps_start()，
        // 但 AP netif 要等 WIFI_EVENT_AP_START 事件才真正 UP，服务虽返回
        // ESP_OK 却没挂到 AP 网卡。实测：客户端二层关联成功(ap_sta=1)、
        // 「已连接 / 信号 100%」，但 DHCP DISCOVER 无响应、Windows 退回
        // 169.254 APIPA、192.168.4.1 的 ARP 恒为 Unreachable。
        // 现在在 AP_START 事件里重新配置 IP 并启动 DHCPS（幂等）。
        s_ap_start_seen++;
        ap_bringup_ip_and_dhcp();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        char ssid[33] = {0}, pass[65] = {0};
        if (nvs_config_get_wifi(ssid, sizeof(ssid), pass, sizeof(pass)) && ssid[0]) {
            ESP_LOGI(TAG, "尝试连接已保存 WiFi: %s", ssid);
            wifi_config_t cfg = {0};
            strncpy((char *)cfg.sta.ssid, ssid, 32);
            strncpy((char *)cfg.sta.password, pass, 64);
            // 阈值放宽为 OPEN，允许路由器协商 WPA2/WPA3 任意方式
            cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
            // 扫描所有信道并按信号强度排序，提高连接成功率
            cfg.sta.scan_method = WIFI_FAST_SCAN;
            cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
            // 兼容 WPA2/WPA3 混合模式路由器（如 TP-LINK 新固件）：
            // 声明支持 PMF(802.11w)，否则认证阶段会被 AP 踢掉(reason=2)
            cfg.sta.pmf_cfg.capable = true;
            cfg.sta.pmf_cfg.required = false;
            // 兼容 WPA3-SAE：启用 H2E/PWE 派生方法，否则部分 WPA3 路由认证失败
            cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
            esp_wifi_set_config(WIFI_IF_STA, &cfg);
            wifi_do_connect("STA_START");
        } else {
            ESP_LOGI(TAG, "无已保存 WiFi，仅 AP 模式（可用配网页添加）");
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        // 二层关联成功（早于 DHCP）。记下真正连上的 AP 与信道，供后续重连锁定。
        wifi_event_sta_connected_t *c = (wifi_event_sta_connected_t *)event_data;
        memcpy(s_locked_bssid, c->bssid, 6);
        s_locked_channel = c->channel;
        s_bssid_locked = true;
        wifi_ap_record_t rec = {0};
        if (esp_wifi_sta_get_ap_info(&rec) == ESP_OK) s_sta_rssi = rec.rssi;
        ESP_LOGI(TAG, "STA 关联 %02X:%02X:%02X:%02X:%02X:%02X 信道=%d RSSI=%d（重连已锁定该 AP）",
                 c->bssid[0], c->bssid[1], c->bssid[2],
                 c->bssid[3], c->bssid[4], c->bssid[5],
                 (int)c->channel, s_sta_rssi);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *ev = (ip_event_got_ip_t *)event_data;
        esp_ip4addr_ntoa(&ev->ip_info.ip, s_sta_ip, sizeof(s_sta_ip));
        xEventGroupSetBits(s_wifi_evt, WIFI_STA_CONNECTED_BIT);
        ESP_LOGI(TAG, "STA 已联网，IP=%s", s_sta_ip);
        if (s_reconn_timer) esp_timer_stop(s_reconn_timer);
        s_connect_fail_count = 0;
        s_disconnect_count = 0;     // 成功拿到 IP，退避归零
        wifi_ap_record_t rec = {0};
        if (esp_wifi_sta_get_ap_info(&rec) == ESP_OK) s_sta_rssi = rec.rssi;
        // STA 连接完成后固件会重新启动 pm，这里再确保一次省电保持关闭。
        esp_wifi_set_ps(WIFI_PS_NONE);
        if (s_sta_cb) s_sta_cb(true, s_sta_ip);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *dis =
            (wifi_event_sta_disconnected_t *)event_data;
        xEventGroupClearBits(s_wifi_evt, WIFI_STA_CONNECTED_BIT);
        s_sta_ip[0] = '\0';
        s_sta_rssi = 0;
        s_disconnect_count++;
        // 锁定的 AP 若已消失（路由器换信道/重启/被替换），连续失败后解除锁定，
        // 恢复全信道扫描重新选 AP，避免永久连不上。
        if (s_disconnect_count >= 6 && s_bssid_locked) {
            s_bssid_locked = false;
            s_disconnect_count = 0;
            wifi_config_t cfg = {0};
            if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK) {
                cfg.sta.bssid_set = false;
                memset(cfg.sta.bssid, 0, 6);
                cfg.sta.channel = 0;
                esp_wifi_set_config(WIFI_IF_STA, &cfg);
            }
            ESP_LOGW(TAG, "锁定 AP 连续 6 次握手失败：解除 BSSID/信道锁定，恢复全信道扫描");
        }
        uint32_t gap = reconn_gap_ms();
        ESP_LOGW(TAG, "STA 断开 reason=%d, 连续断开=%u, %us 后重连%s",
                 (int)dis->reason, (unsigned)s_disconnect_count,
                 (unsigned)(gap / 1000), s_bssid_locked ? "（已锁定 AP）" : "");
        if (s_sta_cb) s_sta_cb(false, NULL);
        // 绝不在 esp_event 回调里 vTaskDelay：会阻塞整个系统事件循环。
        if (s_reconn_timer) {
            esp_timer_stop(s_reconn_timer);
            esp_timer_start_once(s_reconn_timer, (uint64_t)gap * 1000);  // 单位 us
        }
    }
}

void wifi_manager_register_sta_cb(void (*cb)(bool connected, const char *ip))
{
    s_sta_cb = cb;
}

esp_err_t wifi_manager_scan(char *json_buf, size_t json_cap)
{
    if (!json_buf || json_cap == 0) return ESP_ERR_INVALID_ARG;
    json_buf[0] = '\0';
    uint16_t ap_num = 0;
    esp_wifi_scan_start(NULL, true);  // 阻塞扫描（默认参数：主动、全信道）
    esp_wifi_scan_get_ap_num(&ap_num);
    if (ap_num == 0) {
        snprintf(json_buf, json_cap, "[]");
        return ESP_OK;
    }
    if (ap_num > 32) ap_num = 32;
    wifi_ap_record_t *list = calloc(ap_num, sizeof(wifi_ap_record_t));
    if (!list) { snprintf(json_buf, json_cap, "[]"); return ESP_ERR_NO_MEM; }
    esp_wifi_scan_get_ap_records(&ap_num, list);

    // 安全拼接：严格按实际可写字节数推进 off，杜绝 size_t 下溢导致的越界写
    // （周边 AP 多、总长超过缓冲时，旧代码 off 越过 json_cap，随后 json_cap-off 下溢为极大值，
    //  snprintf 把 ']' 写到缓冲区之外 -> 内存越界 -> 设备崩溃重启，页面逐步失活）。
    size_t off = 0, rem = json_cap;
    int w = snprintf(json_buf + off, rem, "[");
    if (!(w > 0 && (size_t)w < rem)) { free(list); return ESP_OK; }
    off += w; rem -= w;

    bool first = true;
    char ssid_san[34];
    for (uint16_t i = 0; i < ap_num; i++) {
        // 去重：相同 SSID 仅保留信号更强者
        bool dup = false;
        for (uint16_t j = 0; j < i; j++) {
            if (strlen((char*)list[j].ssid) && strncmp((char*)list[j].ssid, (char*)list[i].ssid, 32) == 0) {
                dup = true; break;
            }
        }
        if (dup) continue;
        // 净化 SSID：替换引号/反斜杠/控制字符，避免破坏 JSON 字符串
        const char *raw = (const char*)list[i].ssid;
        size_t k = 0;
        for (size_t c = 0; c < 32 && raw[c] && k < sizeof(ssid_san) - 1; c++) {
            char ch = raw[c];
            if (ch == '"' || ch == '\\' || ch < 0x20) ch = '_';
            ssid_san[k++] = ch;
        }
        ssid_san[k] = '\0';

        const char *auth = "OPEN";
        if (list[i].authmode == WIFI_AUTH_WPA_WPA2_PSK) auth = "WPA/WPA2";
        else if (list[i].authmode == WIFI_AUTH_WPA2_PSK) auth = "WPA2";
        else if (list[i].authmode == WIFI_AUTH_WPA3_PSK) auth = "WPA3";
        else if (list[i].authmode == WIFI_AUTH_WPA2_WPA3_PSK) auth = "WPA2/WPA3";
        else if (list[i].authmode == WIFI_AUTH_WEP) auth = "WEP";

        // 剩余空间不足以容纳一条记录时停止，保证 JSON 合法闭合（结尾 ']' 与 '\0' 各占 1 字节）
        if (rem < 8) break;
        int n = snprintf(json_buf + off, rem, "%s{\"ssid\":\"%s\",\"rssi\":%d,\"auth\":\"%s\"}",
                         first ? "" : ",", ssid_san, list[i].rssi, auth);
        if (n < 0) continue;
        if ((size_t)n >= rem) break;   // 本次被截断则停止，避免破坏闭合
        off += n; rem -= n;
        first = false;
    }
    // 结尾闭合（rem 始终 >= 2，可安全写入 ']' + '\0'）
    if (rem >= 2) {
        json_buf[off++] = ']';
        json_buf[off] = '\0';
    } else {
        snprintf(json_buf, json_cap, "[]");
    }
    free(list);
    return ESP_OK;
}

esp_err_t wifi_manager_init(void)
{
    s_wifi_evt = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif  = esp_netif_create_default_wifi_ap();
    // 设置 DHCP 主机名，便于在路由器后台识别本设备（并可供部分系统按名解析）
    esp_netif_set_hostname(s_sta_netif, "esp32-printer");

    // STA 走 DHCP 自动获取 IP（默认开启，免手动指定网段）：
    // 连上路由器后由路由器分配 IP，mDNS/状态页/发现服务均使用该动态 IP，
    // 任意网段(192.168.0.x / 192.168.1.x / 10.x …)均可即插即用。
    // 如需改回静态 IP：先 esp_netif_dhcpc_stop(s_sta_netif); 再 esp_netif_set_ip_info(...) 填入对应网段。
    ESP_LOGI(TAG, "STA 使用 DHCP 获取 IP（免配置适配任意局域网）");

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                       wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                       wifi_event_handler, NULL, NULL));

    // SoftAP：始终开启，用于首次配网
    wifi_config_t ap = {0};
    strncpy((char *)ap.ap.ssid, WIFI_AP_SSID, 31);
    ap.ap.ssid_len = strlen(WIFI_AP_SSID);
    strncpy((char *)ap.ap.password, WIFI_AP_PASS, 63);
    ap.ap.channel = WIFI_AP_CHANNEL;
    ap.ap.max_connection = WIFI_AP_MAX_CONN;
    ap.ap.authmode = (strlen(WIFI_AP_PASS) >= 8) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    // 必须在 esp_wifi_start() 之前就绪：start 会立即触发 WIFI_EVENT_STA_START
    // 以及可能的 DISCONNECTED，若此时定时器/任务尚未创建就会漏掉首次重连。
    {
        const esp_timer_create_args_t targ = {
            .callback = &reconn_timer_cb,
            .arg = NULL,
            .name = "wifi_reconn",
        };
        ESP_ERROR_CHECK(esp_timer_create(&targ, &s_reconn_timer));
        xTaskCreate(wifi_watchdog_task, "wifi_wd", 3072, NULL, 3, NULL);
        ESP_LOGI(TAG, "WiFi 断线重连已启用：3s 定时器 + 10s 看门狗兜底");
    }
    ESP_ERROR_CHECK(esp_wifi_start());

    // AP+STA 并发时必须关闭 WiFi 省电（modem sleep）。
    // 默认 WIFI_PS_MIN_MODEM 会让唯一的射频在 STA 侧周期性休眠（日志
    // "wifi:pm start, type: 1" / listen interval 约 307ms），期间 SoftAP 侧的
    // 单播帧（ARP 应答、TCP SYN-ACK、IPP/HTTP 响应）被大量延迟或丢弃。
    // 表现：局域网(STA)侧一切正常，直连热点的手机/电脑却 ARP 时有时无、
    // ping 超时、631/80/9100 全不可达，最终报「打印机连接异常 / 不支持IPP协议」。
    // 关闭省电后射频常驻，AP 侧稳定可达（代价仅为空闲功耗略升，本设备 USB 常供电）。
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
    ESP_LOGI(TAG, "WiFi 省电已关闭 (WIFI_PS_NONE)，保证 SoftAP 侧单播稳定");

    // AP 的固定 IP 与 DHCP 服务器统一在 WIFI_EVENT_AP_START 事件里配置
    // （见 ap_bringup_ip_and_dhcp）——那里 AP netif 才真正 UP，DHCP 服务
    // 才会挂到正确的网卡上。此处仅作兜底，覆盖 AP_START 早于本段执行的时序。
    ap_bringup_ip_and_dhcp();

    ESP_LOGI(TAG, "SoftAP 已启动: SSID=%s 密码=%s IP=%s (直连请使用静态IP)", WIFI_AP_SSID, WIFI_AP_PASS, s_ap_ip);
    return ESP_OK;
}

void wifi_manager_try_connect(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) return;
    // 手动换网时必须清除旧 AP 的 BSSID/信道锁定，否则新 WiFi 永远连不上。
    s_bssid_locked = false;
    s_locked_channel = 0;
    s_disconnect_count = 0;
    memset(s_locked_bssid, 0, sizeof(s_locked_bssid));
    wifi_config_t cfg = {0};
    strncpy((char *)cfg.sta.ssid, ssid, 32);
    if (pass) strncpy((char *)cfg.sta.password, pass, 64);
    cfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;   // 兼容 WPA2/WPA3 混合模式路由器
    cfg.sta.pmf_cfg.required = false;
    cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH; // 兼容 WPA3-SAE
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    wifi_do_connect("手动配网");
}

bool wifi_manager_is_sta_connected(void)
{
    return (xEventGroupGetBits(s_wifi_evt) & WIFI_STA_CONNECTED_BIT) != 0;
}

const char *wifi_manager_get_ap_ip(void)
{
    return s_ap_ip;
}

const char *wifi_manager_get_sta_ip(void)
{
    return wifi_manager_is_sta_connected() ? s_sta_ip : NULL;
}

int wifi_manager_get_ap_channel(void)
{
    // esp_wifi_get_config 返回的是配置值，实际工作信道需读 STA 当前信道：
    // APSTA 单射频时两者必然相同，故以 STA 的 current_channel 为准。
    uint8_t ch = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    if (esp_wifi_get_channel(&ch, &second) == ESP_OK) return (int)ch;
    return s_ap_channel;
}

int wifi_manager_get_ap_dhcp_result(void)
{
    return s_ap_dhcp_result;
}

int wifi_manager_get_ap_sta_count(void)
{
    wifi_sta_list_t list = {0};
    if (esp_wifi_ap_get_sta_list(&list) != ESP_OK) return -1;
    return (int)list.num;
}

int wifi_manager_get_ap_start_count(void)
{
    return s_ap_start_seen;
}

// ---- STA 链路稳定性诊断（/status 展示）----
int wifi_manager_get_sta_channel(void)
{
    if (!wifi_manager_is_sta_connected()) return 0;
    uint8_t ch = 0;
    wifi_second_chan_t second = WIFI_SECOND_CHAN_NONE;
    if (esp_wifi_get_channel(&ch, &second) == ESP_OK) return (int)ch;
    return (int)s_locked_channel;
}

int wifi_manager_get_sta_rssi(void)
{
    return s_sta_rssi;
}

unsigned wifi_manager_get_sta_disconnects(void)
{
    return (unsigned)s_disconnect_count;
}

bool wifi_manager_is_bssid_locked(void)
{
    return s_bssid_locked;
}
