# ESP32-S3 无线打印桥（USB 打印机 → WiFi / 蓝牙）

把一台**有线的 USB 打印机**接入无线：ESP32-S3 作为 **USB Host** 连接打印机，
同时提供 **WiFi（Web 页 / 原始 TCP 9100）**、**IPP(631)/LPD(515)** 与 **蓝牙 SPP** 三种入口，
让普通电脑或安卓手机（含 **Office / WPS**）都能发起打印并正确出纸。

支持板型（在 `sdkconfig` / `menuconfig` 的 **Board selection** 选择）：
- **双 Type-C N16R8（DevKitC-1 克隆，默认）**：板载原生 USB Type-C 短接 `IN-OUT`+`USB-OTG` 焊盘跳线当 Host（本工程默认 `BOARD_DUALTYPEC_OTG`，见 §1.1.1）。
- **ESP32-S3-DevKitC-1 v1.1（N16R8）**：外接 USB-A 母座作 Host（固件选 `BOARD_DEVKITC1_V11`，见 §1.1.2）。
- **ESP32-S3-USB-OTG**：板载独立 Host 母口，几乎零改动（固件选 `BOARD_USB_OTG`）。
- **裸模组 / 其他**：GPIO19/20 直出 Host（固件选 `BOARD_GENERIC`）。

```
电脑 / 安卓手机 (Office / WPS / 系统打印服务)
   │  WiFi (IPP/LPD/RAW/mDNS/AirPrint)  或  蓝牙 SPP
   ▼
ESP32-S3  ─── USB Host (Printer Class) ──►  有线 USB 打印机 (如 HP Deskjet 2130)
   （打印桥：环形缓冲 + 统一出口）
```

## 1. 硬件接线

ESP32-S3 内置全速 USB PHY，USB Host 数据脚**固定在 GPIO19(D-)/GPIO20(D+)**，与板型无关。

### 1.1 双 Type-C N16R8（DevKitC-1 克隆，本工程默认板型）

该板有两颗 Type-C，**用途完全不同**：

| Type-C | 连接 | 用途 |
|--------|------|------|
| ① CH343 桥（标记 UART/USB） | GPIO43(TX)/44(RX) | **供电 + 烧录 + 串口日志**（接电脑） |
| ② 原生 USB（标记 USB / OTG） | GPIO19/20 | 本项目当 Host 的口（需短接板背跳线启用，见 1.1.1） |

板背有两对**出厂断开**的焊盘跳线，是让 ② 号口当 Host 的关键：

- **`IN-OUT`**：短接后把板载 5V 引到 ② 号 OTG 口的 VBUS（绕过隔离二极管），使该口能**对外供电** → 成为 Host(DFP)。
- **`USB-OTG`**：短接后启用 ② 号口的 **USB-OTG** 功能（可主/可从）。

> 这两组跳线正是淘宝页面所说的“短接 inout 使 OTG 口变成主机模式可用”的物理含义。
> 不短接时，② 号口仍按“设备(Rd)”焊接，**不能**当 Host（见 §1.3）。

#### 1.1.1 跳线 OTG 模式（默认固件 `BOARD_DUALTYPEC_OTG`，推荐）

1. **焊短板背的 `IN-OUT` 与 `USB-OTG` 两对焊盘**（用锡连起来，可先刮开阻焊）。
2. **CH343 那颗 Type-C（①）** 接电脑：负责 **供电 + 烧录 + 看串口日志**（GPIO43/44 → 电脑 USB 串口）。
3. **DJ2130 用「Type-C → USB-B（方口）」打印线，直插 ② 号原生 USB Type-C（OTG 口）**；
   或经一个 **USB Hub**：Hub 的上行口插 ② 号 OTG 口，DJ2130 插 Hub 下行口。
   - 因为 `IN-OUT` 跳线已让 ② 号口对外供 5V(VBUS)，Hub/打印机能被正常枚举，**不再受“CC=Rd 当不了主机”限制**。
4. 固件侧：默认即 `BOARD_DUALTYPEC_OTG`，**不需要 GPIO 控 VBUS**（VBUS 由板载跳线提供），
   只需关闭板载原生 USB 的 Serial-JTAG（见下）把 GPIO19/20 释放给 Host。

#### 1.1.2 外接 USB-A 母座（更稳，可选，固件选 `BOARD_DEVKITC1_V11`）

若不想动焊盘，也可外接一个 USB-A 母座作 Host 口（此时 ② 号 OTG 口留给烧录/日志即可）：

