/*
 * printer_discovery.c — 轻量 mDNS / DNS-SD 应答器
 *
 * 不依赖 ESP-IDF 的 managed mdns 组件（本机 v5.4 未内置，需联网下载）。
 * 采用标准 BSD socket（绑定 INADDR_ANY:5353）+ lwIP 原生 igmp_joingroup 在各网卡上
 * 加入组播组 224.0.0.251，按 DNS 报文格式应答 PTR/SRV/TXT/A 查询，实现打印机发现。
 *
 * 说明：本机 lwIP 未提供 IP_ADD_MEMBERSHIP socket 选项，故改用 igmp_joingroup 加入组；
 * 绑定 INADDR_ANY 即可接收两网卡(AP/STA)上到达的组播查询。应答中携带正确的 A 记录，
 * 客户端以记录中的 IP 为准完成后续连接。
 */
#include "printer_discovery.h"
#include "wifi_manager.h"
#include "usb_printer_host.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <lwip/igmp.h>
#include <lwip/err.h>

static const char *TAG = "mdns";

#define MDNS_PORT       5353
#define MDNS_GROUP      "224.0.0.251"
#define HOSTNAME        "esp32-printer.local"
#define INSTANCE_NAME   "ESP32 Printer"

typedef struct {
    const char *type;   // 服务类型 FQDN，如 "_ipp._tcp.local"
    uint16_t    port;
} svc_t;

// 关键修复：mDNS 只向 Android / Mopria / WPS / iOS 暴露 IPP 服务。
// 旧实现把 _ipp(631) / _pdl-datastream(9100) / _printer(515) / _http(80) 四个服务
// 都用同一个实例名 "ESP32 Printer" 广播，且四个服务的 TXT 完全相同（都写着
// rp=ipp/print、pdl、mopria-certified）。Android/WPS 一旦发现并选择到 9100/515/80
// 中的任一条，就会用 IPP 协议去连一个 RAW/LPD/HTTP 端口，得不到合法 IPP 应答，
// 于是报「不支持IPP协议」；多实例同名还会让 WPS 把名字拼成 "ESP32 PrintePrinter"
// 之类的怪名。Windows 的 9100 标准 TCP/IP 端口是手动指定 IP 添加的，并不依赖 mDNS，
// 因此精简为只广播 IPP 不影响既有 Windows 打印路径。
// HOSTNAME 的 A 记录解析仍保留（qtype==1 分支），http://esp32-printer.local/ 照常可用。
static const svc_t SVCS[] = {
    {"_ipp._tcp.local",            631},
};
#define NUM_SVCS (sizeof(SVCS)/sizeof(SVCS[0]))

static int s_fd = -1;

// ---------------- 对外身份模式 ----------------
// 0 = 通用 IPP Everywhere（默认；WPS/Mopria/系统打印服务已验证可用）
// 1 = HP DeskJet 2130 series。HP Print Service Plugin 对网络打印机按型号库过滤，
//     非 HP 型号不显示。手机 USB OTG 打印证明手机端 HP APP 内置 PCL3 渲染管线；
//     网络路径 HP 走标准 IPP+PWG Raster，桥转成 PCL3GUI 出纸，因此伪装成
//     「网络版 DJ2130」后 HP APP 无需任何专用协议即可复用既有 IPP 链路。
static volatile int s_identity_mode = 0;

// 最近 mDNS 查询名环形缓冲（诊断用）
#define QLOG_N   10
#define QLOG_CAP 64
static char s_qlog[QLOG_N][QLOG_CAP];
static int  s_qlog_head = 0;
static int  s_qlog_n    = 0;
// QU/legacy 单播应答计数（诊断：验证手机查询收到了单播应答）
static volatile uint32_t s_uni_resp = 0;

uint32_t printer_discovery_unicast_responses(void)
{
    return s_uni_resp;
}

static void qlog_add(const char *name)
{
    if (!name || !name[0]) return;
    // 【2026-11-06 修复 /status 非法 JSON】mDNS 查询名里可能混入 Google Cast 的
    // TXT/JSON 片段（实测 {"nm":"Redmi K20 Pro Premium Editi","as":"[8193, 8194]"...），
    // 而 net_print.c 把它用 "%s" 原样拼进 /status 的 JSON 字符串。未转义的引号
    // 会提前闭合字符串，使整个 /status 无法被 json.loads() 解析（外部表现为字段粘连）。
    // 这里在写入环形缓冲前把引号/反斜杠/控制字符统一替换成下划线，从源头保证安全。
    char clean[QLOG_CAP];
    int i = 0;
    for (; i < QLOG_CAP - 1 && name[i]; i++) {
        unsigned char c = (unsigned char)name[i];
        clean[i] = (c == '"' || c == '\\' || c < 0x20 || c == 0x7f) ? '_' : (char)c;
    }
    clean[i] = '\0';
    int last = (s_qlog_head + QLOG_N - 1) % QLOG_N;
    if (s_qlog_n > 0 && strcmp(s_qlog[last], clean) == 0) return;
    memcpy(s_qlog[s_qlog_head], clean, (size_t)i + 1);
    s_qlog_head = (s_qlog_head + 1) % QLOG_N;
    if (s_qlog_n < QLOG_N) s_qlog_n++;
}

