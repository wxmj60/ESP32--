# FY-4B 风云卫星云图时钟

基于 **ESP32-S3-N8R8** 的实时风云四号 B 星云图时钟：WiFi 拉取国家卫星气象中心（NSMC）官方真彩云图，叠加中国国界（含台湾、南海九段线）与无锡标记，底部显示 NTP 校时的 `HH:MM`，并支持全圆盘 / 中国区域双图历史缓存与回放。

![全圆盘实际导出帧](docs/images/export_bg.png)
![中国区域实际导出帧](docs/images/export_region.png)
![实际推屏帧（含时间条）](docs/images/export_screen.png)

> 本仓库同时收录另一个 ESP32-S3 项目：[ESP32 Print USB2Wireless 无线打印桥（DJ2130）](esp32-print-bridge/README.md) — ESP-IDF 固件、Android/PC 客户端与 V1.0–V1.2.2 发布包，见 [`esp32-print-bridge/ARCHIVE.md`](esp32-print-bridge/ARCHIVE.md)。README 更新与同步方法见 [`docs/SYNC_GUIDE.md`](docs/SYNC_GUIDE.md)。

---

## 特性一览

| 功能 | 说明 |
|---|---|
| 双云图模式 | 全圆盘真彩（FY-4B AGRI DISK GCLR）+ 官方中国区域真彩（FY-4B AGRI REGI GCLR） |
| 时间显示 | 仅 `HH:MM`，白色字、纯黑底，NTP 联网校准，默认 UTC+8 |
| 国界与标记 | 黄色中国国境线（含台湾、南海九段线），无锡 3×3 红色实心方块；两套投影分别精确配准 |
| 双历史缓存 | 全盘 / 区域各 48 帧 RGB565，LittleFS 持久化，断电不丢 |
| 批量回填 | 开机时区域历史不足 10 帧，自动从官方 XML 回填最近 10 张 |
| 回放机制 | 新图落地 3 秒/帧，开机与 BOOT 触发 1 秒/帧；帧数 >24 时连续从头循环 |
| 离线可用 | 断网时读取缓存云图，本机 RTC 继续走时 |
| 配网 | 长按 BOOT 3 秒进入 AP `FY4-Clock`（密码 `12345678`），浏览器访问 `192.168.4.1` |

---

## 1. 硬件与接线

- **主控**：乐鑫 ESP32-S3-WROOM-1-N8R8（8 MB Flash + 8 MB OPI PSRAM），DevKitC-1 v1.3，开发板 USB 供电
- **屏幕**：1.8" 128×160 RGB TFT，ST7735S，4 线 SPI（REDTAB，RGB 顺序）

排针 8 针，**从靠近白色圆点一侧起**丝印依次为：

`BLK  CS  DC  RST  SDA  SCL  VDD  GND`

> `SDA` = SPI MOSI，`SCL` = SPI SCLK，`VDD` 接 3.3 V（禁止接 5 V）。

| 屏幕引脚 | ESP32-S3 GPIO | DevKitC-1 官方 J1 排针号 | 说明 |
|---|---|---|---|
| `BLK` | **GPIO15** | J1-8 | 背光，建议串 100 Ω 限流 |
| `CS` | **GPIO10** | J1-16 | 片选 |
| `DC` | **GPIO13** | J1-19 | 命令/数据 |
| `RST` | **GPIO14** | J1-20 | 复位 |
| `SDA` | **GPIO11** | J1-17 | SPI MOSI |
| `SCL` | **GPIO12** | J1-18 | SPI SCLK |
| `VDD` | **3V3** | J1-1 / J1-2 | 3.3 V |
| `GND` | **GND** | J1-22 / J3-1 | 共地 |

信号线集中在 GPIO10~15，避开 Flash/OPI-PSRAM（26~37）、Strapping（0/3/45/46）、USB（19/20）、UART0（43/44）。BOOT 键即 GPIO0。

若屏幕颜色或偏移异常，在 `platformio.ini` 中切换 `-DST7735_REDTAB=1` / `-DST7735_GREENTAB=1` / `-DST7735_BLACKTAB=1` 与 `-DTFT_RGB_ORDER=1|2` 后重烧；花屏时将 `-DSPI_FREQUENCY=8000000` 进一步降低。