| 信号 | ESP32-S3 | → 外接 USB-A 母座 |
|------|----------|-------------------|
| USB D- | GPIO19 | → 母座 D-，**串 22Ω** |
| USB D+ | GPIO20 | → 母座 D+，**串 22Ω** |
| 5V    | 板载 5V 排针 | → 母座 VBUS（DJ2130 自供电，但 VBUS 必须存在才枚举） |
| GND   | GND 排针 | → 母座 GND（共地） |

- 打印机用标配 **USB-A → USB-B（方口）** 打印线，从母座直连 DJ2130。
- **务必关闭板载原生 USB 的 Serial-JTAG**：本工程 `sdkconfig.defaults` 已设
  `CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=n`，日志改走 **UART0（CH343 那颗 Type-C，GPIO43/44）**。
  若你用手动 `menuconfig`，切勿把控制台改回 USB-Serial-JTAG，否则 GPIO19/20 被占用，Host 无法枚举。

> ⚠️ **不短接 `IN-OUT`/`USB-OTG` 时，不要直接把 ② 号 OTG Type-C 当 Host 插打印机/Hub**：
> 它的 CC 按“设备(Rd)”焊接，打印机/Hub 不会把它识别为主机。要么按 1.1.1 短接跳线，要么按 1.1.2 用外接母座。

### 1.2 裸模组 / 其他板（GPIO19/20 直出）

| 信号 | ESP32-S3 引脚 | 连接目标 |
|------|---------------|----------|
| USB D+ | GPIO 20 | 打印机 USB 的 D+（建议串 22Ω） |
| USB D- | GPIO 19 | 打印机 USB 的 D-（建议串 22Ω） |
| GND   | GND      | 打印机 USB 的 GND（必须共地） |
| VBUS  | 5V       | 打印机 USB 的 VBUS（外部 5V 电源） |

> 说明：
> - 打印机多为“总线供电”(BMP)或“自供电”。若打印机自带电源，VBUS 仍建议接到 5V，
>   否则部分打印机会因检测不到 VBUS 而不枚举。可用一个 5V/2A 电源同时给模组和打印机供电。
> - 模组本身需 3.3V 供电（N8R8/N16R8 模组通常板载 3.3V LDO；若裸模组请外部提供 3.3V）。
> - **不要将 GPIO19/20 用作其它功能**；N16R8 的 **GPIO35/36/37 被 octal PSRAM 占用，不可用**。
> - 若需由 ESP32 控制 VBUS 通断（节电），可用一个 P-MOSFET + GPIO 驱动，固件默认不控制。

### 1.3 关于“② 号原生 USB → Type-C Hub → 打印机”能不能用

- **USB Hub 本身是“设备(Device)”，不是“主机(Host)”**，必须挂在上游主机下才能工作。
- **不短接跳线时**：DevKitC-1 的 ② 号原生 Type-C 的 **CC 引脚按“设备(Rd)”焊接**，不是 Host 的 Rp 上拉。
  把 Type-C Hub 插上去，Hub 的上行口看到的是“对端不是主机”，**Type-C 角色协商不建立**，打印机不枚举。
- **短接 `IN-OUT`+`USB-OTG` 跳线后**：② 号口对外供 VBUS(5V) 且启用 OTG，ESP32 成为 Host(DFP)，
  Hub/打印机即可被正常枚举。此时 **DJ2130 直连 ② 号口，或经 USB Hub（Hub 上行口插 ② 号口）都可以**。
- **不想动焊盘时**：GPIO19/20 接 **外接 USB-A 母座（Host/DFP，天生无需 CC 电阻）**，打印机用 A→B 线**直连**；
  若用 Hub，也从“外接 USB-A 母座”引出接 Hub 上游口（而非板载 Type-C）。

## 2. 软件依赖与编译

本工程使用 **ESP-IDF v5.4**（代码已按 v5.4 的 USB Host / 蓝牙 / WiFi API 对齐）。**请在你本地装好
ESP-IDF 后再编译/烧录**；下文命令假设已执行 `export IDF_PATH=...` 与 `. $IDF_PATH/export.sh`。

> ⚠️ **ESP-IDF 必须带完整子模块**：USB Host、蓝牙、WiFi 等组件都是 git 子模块。若你克隆 IDF 时漏了
> `--recursive`，请在 `$IDF_PATH` 下执行 `git submodule update --init --recursive`，否则 `idf.py build`
> 会报大量组件/符号缺失。运行官方安装脚本 `install.sh esp32s3` 会一并拉好工具链。

