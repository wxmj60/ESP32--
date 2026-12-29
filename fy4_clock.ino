/*
 * FY-4B 风云卫星全圆盘真彩云图时钟
 * ESP32-S3-N8R8 (DevKitC-1 v1.3) + 1.8" 128x160 ST7735S，开发板 USB 供电常亮
 * 上方 128x128：FY-4B 全圆盘真彩色（contain 缩放，完整圆盘）；下方 32px：HH:MM（NTP 校准）
 */
#include "config.h"
#include <WiFi.h>
#include <TFT_eSPI.h>
#include "storage.h"
#include "net.h"
#include "display.h"
#include <esp_sntp.h>

static ClockConfig cfg;
static uint16_t *bgBuf = nullptr;     // PSRAM: 全圆盘帧 128*160 RGB565 = 40960 B
static uint16_t *regionBuf = nullptr; // PSRAM: 中国大陆区域帧（平时不显示）
static uint16_t *curBg = nullptr;     // 当前显示缓冲（bgBuf 或 regionBuf）
static bool dispRegion = false;       // false=全圆盘 true=区域图
static uint8_t bootPressCount = 0;    // 本次开机的 BOOT 短按计数（重启归零）
static int lastMinute = -1;
static uint32_t lastNetCheckMs = 0;
static bool forceImage = false;
static bool bgReady = false;
static bool ntpSyncedThisBoot = false;

// 非阻塞回放状态机：历史帧数 > REPLAY_LOOP_THRESHOLD 时连续从头循环
struct ReplayState {
  bool     active = false;
  bool     region = false;
  bool     restoreRegion = false;  // 回放结束后恢复原显示模式（新图落地时原本处于区域模式）
  bool     loopNotified = false;
  uint32_t holdMs = 1000;
  uint32_t frameStartMs = 0;
  int      idx = 0;
};
static ReplayState g_replay;

static int localMinute(time_t now) {
  time_t local = now + (time_t)cfg.tzHours * 3600;
  struct tm ti;
  gmtime_r(&local, &ti);
  return ti.tm_hour * 60 + ti.tm_min;
}

// 历史帧回放（定义在下方）：region=false 回放全盘历史 / true 回放区域历史
static bool startReplay(uint32_t holdMs, bool region = false, bool restoreRegion = false);
static void stopReplay();
static void replayTick();

// 按当前显示模式推送画面：全盘 or 区域图（区域缺失时回落全盘）
static void showCurrent(time_t now) {
  if (dispRegion && readBgRegion(regionBuf)) {
    curBg = regionBuf;
    DBG("[DISP] mode=region\n");
  } else {
    if (!readBg(bgBuf)) return;
    curBg = bgBuf;
    dispRegion = false;
    DBG("[DISP] mode=full\n");
  }
  bgReady = true;
  pushFrame(curBg, now, cfg.tzHours);
  lastMinute = localMinute(now);
}

static void enterPortal() {
  tft.fillScreen(TFT_BLACK);
  tft.drawCentreString("AP: FY4-Clock", TFT_W / 2, 60, 1);
  tft.drawCentreString("PASS: 12345678", TFT_W / 2, 90, 1);
  tft.drawCentreString("192.168.4.1", TFT_W / 2, 120, 1);
  netRunPortal(cfg);
  ESP.restart();
}

// 下载并解码一张官方中国区域缩略图
static bool fetchAndDecodeChina(const String &url, uint16_t *frame) {
  uint8_t *jpeg = nullptr;
  size_t jpegLen = 0;
  if (!netFetchImage(url.c_str(), "", &jpeg, &jpegLen, nullptr)) {
    DBG("[IMG] china fetch failed: %s\n", url.c_str());
    return false;
  }
  bool ok = decodeChinaFrame(jpeg, jpegLen, frame);
  heap_caps_free(jpeg);
  if (!ok) DBG("[IMG] china decode failed: %s\n", url.c_str());
  return ok;
}

