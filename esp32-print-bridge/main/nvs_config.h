#ifndef NVS_CONFIG_H
#define NVS_CONFIG_H

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// 初始化 NVS 命名空间
esp_err_t nvs_config_init(void);

// 读取已保存的 WiFi 凭据；存在返回 true
bool nvs_config_get_wifi(char *ssid, size_t ssid_len, char *pass, size_t pass_len);

// 保存 WiFi 凭据（会自动擦除旧值）
esp_err_t nvs_config_set_wifi(const char *ssid, const char *pass);

// 通用字符串读写
esp_err_t nvs_config_get_str(const char *key, char *buf, size_t buf_len);
esp_err_t nvs_config_set_str(const char *key, const char *val);

// 设备名称（蓝牙名 / 热点名前缀）
esp_err_t nvs_config_get_dev_name(char *buf, size_t buf_len);
esp_err_t nvs_config_set_dev_name(const char *name);

// 配置页访问口令。空字符串 = 开放（不启用认证）。
// 用户名固定为 admin。
esp_err_t nvs_config_get_portal_pass(char *buf, size_t buf_len);
esp_err_t nvs_config_set_portal_pass(const char *pass);

#ifdef __cplusplus
}
#endif

#endif // NVS_CONFIG_H
