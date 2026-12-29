#include <string.h>
#include <ctype.h>
#include "usb_printer_host.h"
#include "print_bridge.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_intr_alloc.h"
#include "driver/gpio.h"
#include "usb/usb_host.h"
#include "usb/usb_helpers.h"

// ZLP（零长度包）：当一次 Bulk-OUT 的长度恰为端点 MPS 的整数倍时，
// 必须额外发送一个 ZLP，打印机才能正确判定“本次写操作结束”，否则会因
// 一直在等短包而卡住。参考 WARMW00D/ESP32-S3-PrintServer 的 auto-ZLP 思路。
// 某些 IDF 版本未导出该宏，这里兜底定义为 0x01（与官方一致）。
#ifndef USB_TRANSFER_FLAG_ZERO_PACK
#define USB_TRANSFER_FLAG_ZERO_PACK 0x01
#endif

// 部分 ESP-IDF 版本未在头文件导出该常量，这里兜底定义
#ifndef USB_CLASS_PRINTER
#define USB_CLASS_PRINTER 0x07
#endif

// 默认关闭 USB 字符串描述符读取。HP DeskJet 2130 这类挂在 USB Hub 后的多配置 MFP，
// 其 GET_DESCRIPTOR(STRING) 控制传输在部分枚举时序下会挂起（HCD 超时未触发），
// 卡死 USB 客户端任务，导致 s_connected 永远无法置位、打印数据被丢弃。
// 字符串描述符仅用于显示厂商/型号/序列号，对打印非必需；直连 OTG 口且无此问题时可改 1。
#ifndef PRN_READ_STRINGS
#define PRN_READ_STRINGS 0
#endif

// USB 标准描述符类型
#define PRN_DESC_TYPE_INTERFACE 0x04
#define PRN_DESC_TYPE_ENDPOINT  0x05

static const char *TAG = "usb_printer";

// ---- 全局状态 ----
static usb_host_client_handle_t s_client_hdl = NULL;
static usb_device_handle_t      s_dev_hdl = NULL;
static uint8_t  s_bulk_out_ep = 0;
static uint8_t  s_bulk_in_ep  = 0;
static uint16_t s_out_mps = 0;
static uint16_t s_in_mps  = 0;
static uint8_t  s_claimed_iface = 0;
static bool     s_connected = false;
static uint16_t s_vid = 0, s_pid = 0;

// 模拟打印机（回环）模式 + 心跳
static bool     s_sim = false;
static bool     s_host_alive = false;
// 目标机 HP DeskJet 2130 的真实 USB ID
#define SIM_VID 0x03F0
#define SIM_PID 0x8911

// 状态 LED（普通 LED，打印机已连接时常亮；默认 -1 表示不接）
#if defined(CONFIG_STATUS_LED_GPIO) && (CONFIG_STATUS_LED_GPIO >= 0)
#define PRN_LED_GPIO CONFIG_STATUS_LED_GPIO
#else
#define PRN_LED_GPIO -1
#endif

// 待处理事件（由回调置位，由 client 任务消费）
static uint8_t  s_pending_addr = 0;
static bool     s_dev_gone = false;
static bool     s_need_rescan = false;   // 有设备离开，请求尽快重建总线清单
static bool     s_need_probe = false;    // 连接建立后，请求 poll 任务做一次写探针

// ---- 自动重枚举恢复（打印机断电重启后无需整机重启）----
// 现象根因：DJ2130 断电重启后，ESP32 未必收到 DEV_GONE 事件（仅彻底拔插才会），
// 于是仍持有“陈旧端点句柄”，bulk OUT 持续返回 ESP_ERR_NOT_FOUND(263) 被拒收；
// 消费任务静默丢弃数据，表现为“前 1/10 页 + 其余空白 / 整页空白”。
// 修复：连续写失败达阈值即请求“软件重枚举”——关闭陈旧句柄 + 触发立即重扫，
// 重新认领重启后的打印机，无需整机重启，也避免半页现象。
static uint32_t s_write_fail_streak = 0;   // 仍连接状态下的连续写失败计数
static bool     s_need_recover = false;    // 软件重枚举恢复请求
static uint32_t s_last_recover_ms = 0;     // 上次执行恢复的时间戳（冷却防抖动）
#define WRITE_FAIL_RECOVER_THRESHOLD 3
#define WRITE_FAIL_RECOVER_COOLDOWN_MS 15000

// ---- 软件总线重枚举（root port power cycle）----
// 现象：打印机一直开机、经 USB HUB 连到 ESP32。ESP32 复位/烧录后 HUB 始终带电，
// 下游端口不会产生新的 attach 事件；ESP-IDF ext-hub 驱动冷启动只枚举到 HUB 自己
// （/status 里 usb_dev_list="35D6:2510N"），打印机 03F0:E111 从未进入地址列表，
// 于是 printer_connected=false、IPP 如实报 offline，手机端显示「连接异常」。
// 以前只能人工「重插 USB 线 / 打印机断电重启」来制造插入事件。
// 修复：调用官方 usb_host_lib_set_root_port_power(false/true) 让 root port 断电再上电，
// 强制整条总线（含 HUB 下游设备）重新枚举，等价于软件层面的「重插一次 USB」。
// 官方测试 msc_client_async_dconn.c 就是用同一 API 模拟设备拔插。
static volatile bool s_bus_reset_req = false;    // 待执行的重枚举请求
static uint32_t s_bus_reset_count = 0;          // 已执行次数
static uint32_t s_last_bus_reset_ms = 0;        // 上次执行时刻（冷却防抖）
static bool     s_boot_bus_reset_done = false;  // 开机自动补救只做一次
#define BUS_RESET_OFF_MS        600             // 断电保持时间，让 HUB 充分掉电
#define BUS_RESET_COOLDOWN_MS   20000          // 手动触发的冷却
#define BUS_RESET_BOOT_DELAY_MS 8000           // 开机后给 HUB 首次枚举留出时间
#define BUS_RESET_BOOT_MAX      2              // 开机阶段最多自动尝试次数

// ---- V1.2.1：root port 电源循环可靠性 + 运行时掉线自愈 ----
// 现场故障（2026-11-08）：/busreset 之后整条总线（含 HUB）从 3 个设备变成 0 个，
// 且再也不回来，只能整机硬复位。原因有二：
//   1) 旧代码对 usb_host_lib_set_root_port_power() 的返回值只打日志、不做处理，
//      一旦 POWER_ON 失败，root port 就永久停在断电态；
//   2) 开机自愈要求 s_scan_n > 0，总线完全为空时反而跳过补救，恰好堵死自愈路径。
static uint32_t s_bus_reset_power_fail = 0;   // POWER_OFF/ON 失败累计次数
static int      s_bus_reset_last_err = 0;     // 最近一次电源操作错误码（0=无）
static uint32_t s_offline_reset_count = 0;    // 运行时掉线自愈执行次数
static bool     s_ever_connected = false;     // 是否曾成功认领过打印机
static uint32_t s_empty_bus_since_ms = 0;     // 总线首次变空时刻（0=未计时）
static uint32_t s_not_found_streak = 0;       // 连续 ESP_ERR_NOT_FOUND(263) 次数
#define BUS_RESET_POWER_RETRIES   3           // POWER_ON 失败后重试次数
#define BUS_RESET_POWER_RETRY_MS  200
#define BUS_EMPTY_GRACE_MS        5000        // 空总线持续多久才判定为掉线
#define OFFLINE_RESET_MAX         3           // 运行时掉线自愈最多执行次数
#define OFFLINE_RESET_COOLDOWN_MS 30000
#define NOT_FOUND_RECOVER_STREAK  2           // 连续 263 达此数即判定设备已不在总线

