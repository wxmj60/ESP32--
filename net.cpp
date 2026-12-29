#include "net.h"
#include "storage.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <time.h>
#include <esp_sntp.h>

#define MAX_IMAGE_BYTES  (2 * 1024 * 1024)
#define AP_SSID          "FY4-Clock"
#define AP_PASS          "12345678"

static DNSServer dnsServer;
static WebServer webServer(80);
static bool g_portalDone = false;
static ClockConfig *g_portalCfg = nullptr;

bool netConnectWifi(const ClockConfig &cfg, uint32_t timeoutMs) {
  if (!cfg.ssid[0]) return false;
  if (WiFi.status() == WL_CONNECTED) return true;
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(true);
  WiFi.begin(cfg.ssid, cfg.password);
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (WiFi.status() == WL_CONNECTED) {
      DBG("[WIFI] connected, IP=%s, RSSI=%d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
      return true;
    }
    delay(200);
  }
  DBG("[WIFI] connect timeout\n");
  return false;
}

bool netSyncNtp(uint8_t tzHours, uint32_t timeoutMs) {
  (void)tzHours;
  // 统一使用 UTC epoch，本地时区在渲染时叠加，避免双重偏移
  // 必须等待 SNTP 真正完成：断电重启后种子时间已 > 2023，仅判断 time() 会误判为已校时
  sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
  configTime(0, 0, NTP_SERVER_1, NTP_SERVER_2, NTP_SERVER_3);
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
      time_t now = time(nullptr);
      if (now > 1700000000L) {
        DBG("[NTP] synced UTC epoch=%ld\n", (long)now);
        return true;
      }
    }
    delay(200);
  }
  DBG("[NTP] sync timeout (status=%d)\n", (int)sntp_get_sync_status());
  return false;
}

bool netFetchImage(const char *url, const String &lastModified,
                   uint8_t **outBuf, size_t *outLen, String *outLastMod) {
  *outBuf = nullptr;
  *outLen = 0;
  if (WiFi.status() != WL_CONNECTED) return false;

  DBG("[HTTP] begin %s\n", url);
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(12000);
  if (!http.begin(url)) {
    DBG("[HTTP] begin failed: %s\n", url);
    return false;
  }
  static const char *collectKeys[] = {"Last-Modified", "ETag"};
  http.collectHeaders(collectKeys, 2);
  http.addHeader("User-Agent", HTTP_UA);
  http.addHeader("Referer", HTTP_REFERER);
  if (lastModified.length() > 0) http.addHeader("If-Modified-Since", lastModified);

  DBG("[HTTP] GET %s\n", url);
  int code = http.GET();
  DBG("[HTTP] code=%d\n", code);
  String lm = http.header("Last-Modified");
  if (lm.length() == 0) lm = http.header("ETag");
  if (outLastMod) *outLastMod = lm;

  if (code == 304) {
    DBG("[HTTP] 304 not modified\n");
    http.end();
    return false;
  }
  if (code != 200) {
    DBG("[HTTP] status=%d\n", code);
    http.end();
    return false;
  }

  int expected = http.getSize();
  if (expected < 1024 || expected > MAX_IMAGE_BYTES) {
    DBG("[HTTP] bad size=%d\n", expected);
    http.end();
    return false;
  }

  uint8_t *buf = (uint8_t *)heap_caps_malloc(expected, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf) {
    DBG("[HTTP] PSRAM alloc %d failed\n", expected);
    http.end();
    return false;
  }

  WiFiClient *stream = http.getStreamPtr();
  int got = 0;
  uint32_t t0 = millis();
  while (got < expected && millis() - t0 < 15000) {
    int n = stream->readBytes((char *)(buf + got), expected - got);
    if (n <= 0) {
      if (stream->connected() || !stream->available()) { delay(10); continue; }
      break;
    }
    got += n;
  }
  http.end();

  if (got != expected || buf[0] != 0xFF || buf[1] != 0xD8 ||
      buf[got - 2] != 0xFF || buf[got - 1] != 0xD9) {
    DBG("[HTTP] incomplete or invalid JPEG (%d/%d)\n", got, expected);
    heap_caps_free(buf);
    return false;
  }

  DBG("[HTTP] downloaded %d bytes, Last-Modified=%s\n", got, lm.c_str());
  *outBuf = buf;
  *outLen = (size_t)got;
  return true;
}

int netFetchChinaUrls(String *outUrls, int maxCount) {
  if (!outUrls || maxCount <= 0 || WiFi.status() != WL_CONNECTED) return 0;
  if (maxCount > HIST_FRAMES) maxCount = HIST_FRAMES;
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(12000);
  if (!http.begin(URL_CHINA_XML)) return 0;
  int code = http.GET();
  if (code != 200) {
    DBG("[XML] code=%d\n", code);
    http.end();
    return 0;
  }
  int expected = http.getSize();
  if (expected < 200 || expected > 256 * 1024) {
    http.end();
    return 0;
  }
  String xml;
  xml.reserve(expected);
  WiFiClient *stream = http.getStreamPtr();
  uint8_t buf[1024];
  uint32_t t0 = millis();
  while (xml.length() < expected && millis() - t0 < 15000) {
    int n = stream->readBytes((char *)buf, min((int)sizeof(buf), expected - (int)xml.length()));
    if (n <= 0) { delay(10); continue; }
    xml.concat((const char *)buf, n);
  }
  http.end();

  String tmp[HIST_FRAMES];
  int n = 0;
  const char *key = "url=\"//img.nsmc.org.cn/";
  int pos = xml.indexOf(key);
  while (pos >= 0 && n < maxCount) {
    int s = pos + 5;                  // 跳过 url="
    int e = xml.indexOf('"', s);
    if (e < 0) break;
    String path = xml.substring(s, e);
    if (path.endsWith("-thumb.JPG")) tmp[n++] = "http:" + path;
    pos = xml.indexOf(key, e + 1);
  }
  // XML 按时间新→旧排列，逆序输出为旧→新，便于按时间顺序回放
  for (int i = 0; i < n; i++) outUrls[i] = tmp[n - 1 - i];
  DBG("[XML] %d urls (oldest->newest), latest=%s\n", n,
      n > 0 ? outUrls[n - 1].c_str() : "-");
  return n;
}

