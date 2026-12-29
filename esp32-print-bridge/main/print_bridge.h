#ifndef PRINT_BRIDGE_H
#define PRINT_BRIDGE_H

#include <stddef.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

// 打印桥：把来自 WiFi(TCP/Web) 与蓝牙 BLE 的打印数据统一缓存，
// 再由独立消费任务转发给 USB 打印机。所有来源共享同一出口，顺序由入队先后决定。

// 【2026-11-06 修复：物理打印只出上半页】
// 旧容量 64KB（且占用宝贵的内部 RAM）。整页 600dpi PCL3GUI 输出约 135KB，
// 而 DJ2130 的 USB bulk OUT 明显慢于网络侧入队速度：缓冲瞬间填满，
// ipp_server 的 print_bridge_enqueue 等 3s 超时返回 ESP_ERR_NO_MEM(257)，
// 随即把作业判为 DS_DROP，剩余 1882/3507 行全部静默丢弃 —— 实测
// rows=1625/3507;convert=INCOMPLETE;enq_fail=257，正是「上半页有条纹、
// 纸中部以下全白」的真正根因（此前所有字节级验证都在 sim 模式下做，
// 消费端瞬间腾空，故从未暴露）。
// 现扩到 256KB 并放到 PSRAM：整页可一次装下，转换任务立即完成、IPP
// 响应即时返回，消费任务再按 USB 实际速度慢慢写完。
#define PRINT_BRIDGE_BUF_SIZE   (256 * 1024)  // PSRAM 主容量
#define PRINT_BRIDGE_FALLBACK_SIZE (64 * 1024) // PSRAM 不可用时的内部 RAM 回退

// 初始化环形缓冲并启动消费任务
esp_err_t print_bridge_init(void);

// 入队待打印数据；wait 为 0 表示不阻塞（满了就丢并报错）
esp_err_t print_bridge_enqueue(const uint8_t *data, size_t len, TickType_t wait);

// 当前缓冲中待打印字节数（用于状态展示）
size_t print_bridge_pending(void);

// 实际生效的缓冲容量（PSRAM 主容量或内部 RAM 回退容量），供 /status 展示
size_t print_bridge_capacity(void);

// 累计已打印字节数
uint64_t print_bridge_printed_total(void);

#ifdef __cplusplus
}
#endif

#endif // PRINT_BRIDGE_H
