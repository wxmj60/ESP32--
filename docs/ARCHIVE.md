# 开发归档与技术决策

本文件记录 FY-4B 卫星云图时钟从初版到当前版本的关键决策、排障过程与数据源核实结论，供后续维护与复现参考。

---

## 1. 开发时间线

| 日期 | 里程碑 |
|---|---|
| 2026-12-27 18:00–20:00 | 确定 ESP32-S3-N8R8 + 1.8" ST7735S 硬件与 8 针实拍接线；修复 FSPI 冲突、栈溢出、RGB565 字节序，稳定显示全圆盘真彩与 `HH:MM` |
| 2026-12-27 21:55 | 用 DataV.GeoAtlas `100000.json` + GEOS 全圆盘投影生成黄色中国国界（含台湾、九段线），叠加无锡标记（三角 → 单像素 → 3×3 红点） |
| 2026-12-27 22:30 | 48 帧全盘历史环形缓存与回放（新图 3 秒/帧、开机 1 秒/帧） |
| 2026-12-27 23:20 | 增加中国大陆区域图（先按 GEOS 全盘裁剪框生成，仅存储不显示）与 BOOT 循环切换 |
| 2026-12-27 23:45 | 增加串口帧导出命令 `D`/`B`/`T`，可从 LittleFS 真实导出 RGB565 渲染 PNG 核对 |
| 2026-12-28 09:11 | 核实原 `default_8MB.csv` LittleFS 仅 1.5 MB；改自定义分区表 App 2 MB + LittleFS 6 MB，支持全盘与区域各 48 帧双历史 |
| 2026-12-28 19:45 | 修复区域裁剪九段线位置与上部黑边；时间条去青绿色改纯黑底 |
| 2026-12-28 20:10 | 区域图改用官方 FY-4B 中国区域真彩 XML `-thumb.JPG`，按 GLL 等经纬度投影重新生成国界并叠加 |
| 2026-12-28 20:05 | 修复断电重启后 NTP 校时误判（等待 `SNTP_SYNC_STATUS_COMPLETED`） |
| 2026-12-28 20:20 | 实现开机批量回填最近 10 张官方中国区域图；`setup()` 先显示缓存再回填避免黑屏 |
| 2026-12-28 20:52 | 核实全圆盘 72h 清单仅有 8.94 MB 原图，确认设备端无法照搬批量回填 |
| 2026-12-29 17:55 | 回放改为非阻塞状态机；帧数 >24 时连续从头循环，循环中短按 BOOT 退出回最新帧 |

---

## 2. 关键技术决策

### 2.1 显示链路与字节序
- `TFT_eSPI 2.5.43` + `arduino-esp32 3.2`：必须加 `-DUSE_FSPI_PORT=1`，否则 `REG_SPI_BASE` 冲突导致 `StoreProhibited @ 0x10` 崩溃。
- `JPEGDEC` 内部约 40 KB 缓冲，必须静态分配 `static JPEGDEC decoder;`，并把 `-DCONFIG_ARDUINO_LOOP_STACK_SIZE` 提到 32768，否则栈溢出黑屏重启。
- `-DJPEGDEC_USE_C_DECODER` / `-DNO_SIMD=1` 规避 S3 SIMD 路径在 IDF5 下的 YUV→RGB 错位噪点。
- 屏幕为 RGB 面板（丝印 `RGB_TFT`），设 `-DTFT_RGB_ORDER=1`；`pushImage()` 在 `_swapBytes=false` 时小端直发，与 `tft_Write_16()` 的字节序约定不一致，需 `swapBytesInPlace()` 后再推送。早期误判为采样噪点，像素级诊断（`tools/diag_frame.py`）证明设备帧缓冲干净后才定位到字节序。
- SPI 频率降至 8 MHz，配合 BOX 面积平均下采样（而非最近邻），保证 10:1 以上缩放无明显颗粒与混叠。

