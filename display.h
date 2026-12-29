#pragma once

#include <Arduino.h>
#include <TFT_eSPI.h>
#include <time.h>
#include "config.h"

extern TFT_eSPI tft;

bool displayBegin(uint8_t backlightPct);
void displaySetBacklight(uint8_t pct);

// 将全圆盘 JPEG 解码并 contain 缩放到上方 128x128 RGB565（下方 32px 时间条填纯黑）
bool decodeJpegToFrame(const uint8_t *jpeg, size_t len, uint16_t *bg);

// 将官方 FY-4B 中国区域真彩云图解码到区域帧（按 GLL 投影叠加国界/九段线与无锡红点）
bool decodeChinaFrame(const uint8_t *jpeg, size_t len, uint16_t *region);

// 全屏推送云图 + 底部 HH:MM
void pushFrame(const uint16_t *bg, time_t now, uint8_t tzHours);
// 返回最近一次推屏的帧（TFT 字节序，含时间条），用于串口诊断
const uint16_t *getDisplayFrame();
// 仅刷新底部时间条（分钟变化时调用，避免重传整屏）
void refreshTimePatch(const uint16_t *bg, time_t now, uint8_t tzHours);