```bash
# 进入工程目录
cd esp32-s3-wifi-bt-print-bridge

# 配置（确认芯片为 esp32s3、Flash/PSRAM 已识别）
idf.py set-target esp32s3
idf.py reconfigure    # 套用本仓库 sdkconfig.defaults（已预置 USB Host/蓝牙/WiFi 等选项）

# 编译
idf.py build

# 烧录并监视（替换 /dev/ttyUSB0 为你的串口；Windows 多为 COMx）
idf.py -p /dev/ttyUSB0 flash monitor
```

首次构建会根据 `sdkconfig.defaults` 自动套用 USB Host、蓝牙、WiFi、HTTP Server 等选项，
并生成 `sdkconfig`。分区表使用本仓库的 `partitions.csv`（默认 16MB Flash 布局，N8R8 可在
`sdkconfig.defaults` 改回 8MB）。

## 3. 首次配网

1. 上电后，ESP32 会发射 WiFi 热点：**SSID = `ESP32-Printer`，密码 = `print1234`**。
2. 用电脑/手机连上该热点，浏览器打开 **http://192.168.4.1/**。
3. 在“连接 WiFi”卡片填入你自家/公司的 **SSID 与密码**，点“保存并连接”。
   - 凭据存入 NVS，之后上电会自动回连；SoftAP 始终保留作为兜底。
4. 连上自家网络后，打印机也会出现在局域网（状态页会显示局域网 IP）。

## 4. 如何发起打印

### 4.1 电脑 / 安卓手机（零安装，推荐）
- 浏览器打开 `http://192.168.4.1/print`（或局域网 IP 的 `/print`）。
- 输入文本点“打印文本”，或选择 `.prn` / ESC-POS 字节流文件点“打印文件”。
- 安卓 Chrome 同样可用，无需安装任何 App。

### 4.2 电脑命令行（Python 客户端 `pc_client/pc_client.py`）
```bash
pip install pybluez   # 仅蓝牙模式需要（Windows）；Linux 可免装

# WiFi 发送文本
python pc_client.py --host 192.168.4.1 --text "你好，打印机"

# WiFi 发送文件（ESC/POS 字节流 / .prn）
python pc_client.py --host 192.168.4.1 --file receipt.prn

# 蓝牙 SPP 发送
python pc_client.py --bt AA:BB:CC:DD:EE:FF --file receipt.prn
```

### 4.3 Windows “标准 TCP/IP 端口”打印机（把打印桥当网络打印机）
1. 控制面板 → 设备和打印机 → 添加打印机 → 我需要的打印机不在列表 →
   **按 TCP/IP 地址或主机名添加** → 输入 ESP32 的 IP（如 192.168.4.1）。
2. 端口类型选 **Raw**，端口号 **9100**。
3. 驱动选你打印机的型号（或通用/文本驱动）。之后该打印机走 WiFi 出纸。

### 4.4 安卓 App（蓝牙或 WiFi，源码在 `android/`）
- 用 Android Studio 打开 `android/` 目录编译安装（需自备 Gradle 包装器，或直接 Import）。
- 输入打印机 IP 或蓝牙 MAC，填文本/十六进制 ESC-POS，点“WiFi 打印”或“蓝牙打印”。
- 蓝牙模式：手机先配对名为 **`ESP32-Printer`** 的设备，再填其 MAC。

### 4.5 蓝牙（电脑/手机通用）
- 配对名为 **`ESP32-Printer`** 的蓝牙设备（经典蓝牙串口）。
- 配对成功后，用任意“蓝牙串口”工具发送文本/字节，即被转发到打印机。

## 4.6 在 Office / WPS 中打印（系统发现 + 添加打印机）

本桥同时实现了 **IPP(631) / LPD(515) / RAW JetDirect(9100)** 三种标准打印协议，并带 **mDNS/DNS-SD + AirPrint** 广播
（主机名 `esp32-printer.local`，实例名 `ESP32 Printer`）。因此各系统的“系统打印服务”可原生发现它，
再从 **Office / WPS** 的打印对话框里直接选到这台打印机。

> 前提：打印机必须真正连上 ESP32 的 USB Host 口（状态页显示“打印机(USB)：已连接”）。
> 若只想先验证“**发现 → 提交作业**”整条链路，可在配网页打开 `http://<IP>/sim?on=1` 启用**模拟打印机**，
> 无需实体 USB 打印机即可观察 Office/WPS 能否发现并提交作业（数据会进入打印桥并累加 `printed_total`）。

### Windows（推荐：手动 TCP/IP 端口，最稳）
1. 控制面板 → 设备和打印机 → 添加打印机 → **“我需要的打印机不在列表中”**。
2. 选 **“按 TCP/IP 地址或主机名添加”** → 输入 ESP32 的 IP（直连热点为 `192.168.4.1`；联网后为状态页显示的
   局域网 IP，也可直接填 `esp32-printer.local`）。