// 总线扫描周期（ms）。扫描本身耗时较长（每个设备要开/关一次），
// 但清单必须保持新鲜，故周期不宜过大。
#define SCAN_INTERVAL_MS 3000

// 总线设备清单缓存：每轮扫描重建，供 /status 判断“没插”还是“插了但不是打印机”
static usb_dev_info_t s_scan_list[USB_PRINTER_MAX_DEVS];
static int      s_scan_n = 0;
static uint32_t s_scan_count = 0;
static int64_t  s_last_scan_ms = 0;

// 打印机真实身份（来自 USB 字符串描述符，而非仅凭 VID/PID 猜测）
static char s_mfr[64] = {0};
static char s_prod[64] = {0};
static char s_ser[64] = {0};

// PJL 状态轮询（参考 WARMW00D/ESP32-S3-PrintServer 的 @PJL INFO STATUS 思路）。
// DJ2130 为 HP 机型，通常支持 PJL；若不支持或返回乱码，则状态保持“未知”，不影响打印。
static char     s_pjl_raw[256] = {0};   // 最近一次原始响应（已做不可打印字符清理）
static long     s_pjl_code = -2;        // -2=无响应, -1=未找到 CODE, >=0=实际 CODE
static bool     s_pjl_has_issue = false;
static bool     s_pjl_busy = false;
static uint32_t s_pjl_count = 0;
static int64_t  s_pjl_last_ms = 0;
#define PRN_PJL_INTERVAL_MS 3000

// 前向声明（实现位于文件后部，但会在枚举/轮询流程中被调用）
static void read_string_desc(uint8_t index, char *out, size_t out_len);
static void prn_pjl_query(void);

// 设备清单采用"增量更新 + 扫描结束时裁剪"策略，
// 绝不在扫描开始时整体清空——否则重建期间 /status 会读到空/半成品列表
// （实测 usb_devices 在 2 与 0 之间反复跳变）。
static void scan_list_reset(void)
{
    s_scan_n = 0;
}

// 只移除指定地址的条目（设备拔出）。
// 注意：不能用 scan_list_reset() 清空整个清单——printer_open() 判定"非打印机"
// 后会主动 usb_host_device_close()，这同样触发 DEV_GONE 事件，若此时清空整个
// 清单，会把刚刚扫描重建好的设备列表立刻擦掉。
static void scan_list_remove_addr(uint8_t addr)
{
    int w = 0;
    for (int i = 0; i < s_scan_n; i++) {
        if (s_scan_list[i].addr == addr) continue;   // 丢弃该地址
        s_scan_list[w++] = s_scan_list[i];
    }
    s_scan_n = w;
}

// upsert：同一地址若 VID/PID 变化（重新枚举）则更新，而不是保留旧值
static void scan_list_add(uint8_t addr, uint16_t vid, uint16_t pid, bool is_printer)
{
    for (int i = 0; i < s_scan_n; i++) {
        if (s_scan_list[i].addr == addr) {
            s_scan_list[i].vid = vid;
            s_scan_list[i].pid = pid;
            s_scan_list[i].is_printer = is_printer;
            return;
        }
    }
    if (s_scan_n >= USB_PRINTER_MAX_DEVS) return;
    s_scan_list[s_scan_n].addr = addr;
    s_scan_list[s_scan_n].vid = vid;
    s_scan_list[s_scan_n].pid = pid;
    s_scan_list[s_scan_n].is_printer = is_printer;
    s_scan_n++;
}

// 扫描结束后裁剪：移除已不在总线上的地址。
// addrs/n 为本轮 usb_host_device_addr_list_fill() 得到的实际地址集合；
// n == 0 表示总线为空，此时应清空全部条目。
static void scan_list_prune(const uint8_t *addrs, int n)
{
    int w = 0;
    for (int i = 0; i < s_scan_n; i++) {
        bool present = false;
        for (int k = 0; k < n; k++) {
            if (addrs[k] == s_scan_list[i].addr) { present = true; break; }
        }
        if (present) s_scan_list[w++] = s_scan_list[i];
    }
    s_scan_n = w;
}

static SemaphoreHandle_t s_write_sem = NULL;   // 批量写传输完成同步
static SemaphoreHandle_t s_mux = NULL;         // 保护待处理事件
static SemaphoreHandle_t s_write_mux = NULL;   // 串行化写打印机，避免并发写竞争
static SemaphoreHandle_t s_ctrl_sem = NULL;    // 控制传输（读字符串描述符）完成同步
static SemaphoreHandle_t s_read_sem = NULL;    // 批量读传输完成同步

#define WRITE_CHUNK 512

// 传输完成回调：释放等待信号量（在 client 任务上下文中调用，用任务版）
static void transfer_callback(usb_transfer_t *transfer)
{
    if (transfer->context) {
        xSemaphoreGive((SemaphoreHandle_t)transfer->context);
    }
}

// 提交传输并“安全等到回调触发后再返回”。
//
// 关键修复（消除整板重启）：
//   本版 ESP-IDF(5.4) 未提供公开的 transfer cancel/abort API，而 usb_host_transfer_free()
//   的文档明确要求“释放时传输不得在途(in-flight)”，否则底层 hcd_urb_dequeue 断言会直接重启整板。
//   旧代码在 FreeRTOS 等待超时后直接 usb_host_transfer_free()，但此时 HCD 内部的超时
//   (transfer->timeout_ms) 往往尚未到期，URB 仍在硬件中活动 -> 断言 -> 重启。
//
//   正确做法：依赖 HCD 的 timeout_ms 机制——传输在途超时时，HCD 会自动中止并触发回调，
//   把 URB 置为 DONE 状态。只要本函数等待时间 >= timeout_ms+余量，回调必定已触发，
//   此时再 usb_host_transfer_free() 即为安全。
//
// 返回：ESP_OK=传输完成（含短包）；ESP_ERR_TIMEOUT=HCD 超时；其余为提交或底层错误。
static esp_err_t io_submit_wait(usb_transfer_t *t, SemaphoreHandle_t sem,
                               TickType_t caller_timeout, uint32_t hcd_timeout_ms,
                               bool is_control)
{
    t->timeout_ms = hcd_timeout_ms;
    t->context = sem;
    xSemaphoreTake(sem, 0);   // 先清空，避免误收上次遗留的信号
    esp_err_t r = is_control
        ? usb_host_transfer_submit_control(s_client_hdl, t)
        : usb_host_transfer_submit(t);
    if (r != ESP_OK) {
        // 诊断：提交即失败（常见于端点未注册 ESP_ERR_NOT_FOUND=263），
        // 打印设备句柄/端点/连接态，便于定位端点为何不在设备表内。
        ESP_LOGW(TAG, "[IO] 提交失败 r=%d(%s) dev=%p ep=0x%02X ctrl=%d conn=%d",
                 r, esp_err_to_name(r), (void *)t->device_handle,
                 t->bEndpointAddress, is_control, s_connected);
        return r;   // 提交失败：传输未进入在途，可直接释放
    }
    // 等待回调：取“调用方超时”与“HCD 超时+余量”的较大者，确保回调已触发。
    TickType_t wait = caller_timeout;
    TickType_t hcd_wait = pdMS_TO_TICKS(hcd_timeout_ms + 500);
    if (wait < hcd_wait) wait = hcd_wait;
    if (xSemaphoreTake(sem, wait) != pdTRUE) {
        // 理论上不会发生（HCD 会在 timeout_ms 内回调）；为绝对安全，再无限等待一次回调。
        xSemaphoreTake(sem, portMAX_DELAY);
    }
    if (t->status == USB_TRANSFER_STATUS_COMPLETED) {
        return ESP_OK;
    }
    return ESP_ERR_TIMEOUT;   // 含 TIMED_OUT / CANCELED / STALL / NO_DEVICE 等
}