void printer_discovery_set_identity_mode(int mode)
{
    s_identity_mode = (mode == 1) ? 1 : 0;
}

int printer_discovery_get_identity_mode(void)
{
    return s_identity_mode;
}

int printer_discovery_recent_queries(char out[][64], int max)
{
    int n = 0;
    for (int i = s_qlog_n; i > 0 && n < max; i--) {
        int idx = (s_qlog_head + QLOG_N - i) % QLOG_N;   // 从新到旧
        strncpy(out[n], s_qlog[idx], 63); out[n][63] = '\0'; n++;
    }
    return n;
}

const char *printer_discovery_make_model_str(void)
{
    return s_identity_mode
        ? "HP DeskJet 2130 series"
        : "ESP32 Print Bridge (IPP Everywhere, PWG Raster)";
}

const char *printer_discovery_device_id_str(void)
{
    // CMD 如实声明 PCL3GUI（桥的下游真实语言）；客户端若真直发 PCL3GUI，
    // 9100/IPP octet-stream 透传路径本就支持，反而多一条可用通路。
    // 【V1.2】补 PAPER:A4：1284 Device ID 是部分 Android 打印栈在「添加打印机」
    // 阶段推断默认纸型的旁路信源，此前完全没写纸型，会按地区默认回退 Letter。
    // 与 mDNS TXT 的 papermax=isoC-A4、IPP 的 media-default / media-col-default
    // 三处口径统一为 A4。注意 PAPER 不是 IEEE 1284 标准键、属推测性增强，
    // 客户端是否采纳未做字节级证明；真正保证输出 A4 的是桥侧 A4 锁定开关。
    return s_identity_mode
        ? "MFG:HP;MDL:DeskJet 2130 series;CMD:PCL3GUI;CLS:PRINTER;DES:HP DeskJet 2130 series;PAPER:A4;"
        : "MFG:ESP32;MDL:Print Bridge;CLS:PRINTER;DES:IPP Everywhere (PWG Raster);CMD:PWGRaster,URF,PCL3GUI;PAPER:A4;";
}

const char *printer_discovery_printer_name_str(void)
{
    return s_identity_mode ? "HP DeskJet 2130 series" : "ESP32 Printer";
}

// mDNS 服务实例名随身份模式切换（客户端打印机列表里显示的名字）
static const char *inst_name(void)
{
    return s_identity_mode ? "HP DeskJet 2130 series" : INSTANCE_NAME;
}

// 大缓冲一律放静态区，绝不放任务栈。
// mdns_task 原本栈上放了 in_buf[2048]+out_buf[2048]，send_announcement() 又放
// out[2048]，合计 6KB+；叠加 read_name_depth() 的递归缓冲后挤爆 8192 字节任务栈，
// 实测触发 "A stack overflow in task mdns_task" 并让设备反复重启，表现为
// AP/LAN 两侧端口间歇性不可达（ARP 丢失、ping 100% 丢包）。
// 这些缓冲只在 mdns_task 单任务内使用（含其调用的 send_announcement），静态化无并发风险。
static uint8_t s_in_buf[2048];
static uint8_t s_out_buf[2048];
static uint8_t s_ann_buf[2048];

// ---------------- 报文构造辅助 ----------------
typedef struct {
    uint8_t *buf;
    int      len;
    int      cap;
} pkt_t;

static void put_u8(pkt_t *p, uint8_t v)   { if (p->len < p->cap) p->buf[p->len] = v; p->len++; }
static void put_u16(pkt_t *p, uint16_t v) { put_u8(p, v>>8); put_u8(p, v&0xFF); }
static void put_u32(pkt_t *p, uint32_t v) { put_u16(p, v>>16); put_u16(p, v&0xFFFF); }

static void put_name(pkt_t *p, const char *name)
{
    const char *s = name;
    while (*s) {
        const char *dot = strchr(s, '.');
        int lablen = dot ? (int)(dot - s) : (int)strlen(s);
        put_u8(p, (uint8_t)lablen);
        for (int i = 0; i < lablen; i++) put_u8(p, (uint8_t)s[i]);
        s = dot ? dot + 1 : s + strlen(s);
    }
    put_u8(p, 0);
}

