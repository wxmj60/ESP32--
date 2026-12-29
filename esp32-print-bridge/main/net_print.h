#ifndef NET_PRINT_H
#define NET_PRINT_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// 网络打印服务：
//  - HTTP 服务器（端口 80）：配网页 /、打印页 /print、状态 /status、配网 POST /config
//  - 原始 TCP 打印服务（端口 9100，JetDirect 风格）：PC 可直接添加“标准 TCP/IP 端口”打印机

// 启动 HTTP 服务器与 TCP/9100 服务
esp_err_t net_print_start(void);

#ifdef __cplusplus
}
#endif

#endif // NET_PRINT_H