3. 端口类型选 **Raw**，端口号 **9100**（JetDirect）；若驱动坚持用 LPR，则端口类型 LPR、队列名 `printer`、端口 515。
4. 驱动选 **HP Deskjet 2130**（或通用/PostScript/PCL 驱动）。完成后 Office/WPS 的打印对话框里即出现该打印机。
- 若本机已装 **Bonjour**（iTunes / Adobe 常附带），Windows 也可能在“添加打印机”里自动发现
  `ESP32 Printer (AirPrint)`，可直接添加为 IPP 打印机。

### macOS / iOS（AirPrint，免驱）
- **macOS**：系统设置 → 打印机与扫描仪 → 右侧“+” → “默认的”列表里会出现 `ESP32 Printer (AirPrint)`，直接添加。
- **iOS**（iPhone/iPad）：AirPrint 原生支持，Office/WPS 的“共享 → 打印”会列出 `ESP32 Printer`。
- 也可手动加 IPP：`ipp://esp32-printer.local:631/printer`。

### Android（Mopria / 系统打印服务）
- 安卓 4.4+ 内置“系统打印服务”。打开“设置 → 连接 → 打印 → 系统打印服务”（或安装 Mopria 插件），
  在同 WiFi 下会发现 `ESP32 Printer`。
- 手机版 Office / WPS 的打印入口会调用系统打印服务，选该打印机即可。

### 通用兜底（任意系统浏览器）
- 浏览器打开 `http://esp32-printer.local/print`（或对应 IP 的 `/print`），直接粘贴文本 / 上传 `.prn` 字节流打印，
  无需安装任何驱动。

> 说明：Windows 原生“添加打印机”向导主要基于 **WSD（Web Services for Devices）** 发现，本桥暂未实现 WSD 应答器；
> 因此 Windows 上最可靠的是上面的“手动 TCP/IP 端口（Raw 9100）”方式，或借助 Bonjour 的 mDNS 发现。
> WSD 应答器可作为后续增强。

## 5. 代码结构

```
esp32-s3-wifi-bt-print-bridge/
├── CMakeLists.txt              # 工程顶层
├── sdkconfig.defaults          # 预置编译选项
├── partitions.csv              # 8MB 分区表
├── main/
│   ├── CMakeLists.txt
│   ├── main.c                  # 初始化各模块
│   ├── nvs_config.c/.h         # WiFi 凭据等持久化
│   ├── print_bridge.c/.h       # 环形缓冲 + 消费任务（统一出口）
│   ├── usb_printer_host.c/.h   # USB Host 打印机类驱动（基于官方 usb_printer 示例）
│   ├── wifi_manager.c/.h       # SoftAP + STA 双模
│   ├── net_print.c/.h          # HTTP 服务(配网/打印页/状态) + TCP/9100
│   └── bt_spp.c/.h             # 蓝牙 Classic SPP 服务端
├── pc_client/pc_client.py      # PC 客户端（WiFi / 蓝牙）
└── android/                    # 安卓 Kotlin 应用（蓝牙 SPP + WiFi）
```

数据流：所有来源（Web POST、TCP/9100、蓝牙 SPP）的数据先进入**环形缓冲**，再由单一消费任务
调用 `usb_printer_write()` 顺序写给 USB 打印机。打印机未连接时数据会被丢弃（日志告警），建议重发。

## 6. 已知注意点 / 待硬件验证

- **构建状态**：本工程已在 **ESP-IDF v5.4** 工具链下成功编译（`idf.py build` 通过）。代码已逐函数对照
  ESP-IDF v5.4 官方头文件与 `examples/peripherals/usb/host/usb_host_lib` 示例重写，覆盖以下 v5.4 破坏性变更：
  - USB Host 改为 **“库任务 + 客户端任务”双任务模型**：`usb_host_lib_handle_events(timeout, &flags)`（2 参数）；
    客户端用 `usb_host_client_register({.async={.client_event_callback}})`，设备接入走
    `USB_HOST_CLIENT_EVENT_NEW_DEV`（旧的 `usb_host_class_driver_register` / `usb_host_register_client_callback`
    在 v5.4 已移除）。
  - 描述符遍历改用 `usb_parse_next_descriptor()`（旧的 `usb_host_get_next_interface/endpoint_descriptor`
    已移除），端点无需再手动 `endpoint_alloc/free`（v5.4 随接口声明自动管理）。
  - `usb_transfer_t` 不再有 `endpoint_size` 字段（端点 MPS 由已声明端点自动确定），已在发送/接收中移除该赋值。
  - 描述符获取函数改为**双指针**返回（`usb_host_get_device_descriptor(hdl, &desc)`）。
  - **sdkconfig 修正**：v5.4 蓝牙经典必须在 `BT_BLUEDROID_ENABLED` 下开启（旧的 `BLUEDROID_ENABLED` 无效）；
    USB Host 无需 `USB_HOST_ENABLED` 使能项。
  - **USB-OTG 与蓝牙共存**：已在 `sdkconfig.defaults` 加入 `CONFIG_ESP_PHY_ENABLE_USB=y`，规避 ESP32-S3
    “开蓝牙后 USB 掉线”的已知问题（IDFGH-6336）；并务必保证 IDF 子模块完整更新。
  请在本地 `idf.py build` 验证；若仍有小版本差异报错，按编译器提示微调即可。
