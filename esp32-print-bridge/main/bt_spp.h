#ifndef BT_SPP_H
#define BT_SPP_H

#include "esp_err.h"
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// 蓝牙 BLE GATT 串口服务端（ESP32-S3 不支持经典蓝牙 SPP，改用 BLE）：
//  - 客户端(手机/电脑)以 BLE 串口方式连接后，向 RX 特征写入的原始字节直接转发给打印桥。
//  - ESP32-S3 仅支持 BLE；服务 UUID 0xFF10，RX 特征 UUID 0xFF11。
//  - 注意：函数名沿用 bt_spp_* 仅为兼容既有调用方，功能已为 BLE。

// 初始化蓝牙控制器、Bluedroid(BLE) 并启动 GATT 串口服务
esp_err_t bt_spp_init(void);

// 当前是否有 BLE 客户端连上
bool bt_spp_is_connected(void);

#ifdef __cplusplus
}
#endif

#endif // BT_SPP_H