static int put_rr_head(pkt_t *p, const char *name, uint16_t type, uint16_t cls, uint32_t ttl)
{
    put_name(p, name);
    put_u16(p, type);
    put_u16(p, cls);
    put_u32(p, ttl);
    int rdlen_pos = p->len;
    put_u16(p, 0);
    return rdlen_pos;
}
static void patch_rdlen(pkt_t *p, int rdlen_pos)
{
    int rdlen = p->len - rdlen_pos - 2;
    p->buf[rdlen_pos]   = (uint8_t)(rdlen >> 8);
    p->buf[rdlen_pos+1] = (uint8_t)(rdlen & 0xFF);
}
static void put_ptr(pkt_t *p, const char *name, const char *target)
{ int rp = put_rr_head(p, name, 12, 0x0001, 4500); put_name(p, target); patch_rdlen(p, rp); }
static void put_srv(pkt_t *p, const char *name, uint16_t port, const char *target)
{ int rp = put_rr_head(p, name, 33, 0x8001, 4500);
  put_u16(p, 0); put_u16(p, 0); put_u16(p, port); put_name(p, target); patch_rdlen(p, rp); }
static void put_txt(pkt_t *p, const char *name, const char **txt, int n)
{ int rp = put_rr_head(p, name, 16, 0x8001, 4500);
  for (int i = 0; i < n; i++) { int l = (int)strlen(txt[i]); if (l>255) l=255;
    put_u8(p, (uint8_t)l); for (int j=0;j<l;j++) put_u8(p,(uint8_t)txt[i][j]); }
  patch_rdlen(p, rp); }
static void put_a(pkt_t *p, const char *name, const char *ip)
{ int rp = put_rr_head(p, name, 1, 0x8001, 4500);
  struct in_addr a; a.s_addr = inet_addr(ip);
  for (int i = 0; i < 4; i++) {
    put_u8(p, ((uint8_t*)&a.s_addr)[i]);
  }
  patch_rdlen(p, rp);
}

// ---------------- 应答生成 ----------------
// 共享 DNS-SD TXT 记录：兼容 Android 系统打印服务 / Mopria / AirPrint / Windows。
// 【一致性要求】pdl 必须与 ipp_server.c 的 document-format-supported 逐项一致。
// 若 TXT 里写了某个格式而 Get-Printer-Attributes 不返回，Mopria/WPS 会判
// 「不支持 IPP」并拒绝该打印机；反之（IPP 有而 TXT 无）部分插件也不选该设备。
// rp 必须与 IPP 响应的 printer-uri-supported 路径一致（均为 /ipp/print）。
//
// 【方向调整 2026-11-05】目标改为让桥接入 Android 系统打印服务 / Mopria：
//   - DJ2130 是 USB host-based 机型，HP 没有为它提供无线/网络驱动，
//     HP Print Service Plugin 按 MFG/MDL 匹配型号库必然失败，故不再声称 HP/DJ2130；
//     CMD:PCL3GUI 也会误导客户端直发 PCL3GUI，一并去掉。
//   - 改为通用 IPP Everywhere 身份：插件在手机端把文档渲染成 PWG Raster，
//     桥上把 image/pwg-raster / image/urf 转成 PCL3GUI 出纸，无需安装 HP 驱动。
//   - pdl 只保留桥真能出纸的格式，且与 document-format-default=image/pwg-raster
//     呼应；旧版宣称 pdf/jpeg/PCL/octet-stream 会让客户端优先选 PDF，
//     桥收到即丢弃 → IPP 仍报 completed → 「能退出但无输出」。
//
// 【mopria-certified 可选】该键会让插件按「认证设备」路径做严格自测（真实打印
// 一份 PWG Raster 并要求成功）。桥上转换链路尚未经物理目检确认，故默认关闭，
// 走通用 IPP Everywhere 校验（配合 universal 子类型 PTR 仍可发现）。
// 若手机端「搜不到打印机」，可把下面宏改为 1 重编译后再试。
#ifndef PRN_MOPRIA_CERTIFIED
#define PRN_MOPRIA_CERTIFIED 0
#endif
static const char *TXT_KEYS[] = {
    "txtvers=1",
    "qtotal=1",
    "rp=ipp/print",
    "ty=ESP32 Print Bridge (IPP Everywhere)",
    "adminurl=http://" HOSTNAME "/",
    "note=ESP32-S3 USB print bridge, PWG Raster / URF to PCL3GUI",
    // 与 build_printer_attrs() 的 document-format-supported 完全一致、顺序一致
    "pdl=image/pwg-raster,image/urf,application/octet-stream",
    // 身份通用化（与 ipp_server.c 的 printer-device-id 保持一致）
    "mfg=ESP32",
    "mdl=Print Bridge",
    // URF（Apple AirPrint / 部分 iOS、macOS 客户端）能力声明；与 pdl 里的 image/urf 对应。
    // RES8000 与 IPP 的 300dpi 不一致，改为 RS300；避免插件据此按高分辨率生成光栅。
    "urf=V1.4,CP1,W8,OB9,OFU0,RS300,SRGB24,DM1",
    // 纸张上限与介质类别：此前 TXT 完全没有 papermax，插件只能按自身区域默认
    // （通常 Letter）推断可打印尺寸，与 IPP 里新增的 A4 media-size 集合相矛盾。
    // 补上后 mDNS 发现阶段与 IPP 能力协商阶段对纸型的描述一致。
    "papermax=isoC-A4",
    "kind=document",
    "UUID=8d4a1c2b-0000-1000-8000-0020ff66aa77",
    "product=(ESP32 Print Bridge)",
    // printer-state / printer-state-reasons 不再写死在静态 TXT 表里：
    // 旧版恒报 "3 / none"，而 ipp_server.c 会按 USB 状态如实报 "5 / offline"。
    // 手机端发现阶段看到「可用」、IPP 能力协商阶段却看到「离线且不接受作业」，
    // 状态撕裂正是 Mopria 报「打印机连接异常 / 通讯时出错」的诱因之一。
    // 现由 emit_txt() 在每次应答时动态生成，与 build_printer_attrs() 同一口径。
    "Color=F",                       // 桥输出 1bit 黑白光栅，与 color-supported=0 一致
    "Duplex=F",
#if PRN_MOPRIA_CERTIFIED
    "mopria-certified=1.3",
#endif
};
#define NUM_TXT (sizeof(TXT_KEYS)/sizeof(TXT_KEYS[0]))

