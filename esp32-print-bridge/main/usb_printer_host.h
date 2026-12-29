#ifndef USB_PRINTER_HOST_H
#define USB_PRINTER_HOST_H

#include <stddef.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

// 基于 ESP-IDF 原生 usb_host 库的 USB 打印机类（USB Class 0x07）主机驱动。
// 负责设备枚举、接口声明、批量端点分配，以及把数据写入打印机。
// 参考：Espressif 官方示例 examples/peripherals/usb/host/usb_printer

// 安装 USB Host、注册打印机类驱动并启动后台处理任务
esp_err_t usb_printer_host_init(void);

// 打印机是否已连接就绪
bool usb_printer_is_connected(void);

// 向打印机写入数据；timeout 为单笔传输等待上限
// 返回 ESP_OK 表示全部写入成功
esp_err_t usb_printer_write(const uint8_t *data, size_t len, TickType_t timeout);

// 可选：从打印机读取（双向打印机可用，单向打印机会超时返回）
esp_err_t usb_printer_read(uint8_t *data, size_t len, size_t *read_len, TickType_t timeout);

// 已连接打印机的 VID/PID（未连接时为 0）
void usb_printer_get_vid_pid(uint16_t *vid, uint16_t *pid);

// 模拟/回环打印机模式：无实体 USB 打印机时，打开此开关让“已连接”状态与
// 写入均视为成功，从而可在没有硬件的情况下端到端测试 发现→服务→打印桥 链路。
// 模拟出来的 VID/PID 与目标机 HP DeskJet 2130 一致（0x03F0 / 0x8911）。
void usb_printer_set_sim(bool on);
bool usb_printer_is_sim(void);

// USB Host 后台任务是否存活（心跳置位），供 /status 诊断
bool usb_printer_host_alive(void);

// ---- 总线诊断：区分“没插” / “插了但不是打印机” ----
#define USB_PRINTER_MAX_DEVS 8

typedef struct {
    uint8_t  addr;        // USB 设备地址
    uint16_t vid;
    uint16_t pid;
    bool     is_printer;  // 是否含打印机类接口(0x07)
} usb_dev_info_t;

// 取上一次总线扫描缓存的设备清单，返回实际条目数（0 表示总线上没有任何设备）
int usb_printer_list_devices(usb_dev_info_t *out, int max);

// 已完成的扫描轮次
uint32_t usb_printer_scan_count(void);

// 最近一次扫描的 tick 毫秒时刻；0 表示尚未扫描
int64_t usb_printer_last_scan_ms(void);

// 唤醒尝试：向打印机 bulk OUT 发送 UEL + ESC E(PCL 复位)。
// 仅当打印机仍在 USB 总线上且已被认领时才有意义；
// 已断电/已从总线消失的打印机无法通过 USB 唤醒（需按机身电源键）。
esp_err_t usb_printer_wake(void);

// 软件总线重枚举：root port 断电再上电，强制 HUB 及其下游设备重新枚举。
// 用于解决「ESP32 复位/烧录后，打印机一直开机且经 HUB 连接，但不产生新的
// attach 事件 → ext-hub 驱动冷启动只枚举到 HUB，打印机不在地址列表」的问题。
// 等价于软件层面「重插一次 USB」，无需人工拔插。异步执行，返回只表示请求已受理。
esp_err_t usb_printer_request_bus_reset(void);
// 已执行的软件总线重枚举次数（诊断用）
uint32_t usb_printer_bus_reset_count(void);
// V1.2.1：root port 电源操作失败次数、最近一次错误码、运行时掉线自愈次数
uint32_t usb_printer_bus_reset_power_fail(void);
int      usb_printer_bus_reset_last_err(void);
uint32_t usb_printer_offline_reset_count(void);

// 真实 USB 身份（字符串描述符）。未连接或描述符缺失时返回空串。
// mfr/prod/ser 缓冲由调用方提供，长度分别由 mfr_len/prod_len/ser_len 给出。
void usb_printer_get_identity(char *mfr, size_t mfr_len, char *prod, size_t prod_len,
                              char *ser, size_t ser_len);

// PJL 状态（@PJL INFO STATUS）。
// get_pjl_code: -2=无响应/不支持, -1=未找到 CODE, >=0=实际状态码(0=正常)
long usb_printer_get_pjl_code(void);
// 是否存在异常（CODE>0）。注意：仅作信息展示，不会据此拦截打印。
bool usb_printer_has_issue(void);
// 打印机是否正在打印中（DISPLAY 含 PRINTING）
bool usb_printer_is_busy_printing(void);
// 已完成的 PJL 轮询次数
uint32_t usb_printer_pjl_count(void);
// 最近一次 PJL 原始响应文本（已做不可打印字符清理）
void usb_printer_get_pjl_raw(char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif // USB_PRINTER_HOST_H
