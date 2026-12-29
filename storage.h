#pragma once

#include <Arduino.h>
#include "config.h"

bool storageBegin();
void loadConfig(ClockConfig &cfg);
bool saveConfig(const ClockConfig &cfg);
void resetConfig();

bool hasBg();
bool readBg(uint16_t *buf);          // buf 至少 TFT_W*TFT_H 个 uint16_t
bool writeBg(const uint16_t *buf);

// 中国大陆区域图帧（与 bg 同尺寸，更新时同步生成，平时不显示）
bool hasRegion();
bool readBgRegion(uint16_t *buf);
bool writeBgRegion(const uint16_t *buf);

String loadMeta();
void   saveMeta(const String &meta);
String loadRegionMeta();
void   saveRegionMeta(const String &meta);

// ---- 历史帧环形缓存（全盘与区域图各 48 帧，LittleFS 持久化，供回放）----
int  histCount(bool region = false);                    // 已缓存帧数 0..HIST_FRAMES
bool histWrite(const uint16_t *frame, bool region = false); // 追加一帧到对应环形缓存
bool histRead(int i, uint16_t *buf, bool region = false);   // 读第 i 帧，0=最旧 .. 最新
void histClearOne(bool region = false);                 // 只清空全盘或区域历史缓存
void histClear();                                       // 清空全部历史帧（配网重置时调用）