// 动态生成 TXT：状态键与 ipp_server.c build_printer_attrs() 使用完全相同的
// connected / issue 判定（usb_printer_is_connected() 在 sim 模式下亦为 true），
// 保证 mDNS 发现阶段与 IPP 能力协商阶段对「打印机是否可用」的描述一致。
// 局部数组在栈上，每次调用独立构造，避免多任务并发写静态缓冲造成串扰。
static void emit_txt(pkt_t *p, const char *name)
{
    bool connected = usb_printer_is_connected();
    bool issue     = connected && usb_printer_has_issue();
    char state[32], reasons[64];
    snprintf(state, sizeof(state), "printer-state=%d",
             connected ? (issue ? 5 : 3) : 5);
    snprintf(reasons, sizeof(reasons), "printer-state-reasons=%s",
             connected ? (issue ? "media-needed" : "none") : "offline");

    // 身份键随模式动态替换：TXT_KEYS 里 ty(3)/mfg(7)/mdl(8)/product(13)
    // 在 HP 模式下改为 DJ2130；pdl/rp/urf 等能力键不变（与 IPP 一致）。
    char ty[64], mfg[16], mdl[40], prod[48];
    if (s_identity_mode) {
        snprintf(ty,   sizeof(ty),   "ty=HP DeskJet 2130 series");
        snprintf(mfg,  sizeof(mfg),  "mfg=HP");
        snprintf(mdl,  sizeof(mdl),  "mdl=DeskJet 2130 series");
        snprintf(prod, sizeof(prod), "product=(HP DeskJet 2130 series)");
    } else {
        snprintf(ty,   sizeof(ty),   "ty=ESP32 Print Bridge (IPP Everywhere)");
        snprintf(mfg,  sizeof(mfg),  "mfg=ESP32");
        snprintf(mdl,  sizeof(mdl),  "mdl=Print Bridge");
        snprintf(prod, sizeof(prod), "product=(ESP32 Print Bridge)");
    }

    const char *keys[NUM_TXT + 2];
    for (int i = 0; i < (int)NUM_TXT; i++) keys[i] = TXT_KEYS[i];
    keys[3]  = ty;
    keys[7]  = mfg;
    keys[8]  = mdl;
    keys[13] = prod;
    keys[NUM_TXT]     = state;
    keys[NUM_TXT + 1] = reasons;
    put_txt(p, name, keys, (int)NUM_TXT + 2);
}

static const char *SUB_IPP_UNIVERSAL = "_universal._sub._ipp._tcp.local";

