#ifndef LPD_SERVER_H
#define LPD_SERVER_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// LPD（行式打印机守护进程）服务，端口 515。
// 兼容 Windows“LPR 端口监视器”/Unix lpr，将打印作业的数据文件转发给 USB 打印机。

esp_err_t lpd_server_start(void);

#ifdef __cplusplus
}
#endif

#endif // LPD_SERVER_H