### 2.2 双投影国界配准
- **全圆盘（GEOS）**：`lon_0=105°E, h=35786000, R=6378137`；缩略图圆拟合 `CX=686.33, CY=685.61, R_PX=678.43, R_PROJ=5434701.8`；`BORDER_DATA` 13 折线 / 184 点 / 394 B。
- **中国区域（GLL 等经纬度）**：官方产品 `FY4B_AGRI_IMG_REGI_GCLR_GLL`，用 DataV 国界与官方黄线三参数拟合 `lon0≈58.90, lat1≈54.60, s≈21.21 px/deg`（约 58.9~140°E / 3.7~54.6°N）；`CHINA_BORDER_DATA` 13 折线 / 297 点 / 620 B；无锡 `(120.31°E, 31.57°N)` 对应显示坐标 `(97, 60)`。
- 官方区域缩略图自带黄线在 13:1 下采样后被稀释，故在放大后的帧上叠加 `CHINA_BORDER_DATA` 保证清晰；区域图上下各 24 px 黑边是 1719×1080 等比 contain 到 128×80 的必然留白，非故障。

### 2.3 数据源与缓存
- 全盘使用 `If-Modified-Since`，`HTTPClient` 需先 `collectHeaders({"Last-Modified","ETag"})` 才能读到 `Last-Modified`；`304` 不写帧。
- 区域图以 `/region_meta.txt` 中的 URL 作为版本标识；`netFetchChinaUrls()` 解析 XML 前 N 条 `-thumb.JPG` 并逆序输出（旧→新），用于开机回填与顺序回放。
- 历史写入先写帧文件、成功后再更新 8 字节索引 `HistIdx{magic=0xA5A5, count, head, rsv}`，防掉电指向残帧；`histClear()` 仅在元数据版本变更时触发，会同时清空两套历史。
- NTP 统一使用 UTC epoch，本地时区在渲染时叠加；断电重启用 `lastNtpEpoch` 种入系统时钟，但必须等待 `sntp_set_sync_status(SNTP_SYNC_STATUS_RESET)` 后 `sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED`，否则种子时间被误判为已同步。

### 2.4 回放状态机
早期 `replayHistory()` 为阻塞 `delay` 循环，无法实现"连续循环时后台继续更新历史 + BOOT 退出"。v2 改为 `startReplay()` / `replayTick()` / `stopReplay()`：
- `replayTick()` 在 `loop()` 中非阻塞推进，到时读下一帧并 `pushFrame()` 刷新实时时间。
- 播完 `n` 帧时，若 `n > REPLAY_LOOP_THRESHOLD (24)` 则 `idx=0` 继续循环；否则 `stopReplay()` 停在最新帧。
- 回放中 `networkTick()` 持续运行，环形历史滚动更新后下一轮循环自动纳入新图；新图落地时若已在回放则不打断。
- 回放中短按 BOOT 直接 `stopReplay()`，不改变 1/2/3/4 计数；长按 3 秒仍进配网。

---

## 3. 排障档案

| 现象 | 根因 | 修复 |
|---|---|---|
| 启动 `StoreProhibited @ 0x10` | TFT_eSPI 与 arduino-esp32 3.2 `REG_SPI_BASE` 冲突 | `-DUSE_FSPI_PORT=1` |
| 黑屏重启 / Stack canary | `JPEGDEC` 局部变量占 ~40 KB 栈 | 改 `static JPEGDEC decoder;` + 32 KB 栈 |
| 图像偏紫红、颗粒感强 | `pushImage()` 与 `tft_Write_16()` 字节序约定不一致 | `swapBytesInPlace()` + `-DTFT_RGB_ORDER=1`（非小波/压缩问题） |
| `Last-Modified` 读不到 | HTTPClient 默认不收集响应头 | `collectHeaders()` |
| 区域九段线浮在黑底、位置错 | 裁剪框仅到 17.5°N 却仍叠加框外线段 | 先加 Liang-Barsky 裁剪并修正终点公式，后改用官方中国区域云图 + GLL 投影 |
| 国界线末端斜线毛刺 | Liang-Barsky 终点误写 `x1 += t1 * dx` | 改为 `x0 + t1 * dx` / `y0 + t1 * dy` |
| 时间条青绿色 | `BAR_BG=0x0610` 在该面板呈青绿且存在青色分隔线 | `BAR_BG=0x0000`，删除分隔线 |
| 断电重启时间不准 | 种子时间已 >2023 触发 SNTP 误判 | 等待 `SNTP_SYNC_STATUS_COMPLETED` |
| 48 帧历史装不下 | 误判 `default_8MB.csv` LittleFS 为 3.5 MB，实为 1.5 MB | 自定义分区表 LittleFS 6 MB（NVS 偏移不变，WiFi 配置保留） |
| 开机批量回填期间黑屏 | `setup()` 先 `networkTick()` 再显示缓存 | 调整为先 `showCurrent()` 再回填 |
| 串口导出字节不齐（39980/40960） | 导出脚本丢弃 `BEGIN` 行后已读入的二进制开头 | 保留已读入字节并继续拼至 40960 B |