// 为一个服务实例生成 SRV + TXT + A（三项应答记录，全部计入 anc/ar 总和）
static void emit_instance(pkt_t *p, const svc_t *svc, const char *iface_ip)
{
    char inst[128];
    snprintf(inst, sizeof(inst), "%s.%s", inst_name(), svc->type);
    put_srv(p, inst, svc->port, HOSTNAME);
    emit_txt(p, inst);
    put_a(p, HOSTNAME, iface_ip);
}

static int build_response(const char *qname, uint16_t qtype, const char *iface_ip,
                          uint8_t *out, int out_cap, uint16_t id)
{
    pkt_t p = { out, 0, out_cap };
    // 关键修复：回显客户端查询的事务 ID。原代码写死为 0，导致 Android 等严格
    // mDNS 解析器丢弃应答（ID 不匹配），表现为“找不到打印机”。
    put_u16(&p, id); put_u16(&p, 0x8400); put_u16(&p, 0);
    int anc_pos = p.len; put_u16(&p, 0); put_u16(&p, 0);
    int ar_pos  = p.len; put_u16(&p, 0);
    int anc = 0, ar = 0;

    if (strcmp(qname, "_services._dns-sd._udp.local") == 0) {
        for (int i = 0; i < (int)NUM_SVCS; i++) {
            put_ptr(&p, "_services._dns-sd._udp.local", SVCS[i].type); anc++;
        }
        // 同时枚举 universal 子类型，便于部分系统/浏览器发现
        put_ptr(&p, "_services._dns-sd._udp.local", SUB_IPP_UNIVERSAL); anc++;
        // 关键：枚举应答里一并附带 IPP 实例的 SRV+TXT+A（additional records）。
        // 部分 Android / MIUI / WPS 的 mDNS 实现在拿到服务类型 PTR 后不会再单独
        // 发 SRV/TXT 查询，而是直接用同一应答里的附加记录；缺了它们会表现为
        // 「搜不到打印机」或「未发现可用打印机」，尤其在直连 AP 时更明显。
        emit_instance(&p, &SVCS[0], iface_ip); ar += 3;
    } else if (strcmp(qname, SUB_IPP_UNIVERSAL) == 0) {
        char inst[128]; snprintf(inst, sizeof(inst), "%s.%s", inst_name(), "_ipp._tcp.local");
        put_ptr(&p, SUB_IPP_UNIVERSAL, inst); anc++;
        emit_instance(&p, &SVCS[0], iface_ip); ar += 3;
    } else if (qtype == 12 || qtype == 255) {
        for (int i = 0; i < (int)NUM_SVCS; i++) {
            if (strcmp(qname, SVCS[i].type) == 0) {
                char inst[128]; snprintf(inst, sizeof(inst), "%s.%s", inst_name(), SVCS[i].type);
                put_ptr(&p, SVCS[i].type, inst); anc++;
                emit_instance(&p, &SVCS[i], iface_ip); ar += 3;
                break;
            }
        }
    } else if (qtype == 1 || qtype == 255) {
        if (strcmp(qname, HOSTNAME) == 0) { put_a(&p, HOSTNAME, iface_ip); anc++; }
    } else if (qtype == 33 || qtype == 255) {
        for (int i = 0; i < (int)NUM_SVCS; i++) {
            char inst[128]; snprintf(inst, sizeof(inst), "%s.%s", inst_name(), SVCS[i].type);
            if (strcmp(qname, inst) == 0) {
                emit_instance(&p, &SVCS[i], iface_ip); ar += 3; break;
            }
        }
    } else if (qtype == 16) {
        for (int i = 0; i < (int)NUM_SVCS; i++) {
            char inst[128]; snprintf(inst, sizeof(inst), "%s.%s", inst_name(), SVCS[i].type);
            if (strcmp(qname, inst) == 0) {
                emit_txt(&p, inst); anc++; break;
            }
        }
    }

    p.buf[anc_pos]   = (uint8_t)(anc >> 8); p.buf[anc_pos+1] = (uint8_t)(anc & 0xFF);
    p.buf[ar_pos]    = (uint8_t)(ar >> 8);  p.buf[ar_pos+1]  = (uint8_t)(ar & 0xFF);
    return p.len;
}

