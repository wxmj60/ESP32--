#include "storage.h"
#include <Preferences.h>
#include <LittleFS.h>

static const size_t BG_BYTES = (size_t)TFT_W * TFT_H * sizeof(uint16_t);
static Preferences prefs;

bool storageBegin() {
  if (!LittleFS.begin(false)) {
    DBG("[FS] LittleFS mount failed, formatting...\n");
    if (!LittleFS.begin(true)) {
      DBG("[FS] LittleFS format failed\n");
      return false;
    }
  }
  return true;
}

void loadConfig(ClockConfig &cfg) {
  memset(&cfg, 0, sizeof(cfg));
  cfg.imageIntervalMin = DEFAULT_IMAGE_INTERVAL_MIN;
  cfg.tzHours          = DEFAULT_TZ_HOURS;
  cfg.backlightPct     = DEFAULT_BACKLIGHT_PCT;

#if __has_include("secrets.h")
#include "secrets.h"
  if (strlen(WIFI_SSID) > 0) {
    strlcpy(cfg.ssid, WIFI_SSID, sizeof(cfg.ssid));
    strlcpy(cfg.password, WIFI_PASS, sizeof(cfg.password));
  }
#endif

  prefs.begin(NVS_NAMESPACE, false);
  if (prefs.isKey("cfg")) {
    ClockConfig saved;
    if (prefs.getBytes("cfg", &saved, sizeof(saved)) == sizeof(saved)) {
      if (saved.ssid[0])        strlcpy(cfg.ssid, saved.ssid, sizeof(cfg.ssid));
      if (saved.password[0] || saved.ssid[0]) strlcpy(cfg.password, saved.password, sizeof(cfg.password));
      if (saved.imageIntervalMin >= 5 && saved.imageIntervalMin <= 240) cfg.imageIntervalMin = saved.imageIntervalMin;
      if (saved.tzHours <= 14)                                          cfg.tzHours          = saved.tzHours;
      if (saved.backlightPct >= 5 && saved.backlightPct <= 100)         cfg.backlightPct     = saved.backlightPct;
      cfg.lastNtpEpoch   = saved.lastNtpEpoch;
      cfg.lastImageEpoch = saved.lastImageEpoch;
    }
  }
  prefs.end();
}

bool saveConfig(const ClockConfig &cfg) {
  prefs.begin(NVS_NAMESPACE, false);
  size_t n = prefs.putBytes("cfg", &cfg, sizeof(cfg));
  prefs.end();
  return n == sizeof(cfg);
}

void resetConfig() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.clear();
  prefs.end();
  LittleFS.remove(FS_BG);
  LittleFS.remove(FS_REGION);
  LittleFS.remove(FS_META);
  LittleFS.remove(FS_REGION_META);
  histClear();
}

bool hasBg() {
  if (!LittleFS.exists(FS_BG)) return false;
  File f = LittleFS.open(FS_BG, "r");
  if (!f) return false;
  bool ok = (f.size() == BG_BYTES);
  f.close();
  return ok;
}

bool readBg(uint16_t *buf) {
  if (!buf || !hasBg()) return false;
  File f = LittleFS.open(FS_BG, "r");
  if (!f) return false;
  size_t got = f.read((uint8_t *)buf, BG_BYTES);
  f.close();
  return got == BG_BYTES;
}

bool writeBg(const uint16_t *buf) {
  if (!buf) return false;
  File f = LittleFS.open(FS_BG, "w");
  if (!f) return false;
  size_t written = f.write((const uint8_t *)buf, BG_BYTES);
  f.close();
  return written == BG_BYTES;
}

bool hasRegion() {
  if (!LittleFS.exists(FS_REGION)) return false;
  File f = LittleFS.open(FS_REGION, "r");
  if (!f) return false;
  bool ok = (f.size() == BG_BYTES);
  f.close();
  return ok;
}

bool readBgRegion(uint16_t *buf) {
  if (!buf || !hasRegion()) return false;
  File f = LittleFS.open(FS_REGION, "r");
  if (!f) return false;
  size_t got = f.read((uint8_t *)buf, BG_BYTES);
  f.close();
  return got == BG_BYTES;
}

bool writeBgRegion(const uint16_t *buf) {
  if (!buf) return false;
  File f = LittleFS.open(FS_REGION, "w");
  if (!f) return false;
  size_t written = f.write((const uint8_t *)buf, BG_BYTES);
  f.close();
  return written == BG_BYTES;
}