// 解析配置描述符，找到打印机接口（class=0x07）与其批量端点
static esp_err_t parse_printer_endpoints(const usb_config_desc_t *cfg_desc)
{
    const usb_standard_desc_t *desc = (const usb_standard_desc_t *)cfg_desc;
    int offset = 0;
    bool cur_is_printer = false;

    s_bulk_out_ep = s_bulk_in_ep = 0;
    s_out_mps = s_in_mps = 0;

    while (1) {
        desc = usb_parse_next_descriptor(desc, cfg_desc->wTotalLength, &offset);
        if (desc == NULL) break;

        if (desc->bDescriptorType == PRN_DESC_TYPE_INTERFACE) {
            const usb_intf_desc_t *intf = (const usb_intf_desc_t *)desc;
            cur_is_printer = (intf->bInterfaceClass == USB_CLASS_PRINTER);
            if (cur_is_printer) {
                s_claimed_iface = intf->bInterfaceNumber;
            }
        } else if (desc->bDescriptorType == PRN_DESC_TYPE_ENDPOINT && cur_is_printer) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)desc;
            // 批量端点：bmAttributes 低 2 位 == 0x02
            if ((ep->bmAttributes & 0x03) == 0x02) {
                if (ep->bEndpointAddress & 0x80) {
                    s_bulk_in_ep = ep->bEndpointAddress;
                    s_in_mps = ep->wMaxPacketSize;
                } else {
                    s_bulk_out_ep = ep->bEndpointAddress;
                    s_out_mps = ep->wMaxPacketSize;
                }
            }
        }
    }

    if (s_bulk_out_ep == 0) return ESP_ERR_NOT_SUPPORTED;
    return ESP_OK;
}

static esp_err_t printer_open(uint8_t dev_addr)
{
    esp_err_t ret;

    ret = usb_host_device_open(s_client_hdl, dev_addr, &s_dev_hdl);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "打开设备失败: %d", ret);
        return ret;
    }

    const usb_device_desc_t *dev_desc;
    bool have_desc = false;
    if (usb_host_get_device_descriptor(s_dev_hdl, &dev_desc) == ESP_OK) {
        s_vid = dev_desc->idVendor;
        s_pid = dev_desc->idProduct;
        // 注意：此处尚未做接口类过滤，不能断言是打印机（Hub/网卡也会走到这里）
        ESP_LOGI(TAG, "接入 USB 设备 addr=%d VID:0x%04X PID:0x%04X（待判定接口类）",
                 dev_addr, s_vid, s_pid);
        have_desc = true;
    }

    const usb_config_desc_t *cfg_desc;
    ret = usb_host_get_active_config_descriptor(s_dev_hdl, &cfg_desc);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "读取配置描述符失败: %d", ret);
        usb_host_device_close(s_client_hdl, s_dev_hdl);
        s_dev_hdl = NULL;
        return ret;
    }

    ret = parse_printer_endpoints(cfg_desc);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "addr=%d VID:0x%04X PID:0x%04X 非打印机类设备（无 0x07 接口），跳过",
                 dev_addr, s_vid, s_pid);
        scan_list_add(dev_addr, s_vid, s_pid, false);
        s_vid = s_pid = 0;          // 避免非打印机 ID 残留在状态里
        usb_host_device_close(s_client_hdl, s_dev_hdl);
        s_dev_hdl = NULL;
        return ret;
    }

    ret = usb_host_interface_claim(s_client_hdl, s_dev_hdl, s_claimed_iface, 0);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "声明接口 %d 失败: %d", s_claimed_iface, ret);
        scan_list_add(dev_addr, s_vid, s_pid, true);
        usb_host_device_close(s_client_hdl, s_dev_hdl);
        s_dev_hdl = NULL;
        return ret;
    }

    scan_list_add(dev_addr, s_vid, s_pid, true);

    // 【关键修复】先置位“已连接”并打印“就绪”，再去做可选的字符串描述符读取。
    // HP DeskJet 2130 这类挂在 USB Hub 后的多配置 MFP，其 GET_DESCRIPTOR(STRING)
    // 控制传输在部分枚举时序下会挂起（HCD 超时未触发），曾导致本任务卡死在
    // read_string_desc，s_connected 永远无法置位 → 收到的打印数据被 print_bridge
    // 直接丢弃（现象：ESP32 收到数据但打印机不出纸）。打印机打印只依赖“声明接口
    // 成功 + 批量端点”，与字符串描述符无关，因此先建立打印通道优先。
    s_connected = true;
    s_need_probe = true;   // 交给 poll 任务做连接后首次写探针，验证端点确实可用
    ESP_LOGI(TAG, "打印机已就绪 (接口:%d OUT:0x%02X mps:%d, IN:0x%02X mps:%d)",
             s_claimed_iface, s_bulk_out_ep, s_out_mps, s_bulk_in_ep, s_in_mps);

    // 尽力读取 USB 字符串描述符（厂商/型号/序列号），对打印非必需。
    // 默认关闭（PRN_READ_STRINGS=0）：HP 经 Hub 时该控制传输可能挂起并卡死 USB
    // 客户端任务；直连 OTG 口且无此问题时可改为 1 以显示型号。
#if PRN_READ_STRINGS
    if (have_desc) {
        read_string_desc(dev_desc->iManufacturer, s_mfr, sizeof(s_mfr));
        read_string_desc(dev_desc->iProduct, s_prod, sizeof(s_prod));
        read_string_desc(dev_desc->iSerialNumber, s_ser, sizeof(s_ser));
        if (s_mfr[0] || s_prod[0]) {
            ESP_LOGI(TAG, "USB 身份: mfr=\"%s\" prod=\"%s\" ser=\"%s\"", s_mfr, s_prod, s_ser);
        }
    }
#endif
    return ESP_OK;
}

static void printer_close(void)
{
    // 先等“写打印机”串行锁释放：消费任务可能在写打印机（传输在途），
    // 若此时直接 usb_host_device_close 会取消在途传输并触发 hcd_urb_dequeue 断言。
    // 持锁期间若有在途写，会被 HCD 在设备断开时中止并回调，消费任务随后释放锁。
    if (s_write_mux) xSemaphoreTake(s_write_mux, portMAX_DELAY);
    if (s_dev_hdl) {
        if (s_claimed_iface) {
            usb_host_interface_release(s_client_hdl, s_dev_hdl, s_claimed_iface);
            s_claimed_iface = 0;
        }
        usb_host_device_close(s_client_hdl, s_dev_hdl);
        s_dev_hdl = NULL;
    }
    if (s_write_mux) xSemaphoreGive(s_write_mux);
    s_connected = false;
    s_bulk_out_ep = s_bulk_in_ep = 0;
    s_out_mps = s_in_mps = 0;
    s_vid = s_pid = 0;
    // 清理写失败计数与恢复请求：重新认领设备后应从一个干净状态开始，
    // 否则旧计数可能立即再次触发恢复，造成“关闭-重扫”抖动。
    s_write_fail_streak = 0;
    s_not_found_streak = 0;
    s_need_recover = false;
    s_mfr[0] = s_prod[0] = s_ser[0] = 0;
    s_pjl_code = -2; s_pjl_has_issue = false; s_pjl_busy = false; s_pjl_raw[0] = 0;
    ESP_LOGI(TAG, "打印机已断开");
}