// ---------------- 查询解析 ----------------
static int read_name_depth(const uint8_t *buf, int buf_len, int off, char *name, int name_cap, int depth)
{
    if (depth > 12) return -1;   // 防止畸形/链式压缩指针导致无限递归爆栈
    int p = off, name_len = 0; name[0] = '\0'; bool first = true;
    while (p < buf_len) {
        uint8_t len = buf[p];
        if (len == 0) { p++; break; }
        if ((len & 0xC0) == 0xC0) {
            if (p + 1 >= buf_len) return -1;
            int ptr = ((len & 0x3F) << 8) | buf[p+1]; p += 2;
            char tmp[256]; int r = read_name_depth(buf, buf_len, ptr, tmp, sizeof(tmp), depth + 1);
            if (r < 0) return -1;
            if (!first && name_len < name_cap) name[name_len++] = '.';
            if (name_len + (int)strlen(tmp) < name_cap) {
                memcpy(name + name_len, tmp, strlen(tmp)); name_len += (int)strlen(tmp);
                name[name_len] = '\0';
            }
            return p;
        } else {
            p++;
            if (p + len > buf_len) return -1;
            if (!first && name_len < name_cap) name[name_len++] = '.';
            for (int i = 0; i < len && name_len < name_cap - 1; i++) name[name_len++] = (char)buf[p++];
            name[name_len] = '\0'; first = false;
        }
    }
    return p;
}

static int read_name(const uint8_t *buf, int buf_len, int off, char *name, int name_cap)
{
    return read_name_depth(buf, buf_len, off, name, name_cap, 0);
}

// ---------------- 网卡组播加入/移除 ----------------
static void join_group(const char *ip_str)
{
    ip4_addr_t group, ifaddr;
    group.addr = inet_addr(MDNS_GROUP);
    if (!ip_str || ip_str[0] == '\0') ifaddr.addr = INADDR_ANY;
    else if (strcmp(ip_str, "0.0.0.0") == 0) ifaddr.addr = INADDR_ANY;
    else ifaddr.addr = inet_addr(ip_str);
    err_t e = igmp_joingroup(&ifaddr, &group);
    ESP_LOGI(TAG, "IGMP 加入 %s (网卡 %s): %d", MDNS_GROUP, ip_str, e);
}

static void leave_group(const char *ip_str)
{
    ip4_addr_t group, ifaddr;
    group.addr = inet_addr(MDNS_GROUP);
    if (!ip_str || ip_str[0] == '\0' || strcmp(ip_str,"0.0.0.0")==0) ifaddr.addr = INADDR_ANY;
    else ifaddr.addr = inet_addr(ip_str);
    igmp_leavegroup(&ifaddr, &group);
}

// 记录已加入的网卡 IP（避免重复加入）
static char s_joined[3][16];
static int  s_joined_n = 0;

static void joined_add(const char *ip)
{
    for (int i = 0; i < s_joined_n; i++) if (strcmp(s_joined[i], ip) == 0) return;
    if (s_joined_n >= 3) return;
    strncpy(s_joined[s_joined_n], ip, 15); s_joined[s_joined_n][15] = '\0';
    s_joined_n++;
    join_group(ip);
}

void printer_discovery_set_sta(const char *ip)
{
    if (ip && ip[0]) joined_add(ip);
    else {
        // 移除所有非 AP 网卡
        const char *ap_ip = wifi_manager_get_ap_ip();
        for (int i = s_joined_n - 1; i >= 0; i--) {
            if (strcmp(s_joined[i], ap_ip) != 0) {
                leave_group(s_joined[i]);
                for (int j = i; j < s_joined_n - 1; j++) strcpy(s_joined[j], s_joined[j+1]);
                s_joined_n--;
            }
        }
    }
}

// ---------------- 主动公告（Unsolicited mDNS）----------------
// 让打印机无需等待客户端先发查询就主动出现，显著改善 Android/Windows 等
// 打印框架的发现体验（尤其部分系统只在打开打印对话框时短暂查询一次）。
static int build_announcement(const char *iface_ip, uint8_t *out, int cap)
{
    pkt_t p = { out, 0, cap };
    // 完整 12 字节 DNS 头：id / flags(应答+权威) / qd / an / ns / ar
    // （旧实现漏写 arcount，导致后续所有记录整体错位 2 字节，且包被截断）
    put_u16(&p, 0); put_u16(&p, 0x8400); put_u16(&p, 0);
    int an_pos = p.len; put_u16(&p, 0); put_u16(&p, 0); put_u16(&p, 0);
    int an = 0;

    // 服务枚举指针（_services._dns-sd._udp.local -> 各服务类型 + universal 子类型）
    for (int i = 0; i < (int)NUM_SVCS; i++) {
        put_ptr(&p, "_services._dns-sd._udp.local", SVCS[i].type); an++;
    }
    put_ptr(&p, "_services._dns-sd._udp.local", SUB_IPP_UNIVERSAL); an++;

    // 主动公告只携带 IPP 服务的完整 SRV+TXT+A（约 600 字节），确保单包不超 MTU、
    // 不被 IP 分片丢弃。mDNS 现仅暴露 IPP 服务（见 SVCS[] 说明），避免 Android/Mopria
    // 选中非 IPP 条目后拿 IPP 协议去连 RAW/LPD 端口而误报「不支持IPP协议」。
    char inst[128];
    snprintf(inst, sizeof(inst), "%s.%s", inst_name(), SVCS[0].type); // SVCS[0]=_ipp._tcp.local
    // universal 子类型 PTR：部分 Mopria / HP 打印服务按该子类型筛选 IPP Everywhere 设备
    put_ptr(&p, SUB_IPP_UNIVERSAL, inst); an++;
    put_ptr(&p, SVCS[0].type, inst); an++;
    put_srv(&p, inst, SVCS[0].port, HOSTNAME); an++;
    emit_txt(&p, inst); an++;
    put_a(&p, HOSTNAME, iface_ip); an++;

    p.buf[an_pos]   = (uint8_t)(an >> 8);
    p.buf[an_pos+1] = (uint8_t)(an & 0xFF);
    return p.len;
}