// 联网校时 + 检查云图更新；返回是否解码并缓存了新帧
static bool networkTick(time_t &now, bool force) {
  if (WiFi.status() != WL_CONNECTED && !netConnectWifi(cfg, 5000)) return false;

  bool needNtp = !ntpSyncedThisBoot || (now < 1700000000L) || (cfg.lastNtpEpoch == 0) ||
                 (now - cfg.lastNtpEpoch >= (uint32_t)DEFAULT_NTP_INTERVAL_HOUR * 3600);
  if (needNtp) {
    if (netSyncNtp(cfg.tzHours)) {
      ntpSyncedThisBoot = true;
      now = time(nullptr);
      cfg.lastNtpEpoch = (uint32_t)now;
      saveConfig(cfg);
    }
  }

  // ---- 1. 全圆盘真彩云图 ----
  DBG("[NET] check cache\n");
  String cachedMeta = loadMeta();
  DBG("[NET] meta=%s\n", cachedMeta.c_str());
  // v13: 区域图改用官方 FY-4B 中国区域真彩云图；版本变更强制重解码并清旧历史帧
  String prefix = String(URL_FULL_DISK) + "|v13|";
  bool metaOk = cachedMeta.startsWith(prefix);
  if (!metaOk) histClear();
  bool needRegion = !hasRegion();
  bool needImage = force || !hasBg() || !metaOk || needRegion ||
                   (cfg.lastImageEpoch == 0) ||
                   (now - cfg.lastImageEpoch >= (uint32_t)cfg.imageIntervalMin * 60);
  DBG("[NET] needImage=%d hasBg=%d hasRegion=%d lastImg=%u\n",
      (int)needImage, (int)hasBg(), (int)hasRegion(), (unsigned)cfg.lastImageEpoch);
  bool changed = false;
  if (needImage) {
    // 元数据/区域图缺失时不带 If-Modified-Since，确保拿到 200 完整图重建
    String lm = (metaOk && !needRegion) ? cachedMeta.substring(prefix.length()) : "";
    uint8_t *jpeg = nullptr;
    size_t jpegLen = 0;
    String newLm;
    if (netFetchImage(URL_FULL_DISK, lm, &jpeg, &jpegLen, &newLm)) {
      DBG("[IMG] decoding %u bytes\n", (unsigned)jpegLen);
      uint16_t *frame = (uint16_t *)heap_caps_malloc(TFT_W * TFT_H * sizeof(uint16_t),
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (frame) {
        if (decodeJpegToFrame(jpeg, jpegLen, frame)) {
          if (writeBg(frame)) {
            saveMeta(String(URL_FULL_DISK) + "|v13|" + newLm);
            if (histWrite(frame)) DBG("[HIST] full appended, total=%d\n", histCount(false));
            changed = true;
            DBG("[IMG] cached %s\n", FS_BG);
          }
        }
        heap_caps_free(frame);
      }
      heap_caps_free(jpeg);
    }
    cfg.lastImageEpoch = (uint32_t)now;
    saveConfig(cfg);
  }

  // ---- 2. 官方 FY-4B 中国区域真彩云图（XML 清单，URL 即版本标识）----
  static bool chinaBackfillDone = false;
  static uint32_t lastBackfillTryMs = 0;
  uint32_t msNow = millis();
  bool needBackfill = !chinaBackfillDone && histCount(true) < CHINA_BACKFILL_N &&
                      (msNow - lastBackfillTryMs >= 60000);
  if (needBackfill) lastBackfillTryMs = msNow;
  if (needImage || !loadRegionMeta().startsWith("v13|") || needBackfill) {
    String urls[CHINA_BACKFILL_N];
    int n = netFetchChinaUrls(urls, needBackfill ? CHINA_BACKFILL_N : 1);
    if (n > 0) {
      String wantMeta = String("v13|") + urls[n - 1];
      if (needBackfill) {
        uint16_t *rframe = (uint16_t *)heap_caps_malloc(TFT_W * TFT_H * sizeof(uint16_t),
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (rframe) {
          histClearOne(true);
          int ok = 0;
          DBG("[IMG] china backfill start (%d frames)\n", n);
          for (int i = 0; i < n; i++) {
            if (fetchAndDecodeChina(urls[i], rframe)) {
              if (histWrite(rframe, true)) ok++;
              if (i == n - 1 && writeBgRegion(rframe)) {
                saveRegionMeta(wantMeta);
                if (regionBuf) memcpy(regionBuf, rframe, TFT_W * TFT_H * sizeof(uint16_t));
                DBG("[IMG] region cached %s\n", FS_REGION);
              }
              DBG("[HIST] region backfill %d/%d\n", i + 1, n);
            }
          }
          heap_caps_free(rframe);
          DBG("[HIST] region backfill done, total=%d\n", histCount(true));
          if (ok >= 2) chinaBackfillDone = true;
        }
      } else if (loadRegionMeta() != wantMeta || !hasRegion()) {
        uint16_t *rframe = (uint16_t *)heap_caps_malloc(TFT_W * TFT_H * sizeof(uint16_t),
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (rframe) {
          if (fetchAndDecodeChina(urls[0], rframe)) {
            if (writeBgRegion(rframe)) {
              saveRegionMeta(wantMeta);
              if (histWrite(rframe, true)) DBG("[HIST] region appended, total=%d\n", histCount(true));
              if (regionBuf) memcpy(regionBuf, rframe, TFT_W * TFT_H * sizeof(uint16_t));
              DBG("[IMG] region cached %s\n", FS_REGION);
            }
          }
          heap_caps_free(rframe);
        }
      } else {
        DBG("[NET] china unchanged\n");
      }
    }
  }
  return changed;
}

// 短按反馈：顶部短暂显示当前模式与按压计数，随后恢复画面
static void showModeToast() {
  char msg[24];
  int idx = (bootPressCount & 3) == 0 ? 4 : (bootPressCount & 3);
  snprintf(msg, sizeof(msg), "%d/4 %s", idx, dispRegion ? "REGION" : "FULL");
  tft.fillRect(0, 0, TFT_W, 20, TFT_BLACK);
  tft.setTextColor(TFT_YELLOW, TFT_BLACK);
  tft.setTextSize(2);
  tft.setCursor(2, 4);
  tft.print(msg);
  delay(900);
  if (bgReady && curBg) pushFrame(curBg, time(nullptr), cfg.tzHours);
}

// 轮询 BOOT 键：短按循环切换显示（全盘→全盘→区域→区域），长按 3 秒进配网
static void handleButton() {
  if (digitalRead(PIN_BUTTON) != LOW) return;
  uint32_t t0 = millis();
  while (digitalRead(PIN_BUTTON) == LOW && millis() - t0 < 3500) delay(20);
  if (millis() - t0 >= 3000) {
    enterPortal();
  } else if (g_replay.active) {
    // 回放中短按 BOOT：立即退出循环，回到当前模式最新帧；不改变 1/2/3/4 计数
    DBG("[BTN] exit replay, count=%u\n", (unsigned)bootPressCount);
    stopReplay();
  } else {
    bootPressCount++;
    int pos = (bootPressCount & 3) == 0 ? 4 : (bootPressCount & 3);
    bool wantRegion = pos >= 3;
    DBG("[BTN] press=%u pos=%d -> %s\n", bootPressCount, pos, wantRegion ? "region" : "full");
    // 先按循环位置切换显示（1,2=全盘 3,4=区域），重启归零
    if (wantRegion != dispRegion) {
      dispRegion = wantRegion;
      showCurrent(time(nullptr));
    }
    showModeToast();
    // 第 2 次按：全盘历史回放；第 4 次按：区域历史回放
    if (pos == 2) {
      startReplay(1000, false);
    } else if (pos == 4) {
      dispRegion = true;
      if (!startReplay(1000, true)) showCurrent(time(nullptr));
    }
  }
}

static void stopReplay() {
  g_replay.active = false;
  dispRegion = g_replay.restoreRegion;
  showCurrent(time(nullptr));
}

// 启动历史帧回放（非阻塞）：从最旧到最新逐帧推屏，每帧保持 holdMs。
// 帧数 > REPLAY_LOOP_THRESHOLD 时播完不停止，继续从头循环（后台仍持续更新历史）。
static bool startReplay(uint32_t holdMs, bool region, bool restoreRegion) {
  int n = histCount(region);
  uint16_t *buf = region ? regionBuf : bgBuf;
  if (n < 2 || !buf) return false;
  g_replay.active = true;
  g_replay.region = region;
  g_replay.restoreRegion = restoreRegion;
  g_replay.loopNotified = false;
  g_replay.holdMs = holdMs;
  g_replay.idx = 0;
  g_replay.frameStartMs = millis();
  dispRegion = region;
  if (histRead(0, buf, region)) pushFrame(buf, time(nullptr), cfg.tzHours);
  DBG("[REPLAY] %s %d frames @%ums%s\n", region ? "REGION" : "FULL", n,
      (unsigned)holdMs, n > REPLAY_LOOP_THRESHOLD ? " LOOP" : "");
  return true;
}

// 由 loop() 驱动：到时推进一帧；播完若帧数 >24 则从头循环，否则停在最新帧
static void replayTick() {
  if (!g_replay.active) return;
  if (millis() - g_replay.frameStartMs < g_replay.holdMs) return;
  uint16_t *buf = g_replay.region ? regionBuf : bgBuf;
  int n = histCount(g_replay.region);
  if (n < 2) { stopReplay(); return; }
  g_replay.idx++;
  if (g_replay.idx >= n) {
    if (n > REPLAY_LOOP_THRESHOLD) {
      g_replay.idx = 0;
      if (!g_replay.loopNotified) {
        DBG("[REPLAY] continuous loop enabled (%d > %d)\n", n, REPLAY_LOOP_THRESHOLD);
        g_replay.loopNotified = true;
      }
    } else {
      stopReplay();   // 停在对应模式的最新帧
      return;
    }
  }
  if (histRead(g_replay.idx, buf, g_replay.region))
    pushFrame(buf, time(nullptr), cfg.tzHours);
  g_replay.frameStartMs = millis();
}

// 串口导出调试：收到 'D' 导出当前区域帧，'B' 导出全盘帧（裸 RGB565 二进制）
static void dumpFrame(const char *tag, const uint16_t *buf) {
  DBG("[DUMP] %s BEGIN %u\n", tag, (unsigned)(TFT_W * TFT_H * sizeof(uint16_t)));
  Serial.write((const uint8_t *)buf, TFT_W * TFT_H * sizeof(uint16_t));
  Serial.flush();
  DBG("[DUMP] %s END\n", tag);
}

static void handleSerialDump() {
  if (!Serial.available()) return;
  char c = (char)Serial.read();
  if (c == 'D' && regionBuf && bgReady) dumpFrame("REGION", regionBuf);
  else if (c == 'B' && bgBuf && bgReady) dumpFrame("BG", bgBuf);
  else if (c == 'T') {
    time_t now = time(nullptr);
    time_t local = now + (time_t)cfg.tzHours * 3600;
    struct tm ti;
    gmtime_r(&local, &ti);
    DBG("[TIME] UTC=%ld local=%02d:%02d tz=%u lastNtp=%u sntp=%d\n",
        (long)now, ti.tm_hour, ti.tm_min, cfg.tzHours,
        (unsigned)cfg.lastNtpEpoch, (int)sntp_get_sync_status());
    DBG("[HIST] full=%d region=%d psramFree=%u regionMeta=%s\n",
        histCount(false), histCount(true),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        loadRegionMeta().c_str());
    DBG("[REPLAY] active=%d region=%d idx=%d/%d hold=%ums loop=%d\n",
        (int)g_replay.active, (int)g_replay.region, g_replay.idx,
        histCount(g_replay.region), (unsigned)g_replay.holdMs,
        (int)(histCount(g_replay.region) > REPLAY_LOOP_THRESHOLD));
    const uint16_t *f = getDisplayFrame();
    if (f) dumpFrame("SCREEN", f);   // TFT 字节序，含时间条
  }
}

void setup() {
  Serial.begin(115200);
  delay(150);
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  pinMode(PIN_TFT_BL, OUTPUT);
  digitalWrite(PIN_TFT_BL, LOW);

  storageBegin();
  loadConfig(cfg);
  bgBuf = (uint16_t *)heap_caps_malloc(TFT_W * TFT_H * sizeof(uint16_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  regionBuf = (uint16_t *)heap_caps_malloc(TFT_W * TFT_H * sizeof(uint16_t),
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!bgBuf) {
    DBG("[FATAL] PSRAM unavailable\n");
    while (true) delay(1000);
  }
  if (!regionBuf) DBG("[WARN] region buffer alloc failed, region disabled\n");
  curBg = bgBuf;
  displayBegin(cfg.backlightPct);

  DBG("\n=== FY4-Clock v2 boot ===\n");
  DBG("SSID=%s imgInt=%u bl=%u tz=%u\n",
      cfg.ssid, cfg.imageIntervalMin, cfg.backlightPct, cfg.tzHours);

  if (digitalRead(PIN_BUTTON) == LOW) {
    uint32_t t0 = millis();
    while (digitalRead(PIN_BUTTON) == LOW && millis() - t0 < 3000) delay(50);
    if (millis() - t0 >= 3000) enterPortal();
  }
  if (!cfg.ssid[0]) enterPortal();

  // 断电重启且暂无法联网：用 NVS 中上次 NTP 校时值种入系统时钟（误差=断电时长），避免显示 08:00
  time_t now = time(nullptr);
  if (now < 1700000000L && cfg.lastNtpEpoch > 1700000000L) {
    struct timeval tv = { .tv_sec = (time_t)cfg.lastNtpEpoch, .tv_usec = 0 };
    settimeofday(&tv, nullptr);
    now = time(nullptr);
    DBG("[TIME] seeded from lastNtpEpoch=%u\n", (unsigned)cfg.lastNtpEpoch);
  }
  dispRegion = false;   // 开机总是从全圆盘开始，切换循环计数归零
  if (hasBg()) showCurrent(now);   // 先显示缓存画面，避免批量回填期间黑屏
  networkTick(now, false);
  showCurrent(now);
  readBgRegion(regionBuf);  // 区域帧常驻内存（不显示），供串口导出
  if (!bgReady) {
    tft.fillScreen(TFT_BLACK);
    tft.drawCentreString("NO IMAGE", TFT_W / 2, 60, 2);
    tft.drawCentreString("CHECK WIFI", TFT_W / 2, 96, 1);
  }
  // 开机回放：缓存中有 >=2 帧历史时，1 秒/帧遍历；>24 帧时连续从头循环，由 loop() 驱动
  if (bgReady) startReplay(1000, false);
  lastNetCheckMs = millis();
}

void loop() {
  handleButton();
  handleSerialDump();
  replayTick();

  time_t now = time(nullptr);
  uint32_t ms = millis();
  bool frameChanged = false;
  if (forceImage || ms - lastNetCheckMs >= 30000) {
    frameChanged = networkTick(now, forceImage);
    forceImage = false;
    lastNetCheckMs = ms;
    if (frameChanged) {
      bgReady = readBg(bgBuf);
      // 新帧落地：若已在回放中则不打断（历史滚动更新，循环自动纳入新帧）
      if (!g_replay.active) {
        bool wasRegion = dispRegion;
        if (!startReplay(3000, false, wasRegion)) {
          dispRegion = wasRegion;
          showCurrent(now);
        }
      }
    }
  }

  if (bgReady) {
    int m = localMinute(now);
    if (m != lastMinute) {
      lastMinute = m;
      refreshTimePatch(curBg ? curBg : bgBuf, now, cfg.tzHours);
    }
  }
  delay(100);
}
