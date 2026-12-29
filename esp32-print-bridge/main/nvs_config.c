#include "nvs_config.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "esp_log.h"
#include "string.h"

static const char *TAG = "nvs_config";
static const char *NVS_NS = "print_bridge";
static nvs_handle_t s_handle = 0;

esp_err_t nvs_config_init(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS 分区异常，执行擦除后重试");
        nvs_flash_erase();
        ret = nvs_flash_init();
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init 失败: %d", ret);
        return ret;
    }
    ret = nvs_open(NVS_NS, NVS_READWRITE, &s_handle);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open 失败: %d", ret);
    }
    return ret;
}

bool nvs_config_get_wifi(char *ssid, size_t ssid_len, char *pass, size_t pass_len)
{
    if (!s_handle) return false;
    esp_err_t r1 = nvs_get_str(s_handle, "wifi_ssid", ssid, &ssid_len);
    esp_err_t r2 = nvs_get_str(s_handle, "wifi_pass", pass, &pass_len);
    (void)r2;  // 密码读取结果不强制校验，仅 ssid 有效即认为已配网
    if (r1 == ESP_OK && ssid[0] != '\0') {
        return true;
    }
    return false;
}

esp_err_t nvs_config_set_wifi(const char *ssid, const char *pass)
{
    if (!s_handle) return ESP_ERR_INVALID_STATE;
    esp_err_t ret = nvs_set_str(s_handle, "wifi_ssid", ssid ? ssid : "");
    if (ret == ESP_OK && pass) {
        ret = nvs_set_str(s_handle, "wifi_pass", pass);
    }
    if (ret == ESP_OK) {
        ret = nvs_commit(s_handle);
    }
    return ret;
}

esp_err_t nvs_config_get_str(const char *key, char *buf, size_t buf_len)
{
    if (!s_handle) return ESP_ERR_INVALID_STATE;
    return nvs_get_str(s_handle, key, buf, &buf_len);
}

esp_err_t nvs_config_set_str(const char *key, const char *val)
{
    if (!s_handle) return ESP_ERR_INVALID_STATE;
    esp_err_t ret = nvs_set_str(s_handle, key, val ? val : "");
    if (ret == ESP_OK) ret = nvs_commit(s_handle);
    return ret;
}

esp_err_t nvs_config_get_dev_name(char *buf, size_t buf_len)
{
    if (!s_handle) return ESP_ERR_INVALID_STATE;
    size_t len = buf_len;
    esp_err_t ret = nvs_get_str(s_handle, "dev_name", buf, &len);
    if (ret != ESP_OK) {
        strncpy(buf, "ESP32-Printer", buf_len - 1);
        buf[buf_len - 1] = '\0';
    }
    return ESP_OK;
}

esp_err_t nvs_config_set_dev_name(const char *name)
{
    return nvs_config_set_str("dev_name", name);
}

// ---- 配置页访问口令（参考 WARMW00D/ESP32-S3-PrintServer 的 portal 密码思路）----
// 默认空 = 不设口令，配置页完全开放；设置后对控制类路由启用 HTTP Basic Auth。
esp_err_t nvs_config_get_portal_pass(char *buf, size_t buf_len)
{
    if (!s_handle) return ESP_ERR_INVALID_STATE;
    if (!buf || buf_len == 0) return ESP_ERR_INVALID_ARG;
    size_t len = buf_len;
    esp_err_t ret = nvs_get_str(s_handle, "portal_pass", buf, &len);
    if (ret != ESP_OK) {
        buf[0] = '\0';   // 未设置 → 空口令 → 开放
        return ESP_OK;
    }
    buf[buf_len - 1] = '\0';
    return ESP_OK;
}

esp_err_t nvs_config_set_portal_pass(const char *pass)
{
    return nvs_config_set_str("portal_pass", pass);
}