// client 事件回调：仅记录事件，具体打开/关闭交给 client 任务处理
static void client_event_cb(const usb_host_client_event_msg_t *msg, void *arg)
{
    switch (msg->event) {
    case USB_HOST_CLIENT_EVENT_NEW_DEV:
        xSemaphoreTake(s_mux, portMAX_DELAY);
        s_pending_addr = msg->new_dev.address;
        xSemaphoreGive(s_mux);
        ESP_LOGI(TAG, "类驱动：设备接入 dev_addr=%d", msg->new_dev.address);
        break;
    case USB_HOST_CLIENT_EVENT_DEV_GONE:
        xSemaphoreTake(s_mux, portMAX_DELAY);
        s_dev_gone = true;
        xSemaphoreGive(s_mux);
        // 有设备离开。这里不清空设备清单：
        //   1) 我们自己对"非打印机"设备执行的 usb_host_device_close() 也可能走
        //      同一条事件路径，若此时清空整个清单，会把刚扫描重建好的列表擦掉；
        //   2) 设备是否真的还在总线上，由下一轮扫描用
        //      usb_host_device_addr_list_fill() + scan_list_prune() 判定，
        //      更准确且不会误伤其他设备。
        // 仅标记"需要尽快重扫"，由 client 任务在下个心跳周期处理。
        s_need_rescan = true;
        ESP_LOGI(TAG, "类驱动：设备断开 dev_hdl=%p（下一轮扫描将重建清单）", (void *)msg->dev_gone.dev_hdl);
        break;
    default:
        break;
    }
}

