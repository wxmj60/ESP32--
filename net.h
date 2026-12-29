#pragma once

#include <Arduino.h>
#include "config.h"

bool netConnectWifi(const ClockConfig &cfg, uint32_t timeoutMs = 9000);
bool netSyncNtp(uint8_t tzHours, uint32_t timeoutMs = 7000);

// 下载云图；若 Last-Modified 未变化返回 false（不分配 outBuf）
// 成功时 outBuf 为 PSRAM 缓冲，调用方必须 heap_caps_free()
bool netFetchImage(const char *url, const String &lastModified,
                   uint8_t **outBuf, size_t *outLen, String *outLastMod);

// 从官方 XML 清单解析最近 maxCount 张中国区域缩略图 URL（带 http: 前缀，按旧→新排列）
// 返回实际解析条数；outUrls 容量至少 maxCount（建议 <= HIST_FRAMES）
int  netFetchChinaUrls(String *outUrls, int maxCount);
// 仅取最新一张
bool netFetchChinaLatest(String *outUrl);

// 配网 / 参数配置门户（阻塞运行，直到保存或超时）
void netRunPortal(ClockConfig &cfg, uint32_t timeoutMs = 300000);
