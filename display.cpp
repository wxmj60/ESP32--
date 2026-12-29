#include "display.h"
#include <FS.h>
using fs::File;   // TFT_eSPI 定义了 FS_NO_GLOBALS，JPEGDEC.h 需要全局 File 别名
#include <JPEGDEC.h>
#include <stdlib.h>
#include "border.h"

TFT_eSPI tft = TFT_eSPI();

// 5x7 点阵字模：0-9 与 ':'
static const uint8_t FONT5x7[11][7] = {
  {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, // 0
  {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, // 1
  {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, // 2
  {0x1F,0x02,0x04,0x06,0x01,0x11,0x0E}, // 3
  {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, // 4
  {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, // 5
  {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, // 6
  {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, // 7
  {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, // 8
  {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, // 9
  {0x00,0x04,0x04,0x00,0x04,0x04,0x00}  // :
};

static const uint16_t BAR_BG     = 0x0000; // 纯黑底（无绿色色块）
static const uint16_t BAR_TEXT   = 0xFFFF; // 白色时间

static uint16_t *g_decodeBuf = nullptr;
static int g_decodeW = 0, g_decodeH = 0;
// JPEGIMAGE 内含 Huffman/像素/MCU 缓冲（约 40KB），必须静态分配，不能放 8KB 任务栈
static JPEGDEC decoder;

static int jpegDrawCallback(JPEGDRAW *pDraw) {
  if (!g_decodeBuf) return 0;
  int x0 = max(0, (int)pDraw->x);
  int y0 = max(0, (int)pDraw->y);
  int x1 = min(g_decodeW, (int)pDraw->x + pDraw->iWidth);
  int y1 = min(g_decodeH, (int)pDraw->y + pDraw->iHeight);
  if (x0 >= x1 || y0 >= y1) return 1;
  int srcX = x0 - (int)pDraw->x;
  int rowBytes = (x1 - x0) * (int)sizeof(uint16_t);
  for (int y = y0; y < y1; y++) {
    const uint16_t *src = pDraw->pPixels + (y - (int)pDraw->y) * pDraw->iWidth + srcX;
    uint16_t *dst = g_decodeBuf + y * g_decodeW + x0;
    memcpy(dst, src, rowBytes);
  }
  return 1;
}

bool displayBegin(uint8_t backlightPct) {
  tft.init();
  tft.setRotation(0);
  tft.fillScreen(TFT_BLACK);

#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(PIN_TFT_BL, 5000, 8);
#else
  ledcSetup(0, 5000, 8);
  ledcAttachPin(PIN_TFT_BL, 0);
#endif
  displaySetBacklight(backlightPct);
  return true;
}

void displaySetBacklight(uint8_t pct) {
  uint8_t duty = (uint8_t)(255L * constrain((int)pct, 0, 100) / 100);
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(PIN_TFT_BL, duty);
#else
  ledcWrite(0, duty);
#endif
}

// 黄色中国国界叠加（含九段线）：数据由 tools/gen_border.py 预投影生成，
// 折线存于 PROGMEM，0xFF 分隔。与云图 contain 缩放几何一一对应。
static void drawLineBuf(uint16_t *bg, int x0, int y0, int x1, int y1, uint16_t color) {
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  while (true) {
    if (x0 >= 0 && x0 < TFT_W && y0 >= 0 && y0 < IMG_H) bg[y0 * TFT_W + x0] = color;
    if (x0 == x1 && y0 == y1) break;
    int e2 = 2 * err;
    if (e2 >= dy) { err += dy; x0 += sx; }
    if (e2 <= dx) { err += dx; y0 += sy; }
  }
}

static void drawBorderData(uint16_t *bg, const uint8_t *data, uint16_t len) {
  uint16_t x0 = 0xFFFF, y0 = 0xFFFF;   // 0xFFFF 表示无当前起点
  for (uint16_t k = 0; k < len; k += 2) {
    uint8_t x = pgm_read_byte(&data[k]);
    uint8_t y = pgm_read_byte(&data[k + 1]);
    if (x == 0xFF) {
      x0 = y0 = 0xFFFF;                // 折线结束
      continue;
    }
    if (x0 != 0xFFFF) drawLineBuf(bg, x0, y0, x, y, BORDER_COLOR_RGB565);
    x0 = x; y0 = y;
  }
}

static void drawMarkers(uint16_t *bg) {
  for (int i = 0; i < MARKER_N; i++) {
    int cx = pgm_read_byte(&MARKER_X[i]);
    int cy = pgm_read_byte(&MARKER_Y[i]);
    uint16_t color = pgm_read_word(&MARKER_COLOR[i]);
    for (int dy = -1; dy <= 1; dy++) {
      int y = cy + dy;
      if (y < 0 || y >= IMG_H) continue;
      for (int dx = -1; dx <= 1; dx++) {
        int x = cx + dx;
        if (x < 0 || x >= TFT_W) continue;
        bg[y * TFT_W + x] = color;
      }
    }
  }
}

// BOX 面积平均下采样：contain 缩放到上方 128x128，其余填黑，底部填时间条底色
static void boxScaleToImage(uint16_t *dst, int srcW, int srcH, int dw, int dh, int ox, int oy) {
  float invX = (float)srcW / dw;
  float invY = (float)srcH / dh;
  for (int y = 0; y < IMG_H; y++) {
    uint16_t *drow = dst + y * TFT_W;
    if (y < oy || y >= oy + dh) {
      memset(drow, 0, TFT_W * sizeof(uint16_t));
      continue;
    }
    int sy0 = max(0, (int)floorf((y - oy) * invY));
    int sy1 = min(srcH, max(sy0 + 1, (int)ceilf((y + 1 - oy) * invY)));
    for (int x = 0; x < TFT_W; x++) {
      if (x < ox || x >= ox + dw) { drow[x] = 0x0000; continue; }
      int sx0 = max(0, (int)floorf((x - ox) * invX));
      int sx1 = min(srcW, max(sx0 + 1, (int)ceilf((x + 1 - ox) * invX)));
      uint32_t r = 0, g = 0, b = 0, n = 0;
      for (int sy = sy0; sy < sy1; sy++) {
        const uint16_t *srow = g_decodeBuf + sy * srcW;
        for (int sx = sx0; sx < sx1; sx++) {
          uint16_t p = srow[sx];
          r += (p >> 11) & 0x1F;
          g += (p >> 5) & 0x3F;
          b += p & 0x1F;
          n++;
        }
      }
      drow[x] = ((r / n) << 11) | ((g / n) << 5) | (b / n);
    }
  }
}

// 解码 1:1 JPEG 到 PSRAM 缓冲（供 boxScaleToImage 使用）
static bool decodeJpegRaw(const uint8_t *jpeg, size_t len) {
  if (!jpeg || len < 4 || jpeg[0] != 0xFF || jpeg[1] != 0xD8) return false;
  if (!decoder.openRAM((uint8_t *)jpeg, (int)len, jpegDrawCallback)) {
    DBG("[IMG] JPEG open failed\n");
    return false;
  }
  int srcW = decoder.getWidth();
  int srcH = decoder.getHeight();
  if (srcW <= 0 || srcH <= 0 || srcW > 4096 || srcH > 4096) {
    decoder.close();
    return false;
  }
  size_t decodeBytes = (size_t)srcW * srcH * sizeof(uint16_t);
  g_decodeBuf = (uint16_t *)heap_caps_malloc(decodeBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!g_decodeBuf) {
    DBG("[IMG] PSRAM alloc %u failed\n", (unsigned)decodeBytes);
    decoder.close();
    return false;
  }
  g_decodeW = srcW;
  g_decodeH = srcH;
  memset(g_decodeBuf, 0, decodeBytes);
  int rc = decoder.decode(0, 0, 0);
  decoder.close();
  if (!rc) {
    heap_caps_free(g_decodeBuf);
    g_decodeBuf = nullptr;
    g_decodeW = g_decodeH = 0;
    DBG("[IMG] JPEG decode failed\n");
    return false;
  }
  return true;
}

static void freeDecodeRaw() {
  heap_caps_free(g_decodeBuf);
  g_decodeBuf = nullptr;
  g_decodeW = g_decodeH = 0;
}

bool decodeJpegToFrame(const uint8_t *jpeg, size_t len, uint16_t *bg) {
  if (!bg || !decodeJpegRaw(jpeg, len)) return false;
  int srcW = g_decodeW, srcH = g_decodeH;
  float scale = min((float)TFT_W / srcW, (float)IMG_H / srcH);
  int dw = max(1, (int)roundf(srcW * scale));
  int dh = max(1, (int)roundf(srcH * scale));
  int ox = (TFT_W - dw) / 2;
  int oy = (IMG_H - dh) / 2;
  boxScaleToImage(bg, srcW, srcH, dw, dh, ox, oy);
  drawBorderData(bg, BORDER_DATA, BORDER_DATA_LEN);
  drawMarkers(bg);
  for (int y = BAR_Y; y < TFT_H; y++) {
    uint16_t *drow = bg + y * TFT_W;
    for (int x = 0; x < TFT_W; x++) drow[x] = BAR_BG;
  }

  freeDecodeRaw();
  DBG("[IMG] decoded %dx%d -> %dx%d @(%d,%d) scale=%.3f\n",
      srcW, srcH, dw, dh, ox, oy, scale);
  return true;
}

// 官方 FY-4B 中国区域真彩色云图（等经纬度投影，自带国界/九段线）→ 128x128 图像区
// 无锡红点按等经纬度地标标定坐标叠加；底部时间条填纯黑
bool decodeChinaFrame(const uint8_t *jpeg, size_t len, uint16_t *region) {
  if (!region || !decodeJpegRaw(jpeg, len)) return false;
  int srcW = g_decodeW, srcH = g_decodeH;
  float scale = min((float)TFT_W / srcW, (float)IMG_H / srcH);
  int dw = max(1, (int)roundf(srcW * scale));
  int dh = max(1, (int)roundf(srcH * scale));
  int ox = (TFT_W - dw) / 2;
  int oy = (IMG_H - dh) / 2;
  boxScaleToImage(region, srcW, srcH, dw, dh, ox, oy);
  // 官方图自带国界经 13:1 下采样后被稀释，叠加等经纬度标定的清晰黄线
  drawBorderData(region, CHINA_BORDER_DATA, CHINA_BORDER_DATA_LEN);

  for (int i = 0; i < CHINA_MARKER_N; i++) {
    int cx = pgm_read_byte(&CHINA_MARKER_X[i]);
    int cy = pgm_read_byte(&CHINA_MARKER_Y[i]);
    uint16_t color = pgm_read_word(&MARKER_COLOR[i]);
    for (int dy = -1; dy <= 1; dy++) {
      int y = cy + dy;
      if (y < 0 || y >= IMG_H) continue;
      for (int dx = -1; dx <= 1; dx++) {
        int x = cx + dx;
        if (x >= 0 && x < TFT_W) region[y * TFT_W + x] = color;
      }
    }
  }
  for (int y = BAR_Y; y < TFT_H; y++) {
    uint16_t *drow = region + y * TFT_W;
    for (int x = 0; x < TFT_W; x++) drow[x] = BAR_BG;
  }
  freeDecodeRaw();
  DBG("[IMG] china %dx%d -> %dx%d @(%d,%d) scale=%.3f\n",
      srcW, srcH, dw, dh, ox, oy, scale);
  return true;
}

static char glyphIndex(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c == ':') return 10;
  return -1;
}

// 大号 4x 点阵字符（20x28 px），居中绘制 HH:MM
static void drawChar(uint16_t *buf, int bw, int bh, int x, int y, char c, uint16_t color) {
  int gi = glyphIndex(c);
  if (gi < 0) return;
  const uint8_t *g = FONT5x7[gi];
  for (int row = 0; row < 7; row++) {
    for (int col = 0; col < 5; col++) {
      if (!(g[row] & (1 << (4 - col)))) continue;
      for (int dy = 0; dy < 4; dy++) {
        for (int dx = 0; dx < 4; dx++) {
          int px = x + col * 4 + dx;
          int py = y + row * 4 + dy;
          if (px >= 0 && px < bw && py >= 0 && py < bh) buf[py * bw + px] = color;
        }
      }
    }
  }
}

static void drawTimeBar(uint16_t *buf, int bw, int bh, int by, int boxH, time_t now, uint8_t tzHours) {
  for (int y = by; y < by + boxH; y++) {
    if (y < 0 || y >= bh) continue;
    for (int x = 0; x < bw; x++) buf[y * bw + x] = BAR_BG;
  }

  time_t local = now + (time_t)tzHours * 3600;
  struct tm ti;
  gmtime_r(&local, &ti);
  char timeStr[8];
  snprintf(timeStr, sizeof(timeStr), "%02d:%02d", ti.tm_hour, ti.tm_min);

  // 5 个字符，字宽 20，步进 24 -> 总宽 116 px，居中 x=6，y=130
  const int totalW = 5 * 24 - 4;
  int x0 = (bw - totalW) / 2;
  int y0 = by + 2;
  for (int i = 0; timeStr[i]; i++) {
    drawChar(buf, bw, bh, x0 + i * 24, y0, timeStr[i], BAR_TEXT);
  }
}

// TFT_eSPI 默认 _swapBytes=false：pushImage/pushRect 原样发送缓冲字节，
// 而 tft_Write_16 会交换高低字节。因此送屏前必须把标准 RGB565 交换为 TFT 字节序。
static void swapBytesInPlace(uint16_t *buf, size_t count) {
  for (size_t i = 0; i < count; i++) buf[i] = (uint16_t)((buf[i] >> 8) | (buf[i] << 8));
}

static uint16_t *frameBuf = nullptr;   // 实际推屏帧（含时间条，已交换为 TFT 字节序）

const uint16_t *getDisplayFrame() {
  return frameBuf;
}

void pushFrame(const uint16_t *bg, time_t now, uint8_t tzHours) {
  if (!frameBuf) frameBuf = (uint16_t *)heap_caps_malloc(TFT_W * TFT_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!frameBuf) return;
  memcpy(frameBuf, bg, TFT_W * TFT_H * sizeof(uint16_t));
  drawTimeBar(frameBuf, TFT_W, TFT_H, BAR_Y, BAR_H, now, tzHours);
  swapBytesInPlace(frameBuf, TFT_W * TFT_H);
  tft.pushImage(0, 0, TFT_W, TFT_H, frameBuf);
}

void refreshTimePatch(const uint16_t *bg, time_t now, uint8_t tzHours) {
  static uint16_t *patch = nullptr;
  if (!patch) patch = (uint16_t *)heap_caps_malloc(TFT_W * BAR_H * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!patch) return;
  memcpy(patch, bg + BAR_Y * TFT_W, TFT_W * BAR_H * sizeof(uint16_t));
  drawTimeBar(patch, TFT_W, BAR_H, 0, BAR_H, now, tzHours);
  swapBytesInPlace(patch, TFT_W * BAR_H);
  tft.pushRect(0, BAR_Y, TFT_W, BAR_H, patch);
}