// client 任务：处理挂起事件 + 抽取 client 事件
static void usb_printer_client_task(void *arg)
{
    esp_err_t ret;

    usb_host_client_config_t client_config = {
        .is_synchronous = false,
        .max_num_event_msg = 5,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    ret = usb_host_client_register(&client_config, &s_client_hdl);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "注册 USB 客户端失败: %d", ret);
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "USB 客户端已注册，等待打印机插入");

    while (1) {
        // 只要曾经成功认领过打印机，开机自动补救阶段即告结束
        if (s_connected) {
            s_boot_bus_reset_done = true;
            s_ever_connected = true;   // V1.2.1：作为运行时掉线自愈的前提
        }

        // 先消费挂起事件
        xSemaphoreTake(s_mux, portMAX_DELAY);
        uint8_t addr = s_pending_addr;
        s_pending_addr = 0;
        bool gone = s_dev_gone;
        s_dev_gone = false;
        xSemaphoreGive(s_mux);

        if (addr != 0 && !s_connected) {
            printer_open(addr);
        }
        if (gone && s_connected) {
            printer_close();
        }

        // 抽取 client 事件（回调在此上下文中被调用）
        // 用 1000ms 超时以便周期性心跳，避免长时间阻塞掩盖任务假死
        esp_err_t e = usb_host_client_handle_events(s_client_hdl, pdMS_TO_TICKS(1000));
        if (e != ESP_OK && e != ESP_ERR_TIMEOUT) {
            ESP_LOGW(TAG, "client 事件处理返回: %d", e);
        }
        s_host_alive = true;

        // 防忙循环背压：若 handle_events 未阻塞（出错/事件风暴时可能立即返回），
        // 无条件让出 CPU，避免本任务占满 CPU 导致 HTTP 服务被饿死、串口刷屏。
        vTaskDelay(pdMS_TO_TICKS(5));

        // 心跳改为基于时间（每 ~10s 一次），即使上面出现立即返回也不会刷屏
        static int64_t s_last_hb_ms = 0;
        int64_t now_ms = (int64_t)xTaskGetTickCount() * portTICK_PERIOD_MS;

        // 提前声明：自愈逻辑可能在同周期触发立即重扫
        bool rescan_now = false;

        // 【自愈】连续写失败自愈：
        // DJ2130 断电重启后 ESP32 往往收不到 DEV_GONE 事件，仍持有陈旧端点句柄，
        // bulk OUT 持续返回 ESP_ERR_NOT_FOUND(263) 被拒收，表现为“前 1/10 页 + 其余空白
        // / 整页空白”。当“仍连接状态下”连续写失败累计达阈值、且距上次恢复已超冷却期时，
        // 强制关闭陈旧句柄并立即重扫，重新认领重启后的打印机，无需整机重启，也避免
        // 半页/空白现象反复发生。
        bool not_found_drop = false;
        xSemaphoreTake(s_mux, portMAX_DELAY);
        if (s_connected && s_write_fail_streak >= WRITE_FAIL_RECOVER_THRESHOLD
            && (now_ms - s_last_recover_ms) >= WRITE_FAIL_RECOVER_COOLDOWN_MS) {
            s_need_recover = true;
        }
        // V1.2.1：ESP_ERR_NOT_FOUND(263) 表示端点/设备已不在总线上，旧代码仍报
        // connected，客户端会一直看到「假在线」。连续 2 次立刻清状态并请求电源循环。
        if (s_not_found_streak >= NOT_FOUND_RECOVER_STREAK) {
            not_found_drop = true;
            s_not_found_streak = 0;
            s_need_recover = true;
        }
        bool do_recover = s_need_recover;
        if (do_recover) {
            s_need_recover = false;
            s_write_fail_streak = 0;
            s_last_recover_ms = now_ms;
        }
        xSemaphoreGive(s_mux);

        if (do_recover) {
            ESP_LOGW(TAG, "[自愈] %s：关闭陈旧句柄并重扫打印机",
                     not_found_drop ? "设备已被总线拒收(263)" : "连续写失败达阈值");
            if (s_connected) {
                printer_close();   // 释放接口 + 关闭设备句柄 + 置 s_connected=false
            }
            rescan_now = true;     // 本周期立即重扫，重新认领重启后的打印机
            // 263 场景下只关闭句柄重扫是无效的（设备根本不在地址列表里），
            // 必须补一次 root port 电源循环；用冷却避免反复断电抖动。
            if (not_found_drop &&
                (s_last_bus_reset_ms == 0 ||
                 (now_ms - (int64_t)s_last_bus_reset_ms) >= WRITE_FAIL_RECOVER_COOLDOWN_MS)) {
                xSemaphoreTake(s_mux, portMAX_DELAY);
                s_bus_reset_req = true;
                xSemaphoreGive(s_mux);
                ESP_LOGW(TAG, "[自愈] 追加 root port 重枚举以恢复总线供电");
            }
        }

        // 有设备拔出时提前触发一次重扫（不必等满一个心跳周期）
        xSemaphoreTake(s_mux, portMAX_DELAY);
        if (s_need_rescan) { s_need_rescan = false; rescan_now = true; }
        xSemaphoreGive(s_mux);

        if (now_ms - s_last_hb_ms >= 10000) {
            s_last_hb_ms = now_ms;
            // 轮询 USB Host 库，确认底层到底看到了几个设备（含 Hub）
            usb_host_lib_info_t info;
            int num = -1;
            if (usb_host_lib_info(&info) == ESP_OK) {
                num = info.num_devices;
            }
            ESP_LOGI(TAG, "[心跳] USB Host 任务存活 sim=%d connected=%d lib_num_devices=%d",
                     s_sim, s_connected, num);
        }

        // 【软件总线重枚举】ESP32 复位/烧录后，打印机一直开机、挂在始终带电的
        // HUB 上，下游端口不会产生新的 attach 事件；ext-hub 驱动冷启动只枚举到
        // HUB 自己，打印机永远不进设备地址列表 → /status 报 offline、手机端
        // 「连接异常」。以前只能人工重插 USB。这里用 ESP-IDF 官方 API
        // usb_host_lib_set_root_port_power(false/true) 让 root port 断电再上电，
        // 强制整条总线（含 HUB 下游）重新枚举，等价于软件层面的「重插一次」。
        bool do_bus_reset = false;
        xSemaphoreTake(s_mux, portMAX_DELAY);
        if (s_bus_reset_req) { s_bus_reset_req = false; do_bus_reset = true; }
        xSemaphoreGive(s_mux);

        static uint32_t boot_bus_reset_tries = 0;
        if (!do_bus_reset && !s_sim && !s_connected && !s_boot_bus_reset_done
            && now_ms >= BUS_RESET_BOOT_DELAY_MS
            && boot_bus_reset_tries < BUS_RESET_BOOT_MAX
            && (s_bus_reset_count == 0 ||
                (now_ms - s_last_bus_reset_ms) >= BUS_RESET_COOLDOWN_MS)) {
            // 仅当「总线上有设备但一个打印机类都没有」时自动补救：
            // 总线完全为空说明确实没插 USB 设备，做电源循环是徒劳的。
            bool any_printer = false;
            for (int i = 0; i < s_scan_n; i++) {
                if (s_scan_list[i].is_printer) { any_printer = true; break; }
            }
            if (s_scan_n > 0 && !any_printer) {
                do_bus_reset = true;
                boot_bus_reset_tries++;
                ESP_LOGW(TAG, "[总线复位] 开机后只枚举到非打印机设备，自动触发 root port 重插 "
                              "(第 %u 次)", (unsigned)boot_bus_reset_tries);
            }
        }

        // V1.2.1 运行时掉线自愈：曾经连上过打印机，如今总线完全为空并持续一段时间。
        // 旧自愈把 s_scan_n > 0 当前提，恰好漏掉「电源循环失败导致整条总线消失」
        // 这种最需要补救的情形。用次数上限 + 冷却限制，避免正常拔机时反复断电。
        if (!do_bus_reset && !s_sim && !s_connected && s_ever_connected
            && s_scan_n == 0 && s_empty_bus_since_ms != 0
            && (now_ms - (int64_t)s_empty_bus_since_ms) >= BUS_EMPTY_GRACE_MS
            && (s_last_bus_reset_ms == 0 ||
                (now_ms - (int64_t)s_last_bus_reset_ms) >= OFFLINE_RESET_COOLDOWN_MS)
            && s_offline_reset_count < OFFLINE_RESET_MAX) {
            do_bus_reset = true;
            s_offline_reset_count++;
            ESP_LOGW(TAG, "[掉线自愈] 曾连上打印机但总线已空 %lldms，第 %u 次尝试恢复供电",
                     (long long)(now_ms - (int64_t)s_empty_bus_since_ms),
                     (unsigned)s_offline_reset_count);
        }

        if (do_bus_reset && !s_sim) {
            ESP_LOGW(TAG, "[总线复位] root port 断电 %dms 后重新上电，强制 HUB 及下游设备重新枚举",
                     BUS_RESET_OFF_MS);
            if (s_connected) printer_close();
            scan_list_reset();                 // 旧地址全部失效，下一轮重建
            xSemaphoreTake(s_mux, portMAX_DELAY);
            s_pending_addr = 0;
            s_dev_gone = false;
            s_need_rescan = false;
            xSemaphoreGive(s_mux);
            esp_err_t br = usb_host_lib_set_root_port_power(false);
            if (br != ESP_OK) {
                s_bus_reset_power_fail++;
                s_bus_reset_last_err = (int)br;
                ESP_LOGE(TAG, "[总线复位] POWER_OFF 失败(%d)；仍将强制重新上电", (int)br);
            } else {
                ESP_LOGI(TAG, "[总线复位] POWER_OFF -> OK");
            }
            vTaskDelay(pdMS_TO_TICKS(BUS_RESET_OFF_MS));
            // V1.2.1：无论如何都必须把 root port 重新上电。旧代码只记录 POWER_ON
            // 返回值而不处理，失败时总线会永久停在断电态（只能整机硬复位）。
            esp_err_t on_err = ESP_FAIL;
            for (int i = 0; i < BUS_RESET_POWER_RETRIES; i++) {
                on_err = usb_host_lib_set_root_port_power(true);
                if (on_err == ESP_OK) break;
                s_bus_reset_power_fail++;
                s_bus_reset_last_err = (int)on_err;
                ESP_LOGE(TAG, "[总线复位] POWER_ON 第 %d 次失败(%d)", i + 1, (int)on_err);
                vTaskDelay(pdMS_TO_TICKS(BUS_RESET_POWER_RETRY_MS));
            }
            if (on_err == ESP_OK) {
                ESP_LOGI(TAG, "[总线复位] POWER_ON -> OK");
            } else {
                ESP_LOGE(TAG, "[总线复位] POWER_ON 连续 %d 次失败，总线可能保持断电；"
                              "建议整机重启（诊断见 /status bus_pwr_err）",
                         BUS_RESET_POWER_RETRIES);
            }
            s_bus_reset_count++;
            s_last_bus_reset_ms = (uint32_t)now_ms;
            rescan_now = true;                 // 本周期立即重扫一次
        }

        // 总线扫描：无论是否已连接都要跑，因为 /status 的"设备清单"需要在
        // 未连接打印机时也保持准确（用于区分"没插"和"插了但不是打印机"）。
        // 已连接时跳过 printer_open（打印机已认领），只做裁剪维护清单。
        if (rescan_now || (now_ms - s_last_scan_ms >= SCAN_INTERVAL_MS)) {
            if (s_client_hdl != NULL && !s_connected) {
                uint8_t addrs[8];
                int n = 0;
                if (usb_host_device_addr_list_fill(8, addrs, &n) == ESP_OK && n > 0) {
                    ESP_LOGI(TAG, "[扫描] 总线上有 %d 个设备地址，逐个判定是否为打印机", n);
                    // 注意：这里不调用 scan_list_reset()。
                    // 清单采用"增量 upsert + 结束时按实际地址裁剪"，
                    // 避免扫描重建期间 /status 读到空/半成品列表。
                    for (int i = 0; i < n; i++) {
                        if (s_connected) break;
                        printer_open(addrs[i]);
                    }
                    // 裁剪掉本轮已不在总线上的设备
                    scan_list_prune(addrs, n);
                } else {
                    // 总线为空：说明打印机连 USB 都没挂上（断电/未开机/线缆问题）
                    scan_list_reset();
                }
            }
            s_scan_count++;
            s_last_scan_ms = now_ms;
        }

        // V1.2.1：维护「总线是否曾变空」的计时，供运行时掉线自愈判定。
        // 设备重新出现即清零，避免把正常枚举抖动累计成掉线。
        if (s_scan_n > 0 || s_connected) {
            s_empty_bus_since_ms = 0;
        } else if (s_ever_connected && s_empty_bus_since_ms == 0) {
            s_empty_bus_since_ms = (uint32_t)now_ms;
        }

      // 【架构修复】PJL 状态轮询与“连接后写探针”已移出本任务，改由独立的
      // usb_printer_poll_task 执行。原因：本任务是唯一调用
      // usb_host_client_handle_events() 的地方，而 PJL 查询会同步提交 bulk
      // 传输并阻塞等待回调信号量；回调只能在 handle_events 内被投递。若在本任务
      // 内提交并等待，handle_events 无法被调用 → 回调永不到达 → io_submit_wait
      // 超时后对“仍在途”的传输调用 usb_host_transfer_free() → URB 损坏 →
      // 后续对端点的 usb_host_transfer_submit 返回 ESP_ERR_NOT_FOUND(263)，
      // 现象即“收到数据但打印机不出纸、pjl_code 恒为 -2”。
      // 把提交+等待放到独立任务，由本任务专门驱动 handle_events，回调即可正常投递。
#if PRN_LED_GPIO >= 0
        gpio_set_level(PRN_LED_GPIO, (s_connected || s_sim) ? 1 : 0);
#endif
    }
}

