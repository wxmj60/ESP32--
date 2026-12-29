#include "print_bridge.h"
#include "usb_printer_host.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "print_bridge";

static RingbufHandle_t s_ringbuf = NULL;
static uint64_t s_printed_total = 0;
static size_t   s_ringbuf_size = 0;      // 实际生效容量
static bool     s_ringbuf_caps = false;  // 是否由 WithCaps 创建

// 写打印机失败后的重试参数（2026-11-05 修订）：
// DJ2130 断电重启后 ESP32 未必收到 DEV_GONE，持有陈旧端点句柄，bulk OUT 持续返回
// ESP_ERR_NOT_FOUND(263) 被拒收。usb_printer_host 的“自动重枚举恢复”会在连续写失败
// 达阈值（3 次）后刷新句柄，耗时约数秒。这里在失败时不丢弃数据（保持环形缓冲条目
// 不被归还），短延迟后重试，待句柄恢复再继续送出，避免“前 1/10 页 + 其余空白”。
//
// 【为什么必须限制总时长】旧版 30 次 × (8s HCD 超时 + 0.3s) ≈ 249s：消费任务被
// 单条数据长期占死，64KB 环形缓冲瞬间填满，ipp_server 的 ds_enq 又要等 30s，
// IPP 响应被拖到 30s 以上才发出 —— Android Mopria 直接判「通信中断」并断连。
// 现在 4 次 × 约 3s ≈ 13s 上限，足以覆盖一次重枚举，又不会让 HTTP 请求超时；
// 超过则判为打印机确实不可达，明确记错误日志（绝不静默吞掉），客户端可重发。
#define PB_WRITE_MAX_TRIES 4
#define PB_WRITE_RETRY_MS  200

static void print_bridge_task(void *arg);

esp_err_t print_bridge_init(void)
{
    // 优先放 PSRAM：256KB 足以容纳一整页 600dpi 输出（约 135KB），
    // 避免物理 USB 写入期间缓冲填满而丢弃后续光栅行。
    // usb_printer_write() 会先 memcpy 到 USB Host 自有传输缓冲，
    // 故 ring buffer 位于 PSRAM 不影响 DMA 约束。
    s_ringbuf = xRingbufferCreateWithCaps(PRINT_BRIDGE_BUF_SIZE,
                                          RINGBUF_TYPE_BYTEBUF,
                                          MALLOC_CAP_SPIRAM);
    if (s_ringbuf) {
        s_ringbuf_caps = true;
        s_ringbuf_size = PRINT_BRIDGE_BUF_SIZE;
    } else {
        ESP_LOGW(TAG, "PSRAM 环形缓冲分配失败，回退到内部 RAM %d 字节",
                 PRINT_BRIDGE_FALLBACK_SIZE);
        s_ringbuf = xRingbufferCreate(PRINT_BRIDGE_FALLBACK_SIZE,
                                      RINGBUF_TYPE_BYTEBUF);
        s_ringbuf_caps = false;
        s_ringbuf_size = PRINT_BRIDGE_FALLBACK_SIZE;
    }
    if (!s_ringbuf) {
        ESP_LOGE(TAG, "环形缓冲创建失败");
        return ESP_ERR_NO_MEM;
    }
    BaseType_t ok = xTaskCreate(print_bridge_task, "print_bridge", 8192, NULL, 5, NULL);
    if (ok != pdPASS) {
        if (s_ringbuf_caps) vRingbufferDeleteWithCaps(s_ringbuf);
        else vRingbufferDelete(s_ringbuf);
        s_ringbuf = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "打印桥就绪，缓冲容量 %u 字节（%s）",
             (unsigned)s_ringbuf_size, s_ringbuf_caps ? "PSRAM" : "内部RAM");
    return ESP_OK;
}

esp_err_t print_bridge_enqueue(const uint8_t *data, size_t len, TickType_t wait)
{
    if (!s_ringbuf || !data || len == 0) return ESP_ERR_INVALID_ARG;
    if (xRingbufferSend(s_ringbuf, data, len, wait) != pdTRUE) {
        ESP_LOGW(TAG, "缓冲已满，丢弃 %u 字节", (unsigned)len);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

size_t print_bridge_pending(void)
{
    if (!s_ringbuf) return 0;
    // 当前空闲字节 = 实际容量 - 已占用
    size_t free_bytes = xRingbufferGetCurFreeSize(s_ringbuf);
    if (free_bytes >= s_ringbuf_size) return 0;
    return (size_t)(s_ringbuf_size - free_bytes);
}

size_t print_bridge_capacity(void)
{
    return s_ringbuf_size;
}

uint64_t print_bridge_printed_total(void)
{
    return s_printed_total;
}

// 消费任务：从缓冲取数据并写入 USB 打印机
static void print_bridge_task(void *arg)
{
    uint8_t *item = NULL;
    size_t item_size = 0;
    ESP_LOGI(TAG, "打印消费任务启动");
    while (1) {
        item = (uint8_t *)xRingbufferReceive(s_ringbuf, &item_size, portMAX_DELAY);
        if (item == NULL) {
            continue;
        }

        // 【关键修复】写失败不要静默丢弃：保持本条数据（不归还环形缓冲），在有限次数内
        // 重试，给 usb_printer_host 的“自动重枚举恢复”留出刷新陈旧句柄的时间。这样即使
        // 打印机在作业中途重启，整页数据也能在恢复后完整送出，而非只剩前半截。
        esp_err_t r = ESP_FAIL;
        int tries = 0;
        while (tries < PB_WRITE_MAX_TRIES) {
            if (usb_printer_is_connected()) {
                r = usb_printer_write(item, item_size, pdMS_TO_TICKS(8000));
                if (r == ESP_OK) break;
            }
            tries++;
            // 未连接或写失败：短延迟后重试（写失败时 usb_printer_write 内部已阻塞到
            // HCD 超时，这里仅留少量间隔避免空转），让重枚举/重插有机会完成。
            vTaskDelay(pdMS_TO_TICKS(PB_WRITE_RETRY_MS));
        }

        if (r == ESP_OK) {
            s_printed_total += item_size;
            ESP_LOGI(TAG, "已送出 %u 字节（累计 %llu）", (unsigned)item_size,
                     (unsigned long long)s_printed_total);
        } else {
            ESP_LOGE(TAG, "USB 写入连续失败(%d)放弃 %u 字节：作业可能不完整，建议客户端重发",
                     r, (unsigned)item_size);
        }
        vRingbufferReturnItem(s_ringbuf, (void *)item);
    }
}
