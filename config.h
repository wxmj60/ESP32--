#pragma once

#include <Arduino.h>

// ---------------- 引脚定义（ESP32-S3-WROOM-1-N8R8 / DevKitC-1 v1.3）----------------
// 避开 Strapping(0/3/45/46)、USB(19/20)、Flash/OPI-PSRAM(26..37)、UART0(43/44)
// 屏幕 8 针（白点侧起）：BLK CS DC RST SDA SCL VDD GND
#define PIN_TFT_BL     15      // -> BLK（经 100Ω 限流）
#define PIN_TFT_CS     10      // -> CS
#define PIN_TFT_DC     13      // -> DC
#define PIN_TFT_RST    14      // -> RST
#define PIN_TFT_MOSI   11      // -> SDA
#define PIN_TFT_SCLK   12      // -> SCL
#define PIN_BUTTON     0       // BOOT 键：短按切更新频率 / 长按 3 秒进配网

// ---------------- 显示屏 1.8" 128x160 ST7735S ----------------
#define TFT_W          128
#define TFT_H          160
#define IMG_H          128     // 上方 128x128：全圆盘真彩色云图（contain 缩放）
#define BAR_Y          128     // 下方 y=128..159：时间条
#define BAR_H          (TFT_H - BAR_Y)
#define TFT_SPI_MHZ    27      // ST7735S 官方建议 <= 27MHz

// ---------------- 国家卫星气象中心 FY-4B 实时云图直链 ----------------
// 地球同步轨道全圆盘真彩色（GCLR），HTTP 直连免 TLS 开销；实测 2026-12-27 实时更新
#define URL_FULL_DISK  "http://img.nsmc.org.cn/CLOUDIMAGE/FY4B/AGRI/THUMBNAIL/FY4B_AGRI_DISK_GCLR.jpg"
// FY-4B 中国区域真彩色云图（等经纬度投影 GLL，自带国界/九段线）最新帧清单
#define URL_CHINA_XML  "http://img.nsmc.org.cn/CLOUDIMAGE/FY4B/AGRI/GCLR/SEC/xml/FY4B-china-72h.xml"

#define HTTP_UA        "ESP32S3-FY4-Clock/2.0"
#define HTTP_REFERER   "https://www.nsmc.org.cn/"
#define NTP_SERVER_1   "ntp.aliyun.com"
#define NTP_SERVER_2   "time1.aliyun.com"
#define NTP_SERVER_3   "pool.ntp.org"

// ---------------- 默认值（USB 常亮模式）----------------
#define DEFAULT_IMAGE_INTERVAL_MIN   30     // 云图更新间隔（可调 5..240 分钟）
#define DEFAULT_BACKLIGHT_PCT        70     // 背光亮度 5..100%
#define DEFAULT_TZ_HOURS             8      // 北京时间 UTC+8
#define DEFAULT_NTP_INTERVAL_HOUR    6      // 每 6 小时 NTP 校准一次

// ---------------- 存储键名 ----------------
#define NVS_NAMESPACE   "fy4clock2"
#define FS_BG           "/bg.rgb"           // 128*160*2 = 40960 B，LittleFS
#define FS_REGION       "/region.rgb"       // FY-4B 官方中国区域图帧，与 bg 同尺寸
#define FS_META         "/meta.txt"         // 保存 url|Last-Modified（全盘）
#define FS_REGION_META  "/region_meta.txt"  // 保存 v12|<中国区图 URL>
#define HIST_FRAMES     48                  // 历史帧环形缓存容量（48*40KB≈1.9MB，LittleFS）
#define CHINA_BACKFILL_N 10                 // 开机从官方 XML 批量回填最近 10 张中国区域图
#define REPLAY_LOOP_THRESHOLD 24            // 历史帧数 >24 时回放连续从头循环，不再停在最新帧

// ---------------- 配置结构（NVS 持久化）----------------
struct ClockConfig {
  char     ssid[33];
  char     password[65];
  uint16_t imageIntervalMin;
  uint8_t  tzHours;
  uint8_t  backlightPct;
  uint32_t lastNtpEpoch;
  uint32_t lastImageEpoch;
};

// ---------------- 自检与调试 ----------------
#ifndef FY4_DEBUG
#define FY4_DEBUG 1
#endif
#if FY4_DEBUG
#define DBG(...) Serial.printf(__VA_ARGS__)
#else
#define DBG(...) ((void)0)
#endif