// USB Host 库任务：驱动库事件（枚举、设备增删等）
static void usb_host_lib_task(void *arg)
{
    ESP_LOGI(TAG, "USB Host 事件任务启动");

    usb_host_config_t host_config = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
    };
    esp_err_t ret = usb_host_install(&host_config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_install 失败: %d", ret);
        vTaskDelete(NULL);
        return;
    }

    // ESP32-S3-USB-OTG 板：切到 Host 母口(GPIO18) + 使能限流(GPIO17) + 选电源(GPIO12)
#ifdef CONFIG_BOARD_USB_OTG
    gpio_config_t og = {
        .pin_bit_mask = (1ULL << 18) | (1ULL << 17) | (1ULL << 12),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&og) == ESP_OK) {
        gpio_set_level(18, 1);   // USB_SEL -> Host 口
        gpio_set_level(17, 1);   // LIMIT_EN -> 使能 500mA 限流
        gpio_set_level(12, 1);   // DEV_VBUS_EN -> 由 USB_DEV 口取 5V（GPIO13 保持 0）
        ESP_LOGI(TAG, "ESP32-S3-USB-OTG：已切 Host 口并供电");
    } else {
        ESP_LOGW(TAG, "USB-OTG 板 GPIO 配置失败");
    }
#endif

    // 状态 LED 初始化（普通 LED，打印机已连接时常亮）
#if PRN_LED_GPIO >= 0
    gpio_config_t lc = {
        .pin_bit_mask = (1ULL << PRN_LED_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&lc) == ESP_OK) {
        gpio_set_level(PRN_LED_GPIO, 0);
        ESP_LOGI(TAG, "状态 LED 已初始化 GPIO%d", PRN_LED_GPIO);
    }
#endif

    // 可选：由 ESP32 输出 GPIO 给 USB 端口供电（自供电集线器无需，默认 -1 关闭）
#ifdef CONFIG_USB_HOST_VBUS_GPIO
    #if CONFIG_USB_HOST_VBUS_GPIO >= 0
    gpio_config_t vc = {
        .pin_bit_mask = (1ULL << CONFIG_USB_HOST_VBUS_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&vc) == ESP_OK) {
        gpio_set_level(CONFIG_USB_HOST_VBUS_GPIO, 1);
        ESP_LOGI(TAG, "已开启 USB VBUS（GPIO%d）", CONFIG_USB_HOST_VBUS_GPIO);
    } else {
        ESP_LOGW(TAG, "USB VBUS GPIO%d 配置失败", CONFIG_USB_HOST_VBUS_GPIO);
    }
    #endif
#endif

    // 通知初始化完成
    xTaskNotifyGive((TaskHandle_t)arg);

    uint32_t event_flags;
    while (1) {
        usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        // 本驱动始终保持客户端注册，故无需处理 NO_CLIENTS/ALL_FREE 卸载逻辑
    }
}

// 独立轮询任务：负责 PJL 状态查询与“连接后首次写探针”。
// 关键：本任务只“提交传输 + 等待回调信号量”，绝不调用
// usb_host_client_handle_events()。handle_events 由 usb_printer_client_task
// 驱动，回调在那里被投递、信号量被释放；两任务解耦后，本任务的等待才能正常结束，
// 不会再出现“超时后释放仍在途 URB → 端点状态损坏 → 后续提交返回 263”的连锁故障。
static void usb_printer_poll_task(void *arg)
{
    ESP_LOGI(TAG, "USB 打印机轮询任务启动（PJL + 写探针）");
    while (1) {
        if (s_connected && !s_sim) {
            // 连接建立后的首次写探针：验证批量端点确实可写（不依赖 PJL 响应）
            if (s_need_probe) {
                s_need_probe = false;
                esp_err_t pr = usb_printer_wake();   // UEL + ESC E 复位序列
                ESP_LOGI(TAG, "[探针] 连接后首次写测试(UEL+ESC E): %s (%d)",
                         pr == ESP_OK ? "OK" : "FAIL", pr);
            }
            prn_pjl_query();
            s_pjl_count++;
        }
        vTaskDelay(pdMS_TO_TICKS(PRN_PJL_INTERVAL_MS));
    }
}

esp_err_t usb_printer_host_init(void)
{
    // 打开 USB Host 库自身的错误日志，便于排查 PHY/枚举/Hub 问题
    esp_log_level_set("USB HOST", ESP_LOG_INFO);

    s_write_sem = xSemaphoreCreateBinary();
    s_mux = xSemaphoreCreateMutex();
    s_write_mux = xSemaphoreCreateMutex();
    s_ctrl_sem = xSemaphoreCreateBinary();
    s_read_sem = xSemaphoreCreateBinary();
    if (!s_write_sem || !s_mux || !s_write_mux || !s_ctrl_sem || !s_read_sem) {
        return ESP_ERR_NO_MEM;
    }

    TaskHandle_t lib_task = NULL;
    BaseType_t ok = xTaskCreate(usb_host_lib_task, "usb_host_lib", 4096,
                                (void *)xTaskGetCurrentTaskHandle(), 10, &lib_task);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "创建 USB 库任务失败");
        return ESP_ERR_NO_MEM;
    }

    // 等待 usb_host_install 完成，再注册客户端
    ulTaskNotifyTake(false, pdMS_TO_TICKS(3000));

    ok = xTaskCreate(usb_printer_client_task, "usb_printer_client", 4096,
                     NULL, 9, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "创建 USB 客户端任务失败");
        return ESP_ERR_NO_MEM;
    }

    // 独立轮询任务：提交+等待型 IO（PJL 查询、写探针）必须与此任务解耦，
    // 否则会阻塞 usb_printer_client_task 的 handle_events，导致回调永不到达。
    ok = xTaskCreate(usb_printer_poll_task, "usb_printer_poll", 4096,
                     NULL, 8, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "创建 USB 轮询任务失败");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "USB Host 初始化完成，等待打印机插入");
    return ESP_OK;
}

bool usb_printer_is_connected(void)
{
    return s_connected || s_sim;
}

void usb_printer_get_vid_pid(uint16_t *vid, uint16_t *pid)
{
    if (s_connected) {
        *vid = s_vid;
        *pid = s_pid;
    } else if (s_sim) {
        *vid = SIM_VID;
        *pid = SIM_PID;
    } else {
        *vid = 0;
        *pid = 0;
    }
}

void usb_printer_set_sim(bool on)
{
    s_sim = on;
    if (on) {
        ESP_LOGI(TAG, "已开启模拟打印机（VID:0x%04X PID:0x%04X），可用于无硬件端到端测试",
                 SIM_VID, SIM_PID);
    } else {
        ESP_LOGI(TAG, "已关闭模拟打印机");
    }
}

