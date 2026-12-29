/*
 * bt_spp.c — 无线串口桥的蓝牙部分（BLE GATT 串口服务）
 *
 * 重要硬件约束：ESP32-S3 仅支持蓝牙低功耗(BLE)，不支持经典蓝牙(BR/EDR)。
 * 因此原设计的经典蓝牙 SPP(Serial Port Profile) 在本芯片上无法编译/运行，
 * 这里改用 BLE GATT 串口服务（Nordic UART Service 风格）：
 *   - 服务 UUID(16bit): 0xFF10
 *   - RX 特征 UUID(16bit): 0xFF11（可写，客户端写入的字节直接进打印桥）
 * 对外接口保持 bt_spp_init() / bt_spp_is_connected() 不变，调用方无需改动。
 */
#include "bt_spp.h"
#include "print_bridge.h"
#include "nvs_config.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
#include "esp_log.h"
#include "freertos/task.h"
#include <string.h>

static const char *TAG = "bt_spp";

static bool s_bt_connected = false;
static bool s_adv_started = false;
static uint16_t s_svc_handle = 0;
static uint16_t s_rx_handle = 0;

#define NUS_SVC_UUID 0xFF10
#define NUS_RX_UUID  0xFF11
#define GATTS_APP_ID 0x55
#define GATTS_NUM_HANDLE 4

// 原始广播数据（结构体式 esp_ble_gap_config_adv_data 在部分环境下完成事件不回调，
// 改为手工构造原始 AD 结构：Flags + 16bit 服务 UUID + 完整设备名）
static char    s_dev_name[32] = "ESP32-Printer";
static uint8_t s_adv_raw[31];
static uint8_t s_adv_raw_len = 0;

static void build_adv_raw(void)
{
    uint8_t i = 0;
    // AD1: Flags（General Discoverable + BR/EDR Not Supported）
    s_adv_raw[i++] = 0x02; s_adv_raw[i++] = 0x01; s_adv_raw[i++] = 0x06;
    // AD2: Complete List of 16-bit Service UUIDs（0xFF10，小端）
    s_adv_raw[i++] = 0x03; s_adv_raw[i++] = 0x03;
    s_adv_raw[i++] = (uint8_t)(NUS_SVC_UUID & 0xFF);
    s_adv_raw[i++] = (uint8_t)((NUS_SVC_UUID >> 8) & 0xFF);
    // AD3: Complete Local Name
    size_t nlen = strnlen(s_dev_name, sizeof(s_dev_name));
    if (nlen > 29) nlen = 29;
    s_adv_raw[i++] = (uint8_t)(nlen + 1);
    s_adv_raw[i++] = 0x09; // Complete Local Name
    memcpy(&s_adv_raw[i], s_dev_name, nlen);
    i += (uint8_t)nlen;
    s_adv_raw_len = i;
}

static esp_ble_adv_params_t adv_params = {
    .adv_int_min       = 0x00A0,
    .adv_int_max       = 0x00A0,
    .adv_type          = ADV_TYPE_IND,
    .own_addr_type     = BLE_ADDR_TYPE_PUBLIC,
    .peer_addr         = {0x00,},
    .peer_addr_type    = BLE_ADDR_TYPE_PUBLIC,
    .channel_map       = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

static void gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_GAP_BLE_ADV_DATA_SET_COMPLETE_EVT:
    case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
        if (!s_adv_started) {
            ESP_LOGI(TAG, "广播数据配置完成，启动广播");
            esp_ble_gap_start_advertising(&adv_params);
        }
        break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
        if (param->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS) {
            s_adv_started = true;
            ESP_LOGI(TAG, "BLE 广播已启动");
        } else {
            ESP_LOGE(TAG, "广播启动失败: %d", param->adv_start_cmpl.status);
        }
        break;
    default:
        break;
    }
}