---

## 2. 显示与按键行为

- 上方 `128×128`：全圆盘或中国区域云图（BOX 面积平均下采样 + 国界/标记叠加）
- 下方 `32 px`（y=128..159）：纯黑底白色 `HH:MM`

**BOOT 键**（本次开机计数，重启归零）：

| 操作 | 行为 |
|---|---|
| 长按 ≥3 秒 | 进入配网 Portal |
| 短按第 1 次 | 切全盘，不回放 |
| 短按第 2 次 | 触发全盘历史回放（结束停在全盘模式） |
| 短按第 3 次 | 切区域，不回放 |
| 短按第 4 次 | 触发区域历史回放（结束停在区域模式） |
| 第 5 次起 | 按 1/2/3/4 循环 |
| 回放中短按 | 立即退出回放，回到当前模式最新帧，不改变 1/2/3/4 计数 |

**回放规则**：
- 开机回放与 BOOT 回放：1 秒/帧；新图落地回放：3 秒/帧；均由旧到新。
- 该模式历史帧数 **≤ 24**：播完停在最新帧。
- 该模式历史帧数 **> 24**：播完不停止，从头继续循环；回放为非阻塞状态机，后台 `networkTick()` 持续更新环形历史，循环序列自动滚动纳入新图，每帧时间条实时刷新。

---

## 3. 数据源与更新

| 用途 | URL | 说明 |
|---|---|---|
| 全圆盘真彩 | `http://img.nsmc.org.cn/CLOUDIMAGE/FY4B/AGRI/THUMBNAIL/FY4B_AGRI_DISK_GCLR.jpg` | 1374×1489，约 323–440 KB，约 15 分钟一帧，`If-Modified-Since` 协商缓存 |
| 中国区域清单 | `http://img.nsmc.org.cn/CLOUDIMAGE/FY4B/AGRI/GCLR/SEC/xml/FY4B-china-72h.xml` | 72 小时 × 15 分钟，约 282 条，取 `-thumb.JPG`（1719×1080）；URL 即版本标识 |

- 全盘默认 30 分钟检查一次（配网页可调 5 / 15 / 30 / 60 / 120 / 240 分钟），服务器 `304` 则跳过下载与解码。
- 区域图随全盘检查周期检查 XML；URL 变化时拉取最新一帧并追加区域历史；开机区域历史 <10 帧时批量回填最近 10 帧（60 秒限频重试）。
- NTP 服务器 `ntp.aliyun.com` / `time1.aliyun.com` / `pool.ntp.org`，统一 UTC epoch，渲染时叠加时区；等待 `SNTP_SYNC_STATUS_COMPLETED` 才算同步成功，开机强制校时一次、之后每 6 小时一次；断电重启以 NVS 中 `lastNtpEpoch` 种入系统时钟。
- 全盘/区域国界数据由 `tools/gen_border.py` 基于 DataV.GeoAtlas `100000.json` 生成，分别采用 GEOS 全圆盘投影（`lon0=105°E`）与官方中国区域等经纬度投影（GLL），以 `PROGMEM` 存于 `border.h`。

---

## 4. 存储与分区

自定义分区表 `partitions_custom.csv`（8 MB Flash，单 App 槽 + 大 LittleFS）：

| 分区 | 偏移 | 大小 |
|---|---|---|
| `nvs` | `0x9000` | `0x5000`（WiFi 配置保留） |
| `otadata` | `0xe000` | `0x2000` |
| `app0` (factory) | `0x10000` | `0x1F0000` |
| `spiffs` (LittleFS) | `0x200000` | `0x600000`（6 MB） |

LittleFS 文件（每帧 `128×160×2 = 40960 B`）：

| 文件 | 用途 |
|---|---|
| `/bg.rgb`、`/meta.txt` | 全盘当前帧与 `URL\|v13\|Last-Modified` |
| `/region.rgb`、`/region_meta.txt` | 区域当前帧与 `v13\|URL` |
| `/h00.rgb..h47.rgb` + `/hist.idx` | 全盘 48 帧环形历史（约 1.88 MB） |
| `/r00.rgb..r47.rgb` + `/hist_r.idx` | 区域 48 帧环形历史（约 1.88 MB） |