bool usb_printer_is_sim(void)
{
    return s_sim;
}

bool usb_printer_host_alive(void)
{
    return s_host_alive;
}

int usb_printer_list_devices(usb_dev_info_t *out, int max)
{
    if (!out || max <= 0) return 0;
    int n = (s_scan_n < max) ? s_scan_n : max;
    for (int i = 0; i < n; i++) out[i] = s_scan_list[i];
    // 已连接时保证列表里一定有打印机本身（扫描缓存可能被清零或尚未重建）
    if (s_connected && s_vid && n < max) {
        bool found = false;
        for (int i = 0; i < n; i++) {
            if (out[i].is_printer) { found = true; break; }
        }
        if (!found) {
            out[n].addr = 0;
            out[n].vid = s_vid;
            out[n].pid = s_pid;
            out[n].is_printer = true;
            n++;
        }
    }
    return n;
}

uint32_t usb_printer_scan_count(void)
{
    return s_scan_count;
}

int64_t usb_printer_last_scan_ms(void)
{
    return s_last_scan_ms;
}

esp_err_t usb_printer_request_bus_reset(void)
{
    if (s_sim) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(s_mux, portMAX_DELAY);
    s_bus_reset_req = true;
    xSemaphoreGive(s_mux);
    ESP_LOGW(TAG, "[总线复位] 已受理手动重枚举请求");
    return ESP_OK;
}

uint32_t usb_printer_bus_reset_count(void)
{
    return s_bus_reset_count;
}

// V1.2.1：root port 电源操作与掉线自愈的诊断计数，供 /status 暴露
uint32_t usb_printer_bus_reset_power_fail(void)
{
    return s_bus_reset_power_fail;
}

int usb_printer_bus_reset_last_err(void)
{
    return s_bus_reset_last_err;
}

uint32_t usb_printer_offline_reset_count(void)
{
    return s_offline_reset_count;
}

// 唤醒/复位：UEL(退出上一个作业) + ESC E(PCL 复位)。
// 只有打印机仍在总线上并被认领时才会成功；对已断电的机器无效。
esp_err_t usb_printer_wake(void)
{
    if (!s_connected || !s_dev_hdl || !s_bulk_out_ep) {
        return ESP_ERR_INVALID_STATE;
    }
    static const uint8_t seq[] = {
        0x1B, '%', '-', '1', '2', '3', '4', '5', 'X',   // UEL
        0x1B, 'E'                                        // ESC E -> PCL 复位
    };
    esp_err_t r = usb_printer_write(seq, sizeof(seq), pdMS_TO_TICKS(3000));
    ESP_LOGI(TAG, "唤醒序列(UEL+ESC E) %s (%d)", r == ESP_OK ? "已发送" : "发送失败", r);
    return r;
}

esp_err_t usb_printer_write(const uint8_t *data, size_t len, TickType_t timeout)
{
    if (s_sim) {
        // 模拟模式：直接视为写入成功（print_bridge 会据此累加 printed_total）
        return ESP_OK;
    }
    if (!s_connected || !s_dev_hdl || !s_bulk_out_ep) return ESP_ERR_INVALID_STATE;
    if (!s_write_mux) return ESP_ERR_INVALID_STATE;
    // 串行化：避免 /test(HTTP 任务) 与 print_bridge 消费任务并发写同一端点导致数据交错
    if (xSemaphoreTake(s_write_mux, timeout) != pdTRUE) return ESP_ERR_TIMEOUT;

    esp_err_t ret = ESP_OK;
    size_t remaining = len;
    const uint8_t *p = data;
    // HCD 在途超时：大块（打印文档）给足 8s；小命令（PJL 状态/唤醒）给 3s。
    // 注意：该值必须 <= 下方 io_submit_wait 的等待时间，确保超时后回调已触发再释放。
    uint32_t hcd_to = (len > WRITE_CHUNK) ? 8000 : 3000;

    while (remaining > 0) {
        size_t chunk = (remaining > WRITE_CHUNK) ? WRITE_CHUNK : remaining;
        usb_transfer_t *transfer = NULL;
        ret = usb_host_transfer_alloc(chunk, 0, &transfer);
        if (ret != ESP_OK) break;

        transfer->device_handle = s_dev_hdl;
        transfer->bEndpointAddress = s_bulk_out_ep;
        // 注：v5.x 的 usb_transfer_t 不再有 endpoint_size 字段，MPS 由已声明端点自动确定
        memcpy(transfer->data_buffer, p, chunk);
        transfer->num_bytes = chunk;
        transfer->callback = transfer_callback;
        // ZLP：当 chunk 长度为 MPS 整数倍时补发零长包，确保打印机判定本次写结束
        transfer->flags = USB_TRANSFER_FLAG_ZERO_PACK;

        ret = io_submit_wait(transfer, s_write_sem, timeout, hcd_to, false);
        usb_host_transfer_free(transfer);   // 回调已触发(传输已 DONE)，释放安全
        if (ret != ESP_OK) {
            // 超时/错误后清理端点，避免后续传输持续挂起（例如端点被 STALL）
            if (s_dev_hdl) usb_host_endpoint_clear(s_dev_hdl, s_bulk_out_ep);
            ESP_LOGW(TAG, "写打印机失败/超时(%d)，已清理端点", ret);
            // 累计“仍连接状态下的连续写失败”，供 client 任务判定是否需自愈重枚举。
            // DJ2130 断电重启后 ESP32 未必收到 DEV_GONE，持有陈旧端点句柄会导致
            // bulk OUT 持续返回 ESP_ERR_NOT_FOUND(263)，表现为半页/整页空白。
            xSemaphoreTake(s_mux, portMAX_DELAY);
            s_write_fail_streak++;
            // V1.2.1：263 = 端点/设备已不在总线，单独累计，供 client 任务
            // 快速判定「假在线」并触发恢复；其他错误仍走原有阈值逻辑。
            if (ret == ESP_ERR_NOT_FOUND) s_not_found_streak++;
            xSemaphoreGive(s_mux);
            break;
        }

        p += chunk;
        remaining -= chunk;
    }
    if (ret == ESP_OK) {
        // 整次写成功：清零连续失败计数，避免历史瞬时失败跨作业累积，
        // 同时防止偶发单次 STALL 后误触发整轮自愈重枚举。
        xSemaphoreTake(s_mux, portMAX_DELAY);
        s_write_fail_streak = 0;
        s_not_found_streak = 0;
        xSemaphoreGive(s_mux);
    }
    xSemaphoreGive(s_write_mux);
    return ret;
}