static void gatts_cb(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if,
                     esp_ble_gatts_cb_param_t *param)
{
    switch (event) {
    case ESP_GATTS_REG_EVT: {
        esp_gatt_srvc_id_t svc_id = {
            .id = {
                .uuid = { .len = ESP_UUID_LEN_16, .uuid = { .uuid16 = NUS_SVC_UUID } },
                .inst_id = 0,
            },
            .is_primary = true,
        };
        esp_ble_gatts_create_service(gatts_if, &svc_id, GATTS_NUM_HANDLE);
        // 配置原始广播数据，配置完成后在 GAP 回调的 RAW_SET_COMPLETE 事件中启动广播
        build_adv_raw();
        esp_err_t adv_ret = esp_ble_gap_config_adv_data_raw(s_adv_raw, s_adv_raw_len);
        if (adv_ret != ESP_OK) {
            ESP_LOGE(TAG, "设置原始广播数据失败: %d，直接启动广播", adv_ret);
            esp_ble_gap_start_advertising(&adv_params);
        }
        break;
    }
    case ESP_GATTS_CREATE_EVT: {
        s_svc_handle = param->create.service_handle;
        esp_ble_gatts_start_service(s_svc_handle);
        esp_bt_uuid_t rx_uuid = { .len = ESP_UUID_LEN_16, .uuid = { .uuid16 = NUS_RX_UUID } };
        esp_attr_value_t rx_val = {
            .attr_max_len = 512,
            .attr_len     = 0,
            .attr_value   = NULL,
        };
        esp_ble_gatts_add_char(s_svc_handle, &rx_uuid,
                               ESP_GATT_PERM_WRITE,
                               ESP_GATT_CHAR_PROP_BIT_WRITE | ESP_GATT_CHAR_PROP_BIT_WRITE_NR,
                               &rx_val, NULL);
        break;
    }
    case ESP_GATTS_ADD_CHAR_EVT:
        s_rx_handle = param->add_char.attr_handle;
        ESP_LOGI(TAG, "RX 特征已添加 handle=%d", s_rx_handle);
        // 双保险：若广播尚未启动（完成事件丢失），再补配一次原始广播数据
        if (!s_adv_started) {
            build_adv_raw();
            esp_err_t adv_ret2 = esp_ble_gap_config_adv_data_raw(s_adv_raw, s_adv_raw_len);
            ESP_LOGW(TAG, "补配原始广播数据: %d", adv_ret2);
        }
        break;
    case ESP_GATTS_CONNECT_EVT:
        s_bt_connected = true;
        ESP_LOGI(TAG, "BLE 客户端已连接 conn_id=%d", param->connect.conn_id);
        break;
    case ESP_GATTS_DISCONNECT_EVT:
        s_bt_connected = false;
        ESP_LOGI(TAG, "BLE 连接断开，重启广播");
        esp_ble_gap_start_advertising(&adv_params);
        break;
    case ESP_GATTS_WRITE_EVT:
        if (!param->write.is_prep && param->write.handle == s_rx_handle && param->write.len > 0) {
            print_bridge_enqueue(param->write.value, param->write.len, pdMS_TO_TICKS(2000));
        }
        if (param->write.need_rsp) {
            esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                        param->write.trans_id, ESP_GATT_OK, NULL);
        }
        break;
    default:
        break;
    }
}

esp_err_t bt_spp_init(void)
{
    esp_err_t ret;
    char dev_name[32];
    nvs_config_get_dev_name(dev_name, sizeof(dev_name));
    strncpy(s_dev_name, dev_name, sizeof(s_dev_name) - 1);
    s_dev_name[sizeof(s_dev_name) - 1] = '\0';

    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ret = esp_bt_controller_init(&cfg);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "蓝牙控制器初始化失败: %d", ret); return ret; }
    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "BLE 控制器使能失败: %d", ret); return ret; }
    ret = esp_bluedroid_init();
    if (ret != ESP_OK) { ESP_LOGE(TAG, "Bluedroid 初始化失败: %d", ret); return ret; }
    ret = esp_bluedroid_enable();
    if (ret != ESP_OK) { ESP_LOGE(TAG, "Bluedroid 使能失败: %d", ret); return ret; }
    ret = esp_ble_gap_set_device_name(dev_name);
    if (ret != ESP_OK) { ESP_LOGW(TAG, "设置蓝牙名失败: %d", ret); }
    ret = esp_ble_gap_register_callback(gap_cb);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "注册 GAP 回调失败: %d", ret); return ret; }
    ret = esp_ble_gatts_register_callback(gatts_cb);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "注册 GATTS 回调失败: %d", ret); return ret; }
    ret = esp_ble_gatts_app_register(GATTS_APP_ID);
    if (ret != ESP_OK) { ESP_LOGE(TAG, "注册 GATTS 应用失败: %d", ret); return ret; }

    ESP_LOGI(TAG, "BLE 串口服务就绪，设备名: %s（可用手机/电脑的 BLE 串口 App 连接）", dev_name);
    return ESP_OK;
}

bool bt_spp_is_connected(void)
{
    return s_bt_connected;
}