String loadMeta() {
  File f = LittleFS.open(FS_META, "r");
  if (!f) return "";
  String s = f.readString();
  f.close();
  s.trim();
  return s;
}

void saveMeta(const String &meta) {
  File f = LittleFS.open(FS_META, "w");
  if (!f) return;
  f.print(meta);
  f.close();
}

String loadRegionMeta() {
  File f = LittleFS.open(FS_REGION_META, "r");
  if (!f) return "";
  String s = f.readString();
  f.close();
  s.trim();
  return s;
}

void saveRegionMeta(const String &meta) {
  File f = LittleFS.open(FS_REGION_META, "w");
  if (!f) return;
  f.print(meta);
  f.close();
}

// ---------------- 历史帧双环形缓存（全盘/区域各 48 帧，LittleFS 持久化）----------------
struct HistIdx { uint16_t magic; uint16_t count; uint16_t head; uint16_t rsv; };
struct HistBank {
  const char *filePat;   // 帧文件名模板（槽号 %02d）
  const char *idxFile;   // 索引文件
  const char *name;      // 日志用名称
  HistIdx idx;
  bool loaded;
};
static HistBank histBanks[2] = {
  { "/h%02d.rgb",  "/hist.idx",   "FULL",   { 0xA5A5, 0, 0, 0 }, false },
  { "/r%02d.rgb",  "/hist_r.idx", "REGION", { 0xA5A5, 0, 0, 0 }, false },
};

static HistBank *histGet(bool region) {
  HistBank *b = &histBanks[region ? 1 : 0];
  if (b->loaded) return b;
  b->loaded = true;
  File f = LittleFS.open(b->idxFile, "r");
  if (!f) return b;
  HistIdx tmp;
  bool ok = f.read((uint8_t *)&tmp, sizeof(tmp)) == sizeof(tmp) &&
            tmp.magic == 0xA5A5 && tmp.count <= HIST_FRAMES && tmp.head < HIST_FRAMES;
  f.close();
  if (ok) b->idx = tmp;
  DBG("[HIST] %s idx: count=%u head=%u\n", b->name, b->idx.count, b->idx.head);
  return b;
}

static void histSaveIdx(HistBank *b) {
  File f = LittleFS.open(b->idxFile, "w");
  if (!f) return;
  f.write((uint8_t *)&b->idx, sizeof(HistIdx));
  f.close();
}

int histCount(bool region) {
  return histGet(region)->idx.count;
}

bool histWrite(const uint16_t *frame, bool region) {
  if (!frame) return false;
  HistBank *b = histGet(region);
  int newHead = (b->idx.head + 1) % HIST_FRAMES;
  char path[16];
  snprintf(path, sizeof(path), b->filePat, newHead);
  File f = LittleFS.open(path, "w");
  if (!f) {
    DBG("[HIST] %s open %s failed\n", b->name, path);
    return false;
  }
  size_t w = f.write((const uint8_t *)frame, BG_BYTES);
  f.close();
  if (w != BG_BYTES) {
    DBG("[HIST] %s write %s short (%u/%u)\n", b->name, path, (unsigned)w, (unsigned)BG_BYTES);
    return false;
  }
  b->idx.head = newHead;
  if (b->idx.count < HIST_FRAMES) b->idx.count++;
  histSaveIdx(b);   // 帧写成功后才更新索引，避免掉电时索引指向残帧
  return true;
}

bool histRead(int i, uint16_t *buf, bool region) {
  if (!buf) return false;
  HistBank *b = histGet(region);
  if (i < 0 || i >= b->idx.count) return false;
  int slot = (b->idx.head + HIST_FRAMES - b->idx.count + 1 + i) % HIST_FRAMES;
  char path[16];
  snprintf(path, sizeof(path), b->filePat, slot);
  File f = LittleFS.open(path, "r");
  if (!f) return false;
  bool ok = (f.size() == BG_BYTES);
  size_t got = ok ? f.read((uint8_t *)buf, BG_BYTES) : 0;
  f.close();
  return ok && got == BG_BYTES;
}

void histClearOne(bool region) {
  char path[16];
  HistBank *b = histGet(region);
  for (int s = 0; s < HIST_FRAMES; s++) {
    snprintf(path, sizeof(path), b->filePat, s);
    LittleFS.remove(path);
  }
  LittleFS.remove(b->idxFile);
  b->idx = { 0xA5A5, 0, 0, 0 };
  b->loaded = false;
}

void histClear() {
  histClearOne(false);
  histClearOne(true);
}