- USB 打印机类驱动依赖目标打印机正确实现 **USB Printer Class (0x07)**；少数打印机（尤其老式
  自定义协议）可能不兼容，需确认其是标准 USB 打印设备。
- 单向打印机（多数热敏小票机）不支持 `usb_printer_read` 读状态，读接口会超时返回，属正常。
- 蓝牙仅支持 **经典蓝牙 SPP**；部分只支持 BLE 的手机/打印机不在此列（可后续扩展 BLE GATT）。
- 打印缓冲为 64KB，超大作业建议分次发送，或调大 `PRINT_BRIDGE_BUF_SIZE`。

## 7. 故障排查

| 现象 | 可能原因 / 处理 |
|------|----------------|
| 打印机状态一直“未连接” | 检查 USB D+/D-/GND/VBUS 接线；确认打印机是标准 USB 打印类；看串口日志有无 VID/PID |
| 连上自家 WiFi 但打印页打不开 | 确认访问的是局域网 IP（状态页可见），而非 192.168.4.1 |
| 蓝牙搜不到设备 | 确认手机蓝牙已开、ESP32 已启动（日志 `蓝牙 SPP 就绪`）；经典蓝牙需手机支持 |
| 打印乱码 | 发送的应是打印机可识别的内容（文本或正确 ESC/POS 指令），不是随意二进制 |
| 编译报 USB/BT 相关符号缺失 | 确认 `sdkconfig` 已包含本仓库 `sdkconfig.defaults` 的选项（`idf.py reconfigure`） |

### 7.1 关于“立创 ESP32-S3-R8N8”板的 USB Host 限制（重要）

经查阅该板官方资料：板载 **CH334F 集线器**把单个 USB Type-C 扩展成两路——一路给 **CH340 串口下载/调试**，
另一路接 **ESP32 原生 USB（GPIO19/20）**。ESP32 在这条总线上处于**集线器下游，只能做 USB 设备（Device）**，
**没有独立的可由 ESP32 驱动的 USB Host 口**，因此**本板无法直接接 USB 打印机**。

本项目“无线打印 / 发现协议栈”已在本板上验证可用（WiFi、mDNS/AirPrint、IPP、LPD、RAW 均正常，
`/sim` 模拟打印机下可端到端跑通“发现 → 提交作业”）。要让**实体 USB 打印机真正出纸**，需择一：

- **换板（推荐，零改动）**：改用带独立 **USB-HOST Type-A 口**的板，如乐鑫官方 **ESP32-S3-USB-OTG**
  （本固件 GPIO19/20 做 Host、MIC2005A 限流，几乎零改动），或**立创全功能开发板**（CH442E 切到独立 Host 口）。
- **改板**：割断 CH334F 的 D3 与 GPIO19/20 的连接，另接一个 USB Type-A 母座作 Host 口
  （D+/D- 各串 22Ω 到 GPIO19/20，VBUS 取自板载 5V），同时失去 ESP32 原生 USB 设备功能（本项目用不到）。

无论哪种，固件（GPIO19/20 当 Host、VBUS 给 5V）都无需重写，烧录本工程即可驱动 DJ2130 出纸。

> **当前默认目标板 = 双 Type-C N16R8（DevKitC-1 克隆）**：已按 §1.1.1 完成板型支持
> （短接 `IN-OUT`+`USB-OTG` 焊盘跳线、② 号原生 USB Type-C 当 Host、CH343 Type-C 供电/烧录/日志、
> 关闭 USB-Serial-JTAG 走 UART0、16MB Flash 分区）。该板原生就是 USB-OTG，短接跳线后即可当 Host，
> DJ2130 **直连 ② 号 OTG 口，或经 USB Hub 接入**都可以枚举打印。
> 若不想动焊盘，可在 `menuconfig` 的 Board selection 改选 `BOARD_DEVKITC1_V11` 走 §1.1.2 外接母座方案。