static void send_announcement(const char *iface_ip)
{
    if (!iface_ip || !iface_ip[0] || strcmp(iface_ip, "0.0.0.0") == 0) return;
    uint8_t *out = s_ann_buf;      // 静态缓冲，避免 2KB 栈分配导致 mdns_task 爆栈
    int len = build_announcement(iface_ip, out, sizeof(s_ann_buf));
    if (len <= 0) return;
    // 从对应网卡发出，A 记录已携带该网卡 IP
    struct in_addr mif; mif.s_addr = inet_addr(iface_ip);
    setsockopt(s_fd, IPPROTO_IP, IP_MULTICAST_IF, &mif, sizeof(mif));
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET; to.sin_port = htons(MDNS_PORT);
    to.sin_addr.s_addr = inet_addr(MDNS_GROUP);
    sendto(s_fd, (const char*)out, len, 0, (struct sockaddr*)&to, sizeof(to));
    ESP_LOGD(TAG, "已发送 mDNS 公告（网卡 %s）", iface_ip);
}

// ---------------- 应答任务 ----------------
static void mdns_task(void *arg)
{
    // 指向静态缓冲：不再在 8KB 任务栈上分配两个 2048B 数组
    uint8_t *in_buf  = s_in_buf;
    uint8_t *out_buf = s_out_buf;
    struct sockaddr_in from; socklen_t fromlen = sizeof(from);
    int64_t last_ann_ms = 0;

    while (1) {
        fd_set rfds; FD_ZERO(&rfds);
        if (s_fd >= 0) FD_SET(s_fd, &rfds);
        struct timeval tv = {1, 0};
        int n = select(s_fd + 1, &rfds, NULL, NULL, &tv);

        // 周期性主动公告：每 ~1s 在所有已加入网卡上广播。
        // MIUI / WPS 打开打印页面时往往只短暂监听一次查询窗口，2s 间隔容易错过，
        // 缩短到 1s 可显著提升直连 AP 时「无线局域网连接打印机」的命中率。
        int64_t now_ms = (int64_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
        if (now_ms - last_ann_ms >= 1000) {
            last_ann_ms = now_ms;
            for (int i = 0; i < s_joined_n; i++) send_announcement(s_joined[i]);
        }

        if (n <= 0) continue;
        if (!FD_ISSET(s_fd, &rfds)) continue;

        int r = recvfrom(s_fd, (char*)in_buf, sizeof(s_in_buf), 0,
                         (struct sockaddr*)&from, &fromlen);
        if (r <= 0) continue;
        if (r < 12) continue;

        uint16_t qid = (in_buf[0] << 8) | in_buf[1];   // 回显事务 ID

        // 关键修复：按“客户端来源子网”选择应答的 A 记录 IP，而非全局只用 STA IP。
        // 旧逻辑在 STA 联网时，所有应答（含来自热点 AP 侧的手机/电脑）都填 STA 的
        // 192.168.0.x 地址，而该地址从热点子网不可达 -> 设备被发现却连不上/“状态错误”。
        const char *ap_ip = wifi_manager_get_ap_ip();
        uint32_t from_a = from.sin_addr.s_addr;
        uint32_t ap_a   = inet_addr(ap_ip);
        const char *resp_ip;
        if (ap_ip[0] && ((from_a ^ ap_a) & 0x00FFFFFFu) == 0) {
            resp_ip = ap_ip;                       // 来自热点(AP)侧客户端 -> 回 AP IP
        } else if (wifi_manager_is_sta_connected() && wifi_manager_get_sta_ip() &&
                   wifi_manager_get_sta_ip()[0]) {
            resp_ip = wifi_manager_get_sta_ip();   // 来自局域网(LAN)侧客户端 -> 回 STA IP
        } else {
            resp_ip = ap_ip;
        }

        uint16_t qdcount = (in_buf[4] << 8) | in_buf[5];
        int off = 12;
        // RFC 6762：qclass 高位为 QU 位（要求单播应答）；源端口非 5353 的查询
        // 属 legacy 单播查询，同样必须单播应答。手机 WiFi 省电模式/路由器 AP
        // 常丢弃组播帧，导致「查询到了、应答收不到」→ 打印服务无法加入打印机。
        uint16_t from_port = ntohs(from.sin_port);
        for (int q = 0; q < qdcount && off < r; q++) {
            char qname[256];
            int consumed = read_name(in_buf, r, off, qname, sizeof(qname));
            if (consumed < 0) break;
            off = consumed;
            qlog_add(qname);
            if (off + 4 > r) break;
            uint16_t qtype  = (in_buf[off] << 8) | in_buf[off+1];
            uint16_t qclass = (in_buf[off+2] << 8) | in_buf[off+3];
            off += 4;
            bool qu     = (qclass & 0x8000) != 0;   // QU：要求单播应答
            bool legacy = from_port != MDNS_PORT;   // legacy 客户端：仅单播应答
            int out_len = build_response(qname, qtype, resp_ip, out_buf, sizeof(s_out_buf), qid);
            if (out_len > 12) {
                // 让 mDNS 应答从“被查询到的那张网卡”发出，避免 STA/AP 双网卡时源 IP 选错
                struct in_addr mif; mif.s_addr = inet_addr(resp_ip);
                setsockopt(s_fd, IPPROTO_IP, IP_MULTICAST_IF, &mif, sizeof(mif));
                if (legacy) {
                    // legacy 查询（RFC 6762 §6.7）：只单播应答，且须回显事务 ID
                    s_uni_resp++;
                    sendto(s_fd, (const char*)out_buf, out_len, 0,
                           (struct sockaddr*)&from, sizeof(from));
                } else {
                    struct sockaddr_in to = {0};
                    to.sin_family = AF_INET; to.sin_port = htons(MDNS_PORT);
                    to.sin_addr.s_addr = inet_addr(MDNS_GROUP);
                    sendto(s_fd, (const char*)out_buf, out_len, 0, (struct sockaddr*)&to, sizeof(to));
                    if (qu) {
                        // QU 查询：组播应答之外追加单播副本，直发查询源，
                        // 绕过 AP 组播抑制 / 手机省电组播过滤
                        s_uni_resp++;
                        sendto(s_fd, (const char*)out_buf, out_len, 0,
                               (struct sockaddr*)&from, sizeof(from));
                    }
                }
            }
        }
    }
}

esp_err_t printer_discovery_start(void)
{
    s_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_fd < 0) { ESP_LOGE(TAG, "mDNS socket 创建失败"); return ESP_ERR_NO_MEM; }
    int yes = 1;
    setsockopt(s_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    // mDNS 规范要求 IP TTL=255；部分 Android / MIUI 的严格 mDNS 解析器会丢弃
    // TTL != 255 的组播包，表现为「未发现可用打印机」。LWIP 默认组播 TTL 不保证为 255，
    // 这里显式设定，主动公告与查询应答都受益。
    uint8_t mc_ttl = 255;
    setsockopt(s_fd, IPPROTO_IP, IP_MULTICAST_TTL, &mc_ttl, sizeof(mc_ttl));
    struct sockaddr_in baddr = {0};
    baddr.sin_family = AF_INET; baddr.sin_port = htons(MDNS_PORT);
    baddr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_fd, (struct sockaddr*)&baddr, sizeof(baddr)) != 0) {
        ESP_LOGE(TAG, "mDNS 绑定 :5353 失败"); close(s_fd); s_fd = -1; return ESP_FAIL;
    }
    // 在 AP 网卡上加入组播组
    joined_add(wifi_manager_get_ap_ip());

    // 栈给 12KB：read_name_depth() 支持 12 层压缩指针递归（每层 256B），
    // 留出充足余量，避免畸形 mDNS 包把任务栈打爆。
    BaseType_t ok = xTaskCreate(mdns_task, "mdns_task", 12288, NULL, 4, NULL);
    if (ok != pdPASS) { ESP_LOGE(TAG, "创建 mDNS 任务失败"); return ESP_ERR_NO_MEM; }
    ESP_LOGI(TAG, "mDNS 发现服务已启动（组播 %s:5353）", MDNS_GROUP);
    return ESP_OK;
}