bool netFetchChinaLatest(String *outUrl) {
  String u;
  if (netFetchChinaUrls(&u, 1) < 1) return false;
  if (outUrl) *outUrl = u;
  return true;
}

static String htmlEscape(const String &s) {
  String out;
  out.reserve(s.length() + 16);
  for (int i = 0; i < s.length(); i++) {
    char c = s.charAt(i);
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else if (c == '"') out += "&quot;";
    else out += c;
  }
  return out;
}

static void handleRoot() {
  ClockConfig &cfg = *g_portalCfg;
  String page = F(
    "<!doctype html><html lang=zh-CN><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>FY-4B 卫星云图时钟 · 配置</title>"
    "<style>body{font-family:system-ui,sans-serif;background:#0d1420;color:#e6edf5;"
    "max-width:440px;margin:24px auto;padding:0 16px}h1{font-size:20px;color:#7fd1ff}"
    "label{display:block;margin:14px 0 5px;font-size:14px;color:#a9bdd2}"
    "input,select{width:100%;box-sizing:border-box;padding:10px;border-radius:8px;"
    "border:1px solid #2c4057;background:#162335;color:#fff;font-size:15px}"
    "button{margin-top:22px;width:100%;padding:12px;border:0;border-radius:8px;"
    "background:#1f8fd6;color:#fff;font-size:16px;font-weight:600}"
    "small{color:#7f95ad;display:block;margin-top:8px;line-height:1.5}</style></head><body>"
    "<h1>风云四号卫星云图时钟</h1>"
    "<form action=/save method=post>"
    "<label>WiFi 名称</label><input name=ssid maxlength=32 value='");
  page += htmlEscape(cfg.ssid);
  page += F("'><label>WiFi 密码</label><input name=pass type=password maxlength=64 value='");
  page += htmlEscape(cfg.password);
  page += F("'><label>全圆盘真彩云图更新间隔（分钟）</label><select name=imgMin>");
  static const int mins[] = {5, 15, 30, 60, 120, 240};
  for (int m : mins) {
    page += "<option value=" + String(m) + (cfg.imageIntervalMin == m ? " selected" : "") + ">" + String(m) + " 分钟</option>";
  }
  page += F("</select><label>背光亮度</label><select name=blPct>");
  static const int bls[] = {15, 25, 35, 50, 70, 100};
  for (int b : bls) {
    page += "<option value=" + String(b) + (cfg.backlightPct == b ? " selected" : "") + ">" + String(b) + "%</option>";
  }
  page += F("</select><label>时区（UTC 偏移小时）</label><input name=tz type=number min=0 max=14 value=");
  page += String(cfg.tzHours);
  page += F("><button type=submit>保存并重启</button></form>"
    "<small>背景固定为 FY-4B 全圆盘真彩色，缩放到屏幕上方 128×128；下方显示 HH:MM。"
    "保存后设备重启并联网校时。运行中按住 BOOT 键 3 秒可重新进入本页；短按 BOOT 键循环切换云图更新间隔并立即拉图。</small></body></html>");
  webServer.send(200, "text/html; charset=utf-8", page);
}

static void handleSave() {
  ClockConfig &cfg = *g_portalCfg;
  strlcpy(cfg.ssid, webServer.arg("ssid").c_str(), sizeof(cfg.ssid));
  strlcpy(cfg.password, webServer.arg("pass").c_str(), sizeof(cfg.password));

  int v;
  v = webServer.arg("imgMin").toInt(); if (v >= 5 && v <= 240) cfg.imageIntervalMin = v;
  v = webServer.arg("blPct").toInt();  if (v >= 5 && v <= 100) cfg.backlightPct = v;
  v = webServer.arg("tz").toInt();     if (v >= 0 && v <= 14)  cfg.tzHours = v;
  cfg.lastNtpEpoch = 0;   // 强制重启后立即校时
  cfg.lastImageEpoch = 0; // 强制拉取最新云图

  webServer.send(200, "text/html; charset=utf-8",
    "<!doctype html><meta charset=utf-8><body style='font-family:system-ui;background:#0d1420;color:#e6edf5;padding:32px'>"
    "<h2>配置已保存，正在重启…</h2><p>设备将连接 WiFi、校准时间并更新云图。</p></body>");
  saveConfig(cfg);
  g_portalDone = true;
}

void netRunPortal(ClockConfig &cfg, uint32_t timeoutMs) {
  g_portalCfg = &cfg;
  g_portalDone = false;
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);
  IPAddress ip = WiFi.softAPIP();
  DBG("[PORTAL] AP=%s pass=%s IP=%s\n", AP_SSID, AP_PASS, ip.toString().c_str());

  dnsServer.setErrorReplyCode(DNSReplyCode::NoError);
  dnsServer.start(53, "*", ip);
  webServer.on("/", HTTP_GET, handleRoot);
  webServer.on("/save", HTTP_POST, handleSave);
  webServer.onNotFound(handleRoot);
  webServer.begin();

  uint32_t t0 = millis();
  while (!g_portalDone && millis() - t0 < timeoutMs) {
    dnsServer.processNextRequest();
    webServer.handleClient();
    delay(5);
  }
  webServer.stop();
  dnsServer.stop();
}