帧文件写入成功后才更新索引，避免掉电指向残帧；两套历史合计约 3.9 MB，6 MB 分区余量充足。

---

## 5. 编译、烧录与调试

```bash
cd fy4_clock
python -m platformio run -t upload    # 或 pio run -t upload
python -m platformio device monitor   # 115200 baud
```

`platformio.ini` 已内置 TFT_eSPI 引脚、JPEGDEC C 解码器、FSPI 端口、栈大小与分区表配置，无需修改库内 `User_Setup.h`。依赖：`TFT_eSPI @ 2.5.43`、`JPEGDEC @ 1.8.5`、`espressif32 @ 6.10.0`。

**首次配网**：上电自动开启 AP `FY4-Clock` / `12345678`，访问 `192.168.4.1` 设置 WiFi、更新间隔、背光、时区。也可复制 `secrets.example.h` 为 `secrets.h` 预填 WiFi 凭据（**`secrets.h` 已被 `.gitignore` 排除，切勿提交**）。

**串口调试命令**（115200 baud）：

| 字符 | 行为 |
|---|---|
| `D` | 导出当前区域帧 `/region.rgb`（40960 B RGB565） |
| `B` | 导出当前全盘帧 `/bg.rgb`（40960 B RGB565） |
| `T` | 打印 `[TIME]`、`[HIST]`、`[REPLAY]` 状态，并导出实际推屏帧（含时间条，TFT 字节序） |

辅助工具：`python tools/check_sources.py` 检查数据源可达性；`python tools/gen_border.py` 从 `tools/china_border.json` 重新生成 `border.h`；`tools/diag_frame.py` 用于像素级帧诊断。

---

## 6. 目录结构

```text
fy4_clock/
├── fy4_clock.ino          # 主程序：状态机、BOOT、NTP、更新与回放调度
├── config.h               # 引脚、URL、缓存文件、历史容量常量
├── display.h / .cpp       # JPEGDEC 解码、BOX 缩放、国界/标记叠加、时间条
├── net.h / .cpp           # WiFi、SNTP、HTTP 协商缓存、XML 解析、配网门户
├── storage.h / .cpp       # NVS 配置、LittleFS 缓存、双环形历史索引
├── border.h               # PROGMEM 国界折线与无锡标记坐标
├── platformio.ini         # PlatformIO 构建配置
├── partitions_custom.csv  # 8 MB Flash 自定义分区表
├── secrets.example.h      # WiFi 凭据模板（复制为 secrets.h 使用，勿提交）
├── tools/                 # 国界生成与诊断脚本
├── docs/ARCHIVE.md        # 开发归档：技术决策、排障记录与数据源核实
├── docs/SYNC_GUIDE.md     # README 更新与 GitHub 同步操作说明
├── docs/images/           # 设备真实导出帧与国界叠加预览
└── esp32-print-bridge/    # ESP32 Print USB2Wireless 无线打印桥（DJ2130）
    ├── README.md / ARCHIVE.md
    ├── main/ android/ pc_client/ ref/   # 固件与客户端源码
    └── release/           # V1.0～V1.2.2 发布固件
```

---

## 7. 已知限制

- **全盘首次无历史批量回填**：官方全圆盘 72h 清单只提供 1000M 原图（10992×11912，约 8.94 MB/帧），超过 ESP32-S3 8 MB PSRAM 且当前 JPEGDEC 无 HTTP 流式解码，故全盘历史只能靠定时更新逐帧积累（约 24 小时攒满 48 帧）；区域图开机即可回填 10 帧。详见 `docs/ARCHIVE.md`。
- 真彩合成依赖太阳照明，夜间画面偏暗（非故障）。
- 15 分钟时次在 128×128 分辨率下云系位移仅约 0.5–1 px，通常累计 1–2 小时才有肉眼可见变化。
- 当前按 USB 常亮设计，未启用 Deep Sleep；若改电池供电需另做低功耗改造。
- 配网 AP 密码 `12345678` 固化在固件中，仅用于本地初始配置。