---

## 4. 数据源核实结论

### 4.1 官方清单

| 产品 | 清单 URL | 帧数 | 缩略图 |
|---|---|---|---|
| FY-4B 中国区域真彩 | `http://img.nsmc.org.cn/CLOUDIMAGE/FY4B/AGRI/GCLR/SEC/xml/FY4B-china-72h.xml` | 282（含 thumb + 原图各一条） | 有，`-thumb.JPG`，1719×1080 / ~682 KB |
| FY-4B 全圆盘真彩 | `http://img.nsmc.org.cn/PORTAL/NSMC/XML/FY4B/FY4B_AGRI_IMG_DISK_GCLR_NOM.xml` | 237（15 分钟间隔） | **无**，仅 1000M 原图 |

### 4.2 为何全盘不能照搬区域图批量回填
- 全盘历史清单单帧实测 **10992×11912、8,943,649 B（约 8.94 MB）**；1:1 解码需约 262 MB RGB565，远超 8 MB PSRAM。
- 当前 `JPEGDEC 1.8.5` 仅提供 `openRAM` / `openFile`，无 HTTP 流式接口，8.94 MB 整包也放不进 PSRAM；1.31 亿像素解码对 S3 不可行。
- `CLOUDIMAGE/FY4B/AGRI/THUMBNAIL/FY4B_AGRI_DISK_GCLR.jpg` 只有最新一帧（1374×1489，323–440 KB），历史时间戳命名均返回 418 不存在。
- 结论：全盘历史靠默认 30 分钟/帧自然积累（约 24 小时满 48 帧）；区域图开机回填 10 帧可立即回放。若需全盘首次即有多帧，可在 PC 侧下载原图缩放为 128×128 RGB565 后经串口灌入 LittleFS，设备端零大图解码压力。

### 4.3 更新节奏与肉眼观感
官方约每 15 分钟出一次新时次；15 分钟内地球自转 0.0625°，1374 px 原图上云系位移约 5–8 px，BOX 缩到 128×128 后仅约 0.5–1 px，通常累计 1–2 小时才有明显可见变化。若需确认更新，用串口 `T` 观察 `[HIST] full=X region=Y`，隔 1 小时发 `B` 导出两帧对比，或检查 `[HTTP] code=200 ... Last-Modified=` 是否递增。

---

## 5. 归档验证记录

- 导出帧核对：`docs/images/export_bg.png`（全盘）、`docs/images/export_region.png`（官方中国区域）、`docs/images/export_screen.png`（实际推屏含时间）、`docs/images/preview_border.png`（国界叠加预览）。
- 批量回填验证：`[XML] 10 urls (oldest->newest)` → `[HIST] region backfill 1/10 ... 10/10` → `[HIST] REGION idx: count=10 head=10`，PSRAM 空闲约 8.2 MB。
- 连续循环验证（2026-12-29）：`[HIST] REGION idx: count=48 head=4`、`[HIST] FULL idx: count=38 head=38`、`[REPLAY] FULL 38 frames @1000ms LOOP`；运行约 110 秒后 `T` 返回 `[REPLAY] active=1 region=0 idx=5/38 hold=1000ms loop=1`。
