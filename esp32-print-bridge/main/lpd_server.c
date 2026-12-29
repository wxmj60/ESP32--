/*
 * lpd_server.c — 最小 LPD 服务器（端口 515）
 *
 * 支持 Windows“LPR 端口监视器”与 Unix lpr 的 receive-job 流程：
 *   客户端 -> \x02<queue>\n        服务端 -> \x00
 *   客户端 -> \x02<cnt> cfA...\n   服务端 -> \x00 -> 读 cnt 字节(控制文件) -> \x00
 *   客户端 -> \x03<cnt> dfA...\n   服务端 -> \x00 -> 读 cnt 字节(数据文件) -> \x00(转发打印)
 * 控制文件可忽略；数据文件字节流转发给打印桥(USB)。
 */
#include "lpd_server.h"
#include "print_bridge.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

static const char *TAG = "lpd";
#define LPD_PORT 515

// 精确读取 n 字节（循环 recv），返回实际读取数
static int read_exact(int fd, uint8_t *buf, int n, int timeout_ms)
{
    int got = 0;
    uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (got < n) {
        int r = recv(fd, (char*)buf + got, n - got, 0);
        if (r <= 0) break;
        got += r;
        if (xTaskGetTickCount() > deadline) break;
    }
    return got;
}

// 读取一行（到 \n 为止，含 \n），返回长度；buf 含换行
static int read_line(int fd, char *buf, int cap, int timeout_ms)
{
    int i = 0;
    uint32_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (i < cap - 1) {
        char c;
        int r = recv(fd, &c, 1, 0);
        if (r <= 0) break;
        buf[i++] = c;
        if (c == '\n') break;
        if (xTaskGetTickCount() > deadline) break;
    }
    buf[i] = '\0';
    return i;
}

static void handle_client(int cli)
{
    char line[256];
    int ll = read_line(cli, line, sizeof(line), 5000);
    if (ll <= 0) { close(cli); return; }

    uint8_t cmd = (uint8_t)line[0];
    // 仅处理 print(0x02) 与 queue-state(0x03)；其余直接结束
    if (cmd != 0x02 && cmd != 0x03) {
        ESP_LOGD(TAG, "忽略 LPD 命令 0x%02X", cmd);
        close(cli);
        return;
    }
    uint8_t ack = 0x00;
    send(cli, (const char*)&ack, 1, 0);

    // 处理后续子命令（控制文件 0x02 / 数据文件 0x03）
    while (1) {
        ll = read_line(cli, line, sizeof(line), 8000);
        if (ll <= 0) break;
        uint8_t sub = (uint8_t)line[0];
        if (sub != 0x02 && sub != 0x03) break; // 结束
        // 解析 count：紧跟 sub 后的十进制数字，直到空格
        int count = 0, idx = 1;
        while (line[idx] >= '0' && line[idx] <= '9') {
            count = count * 10 + (line[idx] - '0');
            idx++;
        }
        send(cli, (const char*)&ack, 1, 0); // 对子命令 ack

        if (count > 0) {
            uint8_t *data = malloc(count > 8192 ? 8192 : count);
            int remain = count;
            while (remain > 0) {
                int chunk = remain > 8192 ? 8192 : remain;
                int got = read_exact(cli, data, chunk, 8000);
                if (got <= 0) break;
                if (sub == 0x03) { // 数据文件 -> 转发打印
                    print_bridge_enqueue(data, got, pdMS_TO_TICKS(2000));
                }
                remain -= got;
            }
            free(data);
            send(cli, (const char*)&ack, 1, 0); // 对数据 ack
        }
        if (sub == 0x03) {
            // 数据文件是作业最后一步，结束后客户端通常会关闭
            break;
        }
    }
    close(cli);
}

static void lpd_task(void *arg)
{
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { ESP_LOGE(TAG, "LPD socket 创建失败"); vTaskDelete(NULL); return; }
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(LPD_PORT);
    if (bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "LPD 绑定 515 失败"); close(listen_fd); vTaskDelete(NULL); return;
    }
    listen(listen_fd, 4);
    ESP_LOGI(TAG, "LPD 打印服务监听中 (端口 515)");
    while (1) {
        int cli = accept(listen_fd, NULL, NULL);
        if (cli < 0) continue;
        ESP_LOGI(TAG, "LPD 客户端接入");
        handle_client(cli);
    }
}

esp_err_t lpd_server_start(void)
{
    BaseType_t ok = xTaskCreate(lpd_task, "lpd_task", 5120, NULL, 4, NULL);
    if (ok != pdPASS) { ESP_LOGE(TAG, "创建 LPD 任务失败"); return ESP_ERR_NO_MEM; }
    return ESP_OK;
}