esp_err_t usb_printer_read(uint8_t *data, size_t len, size_t *read_len, TickType_t timeout)
{
    if (!s_connected || !s_dev_hdl || !s_bulk_in_ep) return ESP_ERR_INVALID_STATE;
    if (read_len) *read_len = 0;
    if (!s_in_mps) return ESP_ERR_NOT_SUPPORTED;

    // 批量 IN 传输的长度必须是端点 MPS 的整数倍，否则 HCD 直接拒绝
    // （"IN transfer num_bytes not integer multiple of MPS" → ESP_ERR_INVALID_ARG）。
    // 向上取到 MPS 整数倍作为申请/请求长度；实际收到的字节由短包终止，不会超过此值。
    // 拷贝回调用方时再按调用方缓冲区上限 len 截断，避免越界。
    size_t req = ((len + (size_t)s_in_mps - 1) / (size_t)s_in_mps) * (size_t)s_in_mps;
    if (req < 1) req = s_in_mps;

    usb_transfer_t *transfer = NULL;
    esp_err_t ret = usb_host_transfer_alloc(req, 0, &transfer);
    if (ret != ESP_OK) return ret;

    transfer->device_handle = s_dev_hdl;
    transfer->bEndpointAddress = s_bulk_in_ep;
    transfer->num_bytes = req;
    transfer->callback = transfer_callback;

    // HCD 在途超时 2s；若打印机无响应则自动中止并回调，避免悬空在途传输
    ret = io_submit_wait(transfer, s_read_sem, timeout, 2000, false);
    if (ret == ESP_OK && read_len) {
        uint32_t got = transfer->actual_num_bytes;
        size_t cpy = (got < len) ? (size_t)got : len;   // 截断到调用方缓冲区上限
        *read_len = cpy;
        if (cpy > 0) {
            memcpy(data, transfer->data_buffer, cpy);
        }
    } else if (ret == ESP_ERR_TIMEOUT && s_dev_hdl) {
        usb_host_endpoint_clear(s_dev_hdl, s_bulk_in_ep);
    }
    usb_host_transfer_free(transfer);   // 回调已触发，安全
    return ret;
}

// ==================== 真实 USB 身份（字符串描述符） ====================

// 读取 USB 字符串描述符（标准 GET_DESCRIPTOR/STRING 控制请求），UTF-16 LE -> ASCII
static void read_string_desc(uint8_t index, char *out, size_t out_len)
{
    out[0] = 0;
    if (!s_dev_hdl || !s_client_hdl || !s_ctrl_sem || index == 0) return;
    uint8_t raw[64];
    usb_transfer_t *t = NULL;
    if (usb_host_transfer_alloc(sizeof(raw), 0, &t) != ESP_OK) return;
    memset(t->data_buffer, 0, sizeof(raw));
    t->device_handle = s_dev_hdl;
    t->num_bytes = sizeof(raw);
    t->callback = transfer_callback;   // 控制传输同样需要回调；否则提交报“callback is NULL”
    usb_setup_packet_t *setup = (usb_setup_packet_t *)t->data_buffer;
    setup->bmRequestType = 0x80;              // 设备到主机、标准、设备
    setup->bRequest = 0x06;                   // GET_DESCRIPTOR
    setup->wValue = (uint16_t)(0x0300 | index);  // 字符串描述符
    setup->wIndex = 0x0409;                   // 语言 ID（English, US）
    setup->wLength = (uint16_t)(sizeof(raw) - USB_SETUP_PACKET_SIZE);
    // io_submit_wait 内部设置 timeout_ms 并等待回调，释放前传输必为 DONE，安全
    esp_err_t r = io_submit_wait(t, s_ctrl_sem, pdMS_TO_TICKS(1000), 1000, true);
    if (r == ESP_OK && t->actual_num_bytes > 2) {
        const uint8_t *d = t->data_buffer + 8;   // 跳过 8 字节 setup
        int len = (int)t->actual_num_bytes - 8;
        int j = 0;
        for (int i = 2; i + 1 < len && j < (int)out_len - 1; i += 2) {
            char c = (char)d[i];                  // UTF-16 LE 低字节
            if (c == 0) break;
            if (c < 0x20) c = ' ';
            out[j++] = c;
        }
        out[j] = 0;
    }
    usb_host_transfer_free(t);
}

// ==================== PJL 状态轮询 ====================
// 参考 WARMW00D/ESP32-S3-PrintServer 的 @PJL INFO STATUS 思路。
// DJ2130 为 HP 机型，通常支持 PJL；若不支持或返回乱码，则状态保持“未知”，不影响打印。

static const char *stristr_local(const char *hay, const char *needle)
{
    if (!hay || !needle) return NULL;
    int nlen = (int)strlen(needle);
    if (nlen == 0) return hay;
    for (int i = 0; hay[i]; i++) {
        int j = 0;
        while (needle[j] && hay[i + j] &&
               (tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j]))) j++;
        if (j == nlen) return &hay[i];
    }
    return NULL;
}

static void prn_pjl_query(void)
{
    if (!s_connected || !s_dev_hdl || !s_bulk_out_ep || !s_bulk_in_ep) return;
    if (print_bridge_pending() > 0) return;   // 打印进行中，跳过以免数据流交叉

    static const uint8_t q[] = {
        0x1B, '%', '-', '1', '2', '3', '4', '5', 'X',                 // UEL
        '@', 'P', 'J', 'L', ' ', 'I', 'N', 'F', 'O', ' ',
        'S', 'T', 'A', 'T', 'U', 'S', '\r', '\n',
        0x1B, '%', '-', '1', '2', '3', '4', '5', 'X'                  // UEL
    };
    esp_err_t w = usb_printer_write(q, sizeof(q), pdMS_TO_TICKS(1000));
    if (w != ESP_OK) return;

    uint8_t resp[256];
    size_t rl = 0;
    esp_err_t r = usb_printer_read(resp, sizeof(resp) - 1, &rl, pdMS_TO_TICKS(800));
    if (r != ESP_OK || rl == 0) {
        if (s_pjl_code != -2) {
            s_pjl_code = -2; s_pjl_has_issue = false;
            ESP_LOGW(TAG, "[PJL] 无响应（单向打印机或不支持），状态保持未知");
        }
        return;
    }
    for (size_t i = 0; i < rl; i++) {
        if (resp[i] < 0x20 && resp[i] != '\r' && resp[i] != '\n') resp[i] = ' ';
    }
    resp[rl] = 0;
    char *p = (char *)resp;

    long code = -1;
    char *c = stristr_local(p, "CODE=");
    if (c) {
        c += 5;
        long v = 0; bool got = false;
        while (*c >= '0' && *c <= '9') { v = v * 10 + (*c - '0'); got = true; c++; }
        if (got) code = v;
    }
    bool busy = (stristr_local(p, "PRINTING") != NULL);
    s_pjl_code = code;
    s_pjl_has_issue = (code > 0);
    s_pjl_busy = busy;
    strncpy(s_pjl_raw, p, sizeof(s_pjl_raw) - 1);
    s_pjl_raw[sizeof(s_pjl_raw) - 1] = 0;
    ESP_LOGI(TAG, "[PJL] CODE=%ld %s%s raw(%u): %s", code,
             s_pjl_has_issue ? "ISSUE" : "OK", busy ? " BUSY" : "",
             (unsigned)rl, s_pjl_raw);
}

// ==================== 对外 API：身份与 PJL 状态 ====================

void usb_printer_get_identity(char *mfr, size_t mfr_len, char *prod, size_t prod_len,
                              char *ser, size_t ser_len)
{
    if (mfr) { strncpy(mfr, s_mfr, mfr_len - 1); mfr[mfr_len - 1] = 0; }
    if (prod){ strncpy(prod, s_prod, prod_len - 1); prod[prod_len - 1] = 0; }
    if (ser) { strncpy(ser, s_ser, ser_len - 1); ser[ser_len - 1] = 0; }
}

long usb_printer_get_pjl_code(void) { return s_pjl_code; }
bool usb_printer_has_issue(void) { return s_pjl_has_issue; }
bool usb_printer_is_busy_printing(void) { return s_pjl_busy; }
uint32_t usb_printer_pjl_count(void) { return s_pjl_count; }
void usb_printer_get_pjl_raw(char *buf, size_t len)
{ if (buf) { strncpy(buf, s_pjl_raw, len - 1); buf[len - 1] = 0; } }
