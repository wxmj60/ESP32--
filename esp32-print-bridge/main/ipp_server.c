/*
 * ipp_server.c — IPP 打印服务（端口 631）
 *
 * 支持：
 *  - Get-Printer-Attributes / CUPS-Get-Printers / Get-Jobs / Get-Job-Attributes
 *    / Validate-Job / CancelJob
 *  - Print-Job 与两阶段 Create-Job + Send-Document（Windows/macOS 驱动常用）
 *  - HTTP 封装的 IPP（CUPS/Windows/macros）与裸 IPP（部分客户端）
 *  - HTTP chunked 分块传输（Android Mopria / 部分客户端使用）与 Expect: 100-continue
 *  - 非 POST 的 HTTP 端点探测（GET /、OPTIONS /、HEAD /ipp/print、GET /ipp/print）
 *
 * 协议一致性（本轮修复，依据 RFC 8010 / RFC 8011 / PWG 5100.14 / Mopria）：
 *  - 分隔符标签 0x01=operation 0x02=job 0x03=end 0x04=printer。旧代码把
 *    JOB/PRINTER 写反，打印机属性被声明进「作业属性组」，严格客户端在
 *    printer 组读不到必需属性，直接判「打印机连接异常」。
 *  - 值标签 0x41=textWithoutLanguage / 0x42=nameWithoutLanguage 用于纯字符串；
 *    0x35/0x36 是 WithLanguage 复合语法，纯字符串误用会让属性段整体错位。
 *  - 【方向调整 2026-11-05】driverless 能力声明已收敛为
 *    image/pwg-raster（default）+ image/urf + application/octet-stream（仅兼容兜底），
 *    并如实声明单色 / 1bit / 300dpi。旧版同时宣称 pdf/jpeg/HP-PCL 等 6 种格式，
 *    但桥只能转换 PWG/URF，客户端优先选 PDF 时桥安全丢弃、IPP 却返回 completed，
 *    表现为「连接正常、能退出、物理无输出」。收敛后强制客户端走可转换的光栅链路。
 *    详见 build_printer_attrs() 与 printer_discovery.c 的 TXT pdl=。
 *  - 作业状态 job-state：RFC 8011 §5.3.7 中 3=pending、5=processing、
 *    9=completed。旧代码两处返回 3 却注释成 completed，Android/WPS 提交后
 *    轮询 Get-Job-Attributes 永远拿到 pending，界面卡在「打印机打印」转圈。
 *    现 Print-Job / Send-Document / Get-Job-Attributes 返回 9=completed，
 *    Create-Job 仍返回 3=pending（文档尚未到达）。
 *  - 每次作业记录 document-format / 头部 magic / 尾部 / 字节数，经
 *    ipp_server_last_job_json() 暴露到 /status，用于诊断「连上但不出纸」。
 *  - 【连接健壮性 2026-11-05】工作线程改为分阶段 recv 超时：等请求头 5s、
 *    头完整后 30s。半开连接不再把 6 个线程各占满 30s，消除手机端
 *    「通信中断 / 打印机连接异常」；真实作业（100-continue 后渲染、chunked）
 *    仍按长超时处理。详见 handle_client() 内注释。
 *
 * 目标路径（Android 系统打印服务 / Mopria Print Service，driverless）：
 *  - DJ2130 是 USB host-based 机型，HP 未提供无线/网络驱动，因此 HP Print Service
 *    Plugin 的 MFG/MDL 型号匹配路径不可行。改由插件在手机端把任意文档渲染成
 *    标准 PWG Raster，桥上解码 PackBits 并转换为 PCL3GUI 光栅命令后发往 DJ2130，
 *    全程不需要安装任何 HP 驱动。发现走 mDNS _ipp._tcp，打印走 IPP 631。
 *  - 该转换链路已通过字节级保真验证（与 hpcups 权威序列逐字节一致），
 *    物理出纸也已确认（2026-11-05 Mopria 实打）；但【整页内容是否完整出图仍待
 *    目检确认】。IPP 的 completed 只代表文档入队，不能作为出纸证据。
 *
 * 重要限制（如实说明）：
 *  - 桥上 PWG / URF 转换均可接受 1bpp(black_1)、8bpp(sGray)、24bpp(sRGB)
 *    源光栅；后两者经 4x4 Bayer 有序抖动降为 1bit 黑白后送 PCL3GUI。
 *    【2026-11-05 实测】Mopria 即便在单色模式下也提交 8bpp sGray
 *    （W=2480 H=3507 bpp=8 bpl=2480），只支持 bpp=1 会整页丢弃、零输出。
 *    抖动输出为 1bit，色彩/灰阶不保真。PDF / JPEG 无法在 MCU 上渲染，
 *    收到即明确告警并安全丢弃，绝不把非 PCL3GUI 字节灌进打印机。
 *  - IPP 层在文档送入打印队列后即返回 completed，无法感知物理出纸是否成功；
 *    排查请以串口日志（[作业#] fmt= / bytes=、转换完成/丢弃告警）与 /status、
 *    /lastjob 为准，不要以客户端「打印完成」提示作为出纸证据。
 *  - Windows RAW 9100（PC 端驱动渲染 PCL3GUI）与网页 /print 仍是独立可用路径，
 *    不经过本文件的格式协商与转换。
 */
#include "ipp_server.h"
#include "print_bridge.h"
#include "printer_discovery.h"
#include "wifi_manager.h"
#include "usb_printer_host.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <ctype.h>
#include <inttypes.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/select.h>
#include <unistd.h>
#include <errno.h>

#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0
#endif

static const char *TAG = "ipp";

#define IPP_PORT 631

// -------- 收到的 IPP 操作日志（诊断：观察 HP Print Service / HP Smart 实际发了哪些操作）--------
#define IPPOP_N 8
#define IPPOP_CAP 64
static char s_ipp_ops[IPPOP_N][IPPOP_CAP];
static int  s_ipp_ops_head = 0, s_ipp_ops_n = 0;
static const char *ipp_op_name(uint16_t op)
{
    switch (op) {
        case 0x0002: return "Print-Job";
        case 0x0004: return "Validate-Job";
        case 0x0005: return "Create-Job";
        case 0x0006: return "Send-Document";
        case 0x0008: return "Cancel-Job";
        case 0x0009: return "Get-Job-Attributes";
        case 0x000A: return "Get-Jobs";
        case 0x000B: return "Get-Printer-Attributes";
        case 0x4001: return "CUPS-Get-Printers";
        case 0x4002: return "CUPS-Add-Modify-Printer";
        case 0x4003: return "CUPS-Delete-Printer";
        case 0x4008: return "CUPS-Get-Classes";
        default:     return "Unknown";
    }
}
// 已知 IPP 操作码集合（RFC 8011 / CUPS 扩展），用于请求头重同步判定
static bool ipp_op_is_known(uint16_t op)
{
    switch (op) {
        case 0x0002: case 0x0003: case 0x0004: case 0x0005:
        case 0x0006: case 0x0007: case 0x0008: case 0x0009:
        case 0x000A: case 0x000B: case 0x000C: case 0x000D:
        case 0x000E: case 0x0010: case 0x0011: case 0x0012:
        case 0x0013: case 0x0014: case 0x0015:
        case 0x4001: case 0x4002: case 0x4003: case 0x4008:
            return true;
        default:
            return false;
    }
}

// ---- 最近 IPP 连接传输形态诊断 ----
// 记录每个请求的来源(直连631 / 80端口代理)、方法/路径、CL/chunked/Expect、
// 原始 IPP 头 16 字节、重同步偏移与最终 op。用于定位「能发现但加不进去」
// 这类握手失败：一眼即可分辨是客户端多带前缀、chunked 还是走错端口。
#define IPPHTTP_N   6
#define IPPHTTP_CAP 160
static char s_ipp_http[IPPHTTP_N][IPPHTTP_CAP];
static int  s_ipp_http_head = 0, s_ipp_http_n = 0;
// chunked 分支的重同步偏移（诊断用；多线程下仅供观察，不影响转换）
static volatile int s_chunk_sync = 0;

void ipp_http_log(const char *via, const char *src, const char *method, const char *path,
                  int cl, bool chunked, bool expect100, int sync,
                  const uint8_t *raw, int raw_len, uint16_t op)
{
    char hex[33] = {0};
    int hn = raw_len < 16 ? raw_len : 16;
    if (raw && hn > 0)
        for (int i = 0; i < hn; i++) snprintf(hex + i * 2, 3, "%02X", raw[i]);
    char e[IPPHTTP_CAP];
    // src= 记录真实来源 IP：区分手机 Mopria 与 PC 复现脚本。若现场报「无法使用」
    // 而 ipp_http 里只有 PC 地址，就说明失败发生在连接建立之前（发现/寻址），
    // 而不是能力应答内容，可避免继续在 IPP 属性上盲改。
    snprintf(e, sizeof(e), "%s|src=%s|%s %s|op=%04X|cl=%d|chk=%d|exp=%d|sync=%d|%s",
             via ? via : "?", (src && src[0]) ? src : "-",
             (method && method[0]) ? method : "-",
             (path && path[0]) ? path : "-", op, cl,
             (int)chunked, (int)expect100, sync, hex);
    strncpy(s_ipp_http[s_ipp_http_head], e, IPPHTTP_CAP - 1);
    s_ipp_http[s_ipp_http_head][IPPHTTP_CAP - 1] = '\0';
    s_ipp_http_head = (s_ipp_http_head + 1) % IPPHTTP_N;
    if (s_ipp_http_n < IPPHTTP_N) s_ipp_http_n++;
}

int ipp_server_recent_http(char out[][160], int max)
{
    int n = 0;
    for (int i = s_ipp_http_n; i > 0 && n < max; i--) {
        int idx = (s_ipp_http_head + IPPHTTP_N - i) % IPPHTTP_N;
        strncpy(out[n], s_ipp_http[idx], IPPHTTP_CAP - 1);
        out[n][IPPHTTP_CAP - 1] = '\0'; n++;
    }
    return n;
}

static void ipp_op_log(uint16_t op)
{
    const char *nm = ipp_op_name(op);
    char e[IPPOP_CAP];
    snprintf(e, sizeof(e), "0x%04X %s", op, nm);
    strncpy(s_ipp_ops[s_ipp_ops_head], e, IPPOP_CAP - 1);
    s_ipp_ops[s_ipp_ops_head][IPPOP_CAP - 1] = '\0';
    s_ipp_ops_head = (s_ipp_ops_head + 1) % IPPOP_N;
    if (s_ipp_ops_n < IPPOP_N) s_ipp_ops_n++;
    ESP_LOGI(TAG, "收到 IPP 操作: %s", e);
}
int ipp_server_recent_ops(char out[][64], int max)
{
    int n = 0;
    for (int i = s_ipp_ops_n; i > 0 && n < max; i--) {
        int idx = (s_ipp_ops_head + IPPOP_N - i) % IPPOP_N;
        strncpy(out[n], s_ipp_ops[idx], 63); out[n][63] = '\0'; n++;
    }
    return n;
}

// ---- Get-Printer-Attributes 请求的 requested-attributes 抓取（诊断：HP Print Service 要哪些属性）----
// 解析请求操作属性组，提取 requested-attributes(1setOf keyword) 各成员值。
// 这些名字直接告诉我们 HP 客户端缺什么，从而精准补齐 IPP 应答。
#define IPPREQ_N 8
#define IPPREQ_CAP 40
static char s_ipp_req[IPPREQ_N][IPPREQ_CAP];
static int  s_ipp_req_head = 0, s_ipp_req_n = 0;
static int  s_ipp_req_count = 0;   // 抓到过 requested-attributes 的 Get-Printer-Attributes 次数
static void ipp_capture_requested_attrs(const uint8_t *ipp, int len)
{
    if (!ipp || len < 9) return;
    int off = 9;   // 跳过 version(2) + op(2) + reqid(4) + operation-group-tag(1)
    bool in_req = false;
    int collected = 0;
    while (off < len) {
        uint8_t tag = ipp[off++];
        if (tag == 0x03) break;                 // end-of-attributes
        if (tag == 0x02 || tag == 0x04) break;  // 不应出现在请求里
        if (off + 2 > len) break;
        // RFC 8010：name-length 是 2 字节大端。旧实现只读 1 字节，遇到名字
        // 长度 >255 或后续属性时整体错位，ipp_req 永远为空，看不到 Mopria 的
        // requested-attributes 清单。
        int nameLen = (ipp[off] << 8) | ipp[off + 1];
        off += 2;
        char name[64] = {0};
        if (nameLen > 0) {
            if (off + nameLen > len) break;
            int c = nameLen < 63 ? nameLen : 63;
            memcpy(name, ipp + off, c);
            in_req = (c == 20 && memcmp(name, "requested-attributes", 20) == 0);
            off += nameLen;
        }
        if (off + 2 > len) break;
        int vlen = (ipp[off] << 8) | ipp[off + 1];
        off += 2;
        if (off + vlen > len) break;
        if (in_req) {
            char val[IPPREQ_CAP];
            int c = vlen < IPPREQ_CAP - 1 ? vlen : IPPREQ_CAP - 1;
            memcpy(val, ipp + off, c); val[c] = '\0';
            strncpy(s_ipp_req[s_ipp_req_head], val, IPPREQ_CAP - 1);
            s_ipp_req[s_ipp_req_head][IPPREQ_CAP - 1] = '\0';
            s_ipp_req_head = (s_ipp_req_head + 1) % IPPREQ_N;
            if (s_ipp_req_n < IPPREQ_N) s_ipp_req_n++;
            collected++;
        }
        off += vlen;
    }
    if (collected > 0) s_ipp_req_count++;
}
int ipp_server_recent_req(char out[][40], int max)
{
    int n = 0;
    for (int i = s_ipp_req_n; i > 0 && n < max; i--) {
        int idx = (s_ipp_req_head + IPPREQ_N - i) % IPPREQ_N;
        strncpy(out[n], s_ipp_req[idx], 39); out[n][39] = '\0'; n++;
    }
    return n;
}
int ipp_server_req_count(void) { return s_ipp_req_count; }

// ==== 【V1.2.2】Print-Job 的 job template 属性抓取 ====
// 目的：确认客户端有没有在 IPP 层声明纸型（media / media-col 等）。此前 IPP
// 属性段在 find_doc_start() 之后被整体丢弃，桥只能看到 PWG 光栅页头，无法区分
// 「客户端声明 A4 但渲染层改用 Letter」与「客户端根本没声明纸型」。
// 推进规则与 find_doc_start() 一致：tag<0x10 为分隔符，其余按
// tag | nameLen(2) | name | valueLen(2) | value；nameLen=0 沿用上一属性名。
// 只做诊断读取，结果经 /status 的 ipp_job_attrs 暴露，不参与打印/转换决策。
#define IPPJOB_CAP 768
static char s_ipp_job_attrs[IPPJOB_CAP] = {0};

static void ipp_capture_job_attrs(const uint8_t *ipp, int len)
{
    if (!ipp || len < 9) return;
    s_ipp_job_attrs[0] = '\0';
    size_t o = 0;
    int off = 8;                       // version(2) + op(2) + request-id(4)
    char last[64] = {0};
    int last_len = 0;
    bool has_media = false;
    int n = 0;
    while (off < len) {
        uint8_t tag = ipp[off++];
        if (tag < 0x10) {
            if (tag == 0x03) break;    // end-of-attributes
            continue;                  // 0x01 operation / 0x02 job / 0x04 printer
        }
        if (off + 2 > len) break;
        int nl = (ipp[off] << 8) | ipp[off + 1]; off += 2;
        char name[64]; int nn;
        if (nl > 0) {
            if (off + nl > len) break;
            nn = (nl < 63) ? nl : 63;
            memcpy(name, ipp + off, nn); name[nn] = '\0';
            // /status 直接把结果嵌进 JSON 字符串，属性名同样要过滤引号/反斜杠/控制字符
            for (int k = 0; k < nn; k++) {
                uint8_t c = (uint8_t)name[k];
                if (c < 0x20 || c > 0x7E || c == '"' || c == '\\') name[k] = '.';
            }
            memcpy(last, name, nn + 1); last_len = nn;
            off += nl;
        } else {
            memcpy(name, last, last_len + 1); nn = last_len;
        }
        if (off + 2 > len) break;
        int vl = (ipp[off] << 8) | ipp[off + 1]; off += 2;
        if (off + vl > len) break;
        const uint8_t *v = ipp + off;
        bool media_related = (strstr(name, "media") != NULL);
        bool show_val = media_related ||
                        strstr(name, "PageSize") || strstr(name, "resolution") ||
                        strstr(name, "document-format") || strstr(name, "orientation") ||
                        strstr(name, "print-quality") || strstr(name, "margin");
        if (media_related) has_media = true;
        int w;
        if (show_val) {
            char val[48];
            int vc = (vl < (int)sizeof(val) - 1) ? vl : (int)sizeof(val) - 1;
            for (int k = 0; k < vc; k++) {
                uint8_t c = v[k];
                val[k] = (c >= 0x20 && c <= 0x7E && c != '"' && c != '\\') ? (char)c : '.';
            }
            val[vc] = '\0';
            w = snprintf(s_ipp_job_attrs + o, IPPJOB_CAP - o, "%s%s=%s",
                         n ? " | " : "", name, val);
        } else {
            w = snprintf(s_ipp_job_attrs + o, IPPJOB_CAP - o, "%s%s",
                         n ? " | " : "", name);
        }
        if (w < 0 || o + (size_t)w >= IPPJOB_CAP - 32) break;
        o += (size_t)w;
        n++;
        off += vl;
    }
    if (!has_media)
        snprintf(s_ipp_job_attrs + o, IPPJOB_CAP - o, "%sNO_MEDIA_ATTR", n ? " | " : "");
}

const char *ipp_server_job_attrs(void) { return s_ipp_job_attrs; }

// ---- IPP 分隔符标签（delimiter tag），RFC 8010 Table 2 ----
// 0x01=operation-attributes-tag  0x02=job-attributes-tag
// 0x03=end-of-attributes-tag     0x04=printer-attributes-tag
// 0x05=unsupported-attributes-tag
// 【严重修复】旧代码把 JOB/PRINTER 写反（JOB=0x04, PRINTER=0x02），导致
// Get-Printer-Attributes 应答里全部打印机属性被标成「作业属性组」，严格客户端
// （Android 系统打印服务 / Mopria / HP 打印服务 / WPS）在 printer 组读不到
// printer-state / document-format-supported 等必需属性，判定「打印机连接异常」。
#define IPP_TAG_OPERATION        0x01
#define IPP_TAG_JOB              0x02
#define IPP_TAG_PRINTER          0x04
#define IPP_TAG_END              0x03
#define IPP_TAG_UNSUPPORTED      0x05

// ---- IPP 值标签（value tag），RFC 8010 Table 4/5/6 ----
// 0x35 textWithLanguage / 0x36 nameWithLanguage 是「复合语法」：
//   值 = langLen(2) + lang + valLen(2) + value
// 若用这两个 tag 却只写纯字符串，严格解析器会按复合语法把前两字节当成
// 语言长度，属性段从该处开始整体错位，后续所有属性解析失败。
// printer-name / job-name 属 name 语法，printer-info / -location /
// -make-and-model 属 text 语法，都必须用 0x41/0x42（WithoutLanguage）。
#define IPP_TAG_CHARSET          0x47
#define IPP_TAG_NATLANG          0x48
#define IPP_TAG_KEYWORD          0x44
#define IPP_TAG_ENUM             0x23
#define IPP_TAG_BOOL             0x22
#define IPP_TAG_INT              0x21
#define IPP_TAG_RANGE            0x33
#define IPP_TAG_DATETIME         0x31
#define IPP_TAG_URI              0x45
#define IPP_TAG_MIMETYPE         0x49
#define IPP_TAG_TEXTLANG         0x35
#define IPP_TAG_NAMELANG         0x36
#define IPP_TAG_TEXT             0x41
#define IPP_TAG_NAME             0x42
#define IPP_TAG_RESOLUTION       0x32
// collection 语法（RFC 8011 / IPP Everywhere media-size-supported）
#define IPP_TAG_BEGINCOL         0x34
#define IPP_TAG_MEMBERNAME       0x4A
#define IPP_TAG_ENDCOL           0x37

// 简单的大小写不敏感子串查找（newlib 未必提供 strcasestr）
static char *stristr(const char *hay, const char *needle)
{
    if (!hay || !needle) return NULL;
    int nlen = (int)strlen(needle);
    if (nlen == 0) return (char*)hay;
    for (int i = 0; hay[i]; i++) {
        int j = 0;
        while (needle[j] && hay[i+j] &&
               (tolower((unsigned char)hay[i+j]) == tolower((unsigned char)needle[j]))) { j++; }
        if (j == nlen) return (char*)&hay[i];
    }
    return NULL;
}

#define IPP_OP_PRINT_JOB         0x0002
#define IPP_OP_VALIDATE_JOB      0x0004
#define IPP_OP_CREATE_JOB        0x0005
#define IPP_OP_SEND_DOCUMENT     0x0006
#define IPP_OP_CANCEL_JOB        0x0008
#define IPP_OP_GET_JOB_ATTRS     0x0009
#define IPP_OP_GET_PRINTER_ATTRS 0x000B
#define IPP_OP_GET_JOBS          0x000A
#define IPP_OP_CUPS_GET_PRINTERS 0x4001

typedef struct {
    uint8_t *buf;
    int      len;
    int      cap;
    // 应答 IPP version-number：回显请求版本（RFC 8011 §4.1.4.1）。
    // Mopria 发 2.0，旧实现固定回 1.1 却又声明 ipp-versions-supported=1.1,2.0，
    // 严格客户端会据此拒绝应答。0 表示调用方未指定，回退到 1.1。
    uint16_t ver;
} ipp_pkt_t;

static void ipp_u8(ipp_pkt_t *p, uint8_t v)   { if (p->len < p->cap) p->buf[p->len++] = v; }
static void ipp_u16(ipp_pkt_t *p, uint16_t v) { ipp_u8(p, v>>8); ipp_u8(p, v&0xFF); }
static void ipp_u32(ipp_pkt_t *p, uint32_t v) { ipp_u16(p, v>>16); ipp_u16(p, v&0xFFFF); }

static void ipp_attr_begin(ipp_pkt_t *p, uint8_t tag, const char *name)
{
    ipp_u8(p, tag);
    int nl = name ? (int)strlen(name) : 0;
    ipp_u16(p, nl);
    for (int i = 0; i < nl; i++) ipp_u8(p, (uint8_t)name[i]);
}
// 原始值（按字节写入，长度显式给出）——用于 resolution 等复合语法
static void ipp_val_raw(ipp_pkt_t *p, const uint8_t *v, int vl)
{ ipp_u16(p, vl); for (int i = 0; i < vl; i++) ipp_u8(p, v[i]); }
static void ipp_val_str(ipp_pkt_t *p, const char *val)
{
    int vl = (int)strlen(val);
    ipp_val_raw(p, (const uint8_t *)val, vl);
}
static void ipp_val_int(ipp_pkt_t *p, uint32_t v)
{
    ipp_u16(p, 4);
    ipp_u32(p, v);
}

static void ipp_add_str(ipp_pkt_t *p, uint8_t tag, const char *name, const char *val)
{ ipp_attr_begin(p, tag, name); ipp_val_str(p, val); }
static void ipp_add_raw(ipp_pkt_t *p, uint8_t tag, const char *name, const uint8_t *v, int vl)
{ ipp_attr_begin(p, tag, name); ipp_val_raw(p, v, vl); }
static void ipp_add_mime(ipp_pkt_t *p, const char *name, const char *val)
{ ipp_attr_begin(p, IPP_TAG_MIMETYPE, name); ipp_val_str(p, val); }
static void ipp_add_int(ipp_pkt_t *p, uint8_t tag, const char *name, uint32_t v)
{ ipp_attr_begin(p, tag, name); ipp_val_int(p, v); }
static void ipp_add_bool(ipp_pkt_t *p, const char *name, uint8_t v)
{ ipp_attr_begin(p, IPP_TAG_BOOL, name); ipp_u16(p, 1); ipp_u8(p, v ? 1 : 0); }
// 同一属性的第二个及以后取值（name 置空）
static void ipp_add_more_mime(ipp_pkt_t *p, const char *val)
{ ipp_attr_begin(p, IPP_TAG_MIMETYPE, NULL); ipp_val_str(p, val); }

// ---- collection 语法（RFC 8010 §3.1.6 Figure 6 / §3.1.7 Figure 7）----
// RFC 原文：begCollection 的 "value-length (value is 0x0000)"，成员由
// memberAttrName(0x4A, name-length=0) + 成员值属性逐项编码，最后以
// endCollection(0x37, name-length=0, value-length=0) 结束。**RFC 没有、也不允许**
// 「4 字节 member-attributes-count」字段。
//
// 【2026-11-07 纠错】此前一轮误把「补 4 字节成员计数」当成 RFC 修复，写成
//   begCollection(value-length=59) + count(2) + 内联成员 + endCollection
// 同一段字节被「按 value-length 整体跳过」和「按成员逐项解析」两种规则重复计数：
// 严格解析器（Mopria / HP Print Service）要么从集合处错位、要么把整个集合当成
// 不透明 blob（A4 的 x/y 尺寸对客户端不可见），能力应答因此被拒；宽松解析器
// （WPS）只是跳过 59 字节，所以能继续用。这正是「WPS 正常、Mopria 无法使用」的
// 编码层差异。现按 RFC 原文改正，并同步修正 verify_ipp_strict.py 的自证式解析。
static void ipp_add_coll_int2(ipp_pkt_t *p, const char *attr_name,
                              const char *m1, uint32_t v1,
                              const char *m2, uint32_t v2)
{
    ipp_attr_begin(p, IPP_TAG_BEGINCOL, attr_name);
    ipp_u16(p, 0);                                  // value-length MUST be 0x0000
    ipp_attr_begin(p, IPP_TAG_MEMBERNAME, NULL); ipp_val_str(p, m1);
    ipp_attr_begin(p, IPP_TAG_INT, NULL);        ipp_val_int(p, v1);
    ipp_attr_begin(p, IPP_TAG_MEMBERNAME, NULL); ipp_val_str(p, m2);
    ipp_attr_begin(p, IPP_TAG_INT, NULL);        ipp_val_int(p, v2);
    ipp_attr_begin(p, IPP_TAG_ENDCOL, NULL);     ipp_u16(p, 0);
}

// ==== ESP32Print V1.2：media-col-default（RFC 8011 §5.2.12 / IPP Everywhere）====
// V1.1 只给了 media-default/supported 两个 keyword 与 media-size-supported 集合，
// 没有 media-col-default。部分 Android 打印栈（尤其自动发现条目）在「添加打印机」
// 阶段拿不到默认 media-col，就按地区默认回退成 Letter 并缓存，之后即便 IPP
// 明确给了 A4 尺寸也不再改。这里补上完整的默认集合：
//   media-size      -> 嵌套 collection(x-dimension / y-dimension, 1/100 mm)
//   media-size-name -> keyword（不解析嵌套的客户端也能读到 A4）
//   四边 margin     -> integer 0（与 media-*-margin-supported=0 一致）
//   media-source / media-type -> keyword
// 嵌套集合同样严格按 RFC 8010 §3.1.6：begCollection 的 value-length 必须为 0，
// 成员用 memberAttrName(0x4A, name-length=0) 编码，endCollection 收尾，
// 绝不能写「4 字节成员计数」（V1.0 阶段那个错误会让严格解析器整体错位）。
static void ipp_add_mediacol_default(ipp_pkt_t *p, uint32_t x, uint32_t y)
{
    ipp_attr_begin(p, IPP_TAG_BEGINCOL, "media-col-default");
    ipp_u16(p, 0);                                  // begCollection vlen MUST be 0x0000

    // media-size：嵌套 collection
    ipp_attr_begin(p, IPP_TAG_MEMBERNAME, NULL); ipp_val_str(p, "media-size");
    ipp_attr_begin(p, IPP_TAG_BEGINCOL, NULL);   ipp_u16(p, 0);
    ipp_attr_begin(p, IPP_TAG_MEMBERNAME, NULL); ipp_val_str(p, "x-dimension");
    ipp_attr_begin(p, IPP_TAG_INT, NULL);        ipp_val_int(p, x);
    ipp_attr_begin(p, IPP_TAG_MEMBERNAME, NULL); ipp_val_str(p, "y-dimension");
    ipp_attr_begin(p, IPP_TAG_INT, NULL);        ipp_val_int(p, y);
    ipp_attr_begin(p, IPP_TAG_ENDCOL, NULL);     ipp_u16(p, 0);

    // 关键字兜底：不读嵌套集合的客户端也能从 media-size-name 拿到 A4
    ipp_attr_begin(p, IPP_TAG_MEMBERNAME, NULL); ipp_val_str(p, "media-size-name");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL);    ipp_val_str(p, "iso_a4_210x297mm");

    static const char *margins[4] = {
        "media-left-margin", "media-right-margin",
        "media-top-margin",  "media-bottom-margin"
    };
    for (int i = 0; i < 4; i++) {
        ipp_attr_begin(p, IPP_TAG_MEMBERNAME, NULL); ipp_val_str(p, margins[i]);
        ipp_attr_begin(p, IPP_TAG_INT, NULL);        ipp_val_int(p, 0);
    }
    ipp_attr_begin(p, IPP_TAG_MEMBERNAME, NULL); ipp_val_str(p, "media-source");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL);    ipp_val_str(p, "main");
    ipp_attr_begin(p, IPP_TAG_MEMBERNAME, NULL); ipp_val_str(p, "media-type");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL);    ipp_val_str(p, "stationery");

    ipp_attr_begin(p, IPP_TAG_ENDCOL, NULL);     ipp_u16(p, 0);
}

// 分辨率语法（0x32，9 字节：xres,yres,单位）
static void ipp_add_resolution(ipp_pkt_t *p, const char *name, uint32_t dpi)
{
    uint8_t v[9] = { (uint8_t)(dpi>>24),(uint8_t)(dpi>>16),(uint8_t)(dpi>>8),(uint8_t)dpi,
                     (uint8_t)(dpi>>24),(uint8_t)(dpi>>16),(uint8_t)(dpi>>8),(uint8_t)dpi, 3 };
    ipp_add_raw(p, IPP_TAG_RESOLUTION, name, v, 9);
}
// rangeOfInteger 语法（0x33，8 字节：lower/upper 各 4 字节）。
// copies-supported 等属性用 4 字节 integer 会让严格解析器少读 4 字节而错位。
static void ipp_add_range(ipp_pkt_t *p, const char *name, uint32_t lo, uint32_t hi)
{
    uint8_t v[8] = { (uint8_t)(lo>>24),(uint8_t)(lo>>16),(uint8_t)(lo>>8),(uint8_t)lo,
                     (uint8_t)(hi>>24),(uint8_t)(hi>>16),(uint8_t)(hi>>8),(uint8_t)hi };
    ipp_add_raw(p, IPP_TAG_RANGE, name, v, 8);
}
// dateTime 语法（0x31，RFC 8011 固定 11 字节）
static void ipp_add_datetime(ipp_pkt_t *p, const char *name)
{
    uint8_t v[11] = { 0x07, 0xEA, 1, 1, 0, 0, 0, 0, 'Z', 0, 0 }; // 2026-01-01 00:00:00.0Z
    ipp_add_raw(p, IPP_TAG_DATETIME, name, v, 11);
}

// 取「该连接实际落到的本机 IP」：AP 侧客户端 -> 192.168.4.1，LAN 侧 -> 192.168.0.x。
// 关键：绝不能用全局 STA 状态去猜。设备 AP+STA 同时在线且 STA 已联网时，若把所有
// printer-uri / job-uri / printer-more-info 都填成 STA 的 192.168.0.100，直连热点的
// 手机(192.168.4.x)会拿到一个本网段不可达的地址，Mopria/WPS 随后握手失败，
// 表现为「不支持IPP协议」或「打印机连接异常」。getsockname 返回的是本地 bind 地址，
// 正是客户端本次连接的那个网卡 IP，最可靠。
static void conn_local_ip(int cli, char *out, size_t cap)
{
    const char *ap = wifi_manager_get_ap_ip();
    const char *st = wifi_manager_get_sta_ip();
    if (!ap || !ap[0] || strcmp(ap, "0.0.0.0") == 0) ap = "192.168.4.1";

    // 1) 首选：getsockname 直接给出「本连接落到的本机网卡 IP」
    struct sockaddr_in la; socklen_t ll = sizeof(la);
    if (getsockname(cli, (struct sockaddr *)&la, &ll) == 0 &&
        la.sin_family == AF_INET && la.sin_addr.s_addr != htonl(INADDR_ANY) &&
        la.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
        inet_ntop(AF_INET, &la.sin_addr, out, cap);
        return;
    }
    // 2) 兜底：部分 LWIP 版本对 INADDR_ANY 监听 socket 的 getsockname 仍回 0.0.0.0，
    //    此时按「客户端来源子网」判断应回 AP IP 还是 STA/LAN IP，避免 AP 侧手机
    //    拿到 192.168.0.x 这种本网段不可达的地址。
    struct sockaddr_in pa; socklen_t pl = sizeof(pa);
    if (getpeername(cli, (struct sockaddr *)&pa, &pl) == 0 && pa.sin_family == AF_INET) {
        bool from_ap = (((pa.sin_addr.s_addr ^ inet_addr(ap)) & 0x00FFFFFFu) == 0);
        const char *pick = from_ap ? ap : ((st && st[0]) ? st : ap);
        snprintf(out, cap, "%.15s", pick);
        return;
    }
    snprintf(out, cap, "%.15s", (st && st[0]) ? st : ap);
}

// ==== ESP32Print V1.1：扩展纸型/分辨率能力声明开关 ====
// 默认 0：能力应答与 V1.0 完全一致（只声明 A4 / 300dpi），Mopria/WPS 已验收
// 路径不受任何影响。置 1 后额外声明 Letter/Legal/A5 与 600dpi，客户端才可能
// 在打印对话框里选到别的规格，从而触发 V1.1 的打印范围自适应。
// 运行时通过 /paper?mode=0|1 切换，无需重烧固件；切换后客户端需重新查询能力。
static volatile int s_media_ext = 0;
void ipp_server_set_media_ext(int on) { s_media_ext = on ? 1 : 0; }
int  ipp_server_get_media_ext(void)   { return s_media_ext; }

// ==== ESP32Print V1.2：A4 锁定（默认开）====
// 背景：WPS 自动发现的「无线 ESP32print 打印机」条目在收到桥唯一且明确的
// A4 能力声明后，仍在 PWG 页头写 Letter（612x792pt / 2550x3300@300dpi）。
// 客户端把 A4 源页缩到约 82%~87% 塞进 Letter 页，桥忠实转成 &l2A，打在
// 纸盒里的 A4 纸上就出现左右不对称留白与底部大空白（比例缩放失衡）。
// 由于这套客户端栈在 Get-Printer-Attributes 时只轮询状态字段、根本不请求
// 纸张能力，补声明未必能改变它，故增加桥侧硬兜底：
//   锁定开（默认 1）：非 A4 输入一律按 A4(595x842pt) 几何输出 &l26A，
//                     打印范围、走纸长度都按 A4 算；A4 输入逐字节不变。
//   锁定关（lock=0）：恢复 V1.1 的「按客户端页头规格自适应」语义，供
//                     换 Letter/A5 纸、或跑 V1.0/V1.1 逐字节回归时使用。
// 运行时 /paper?lock=0|1 切换；默认值为编译期常量，重启后仍保持。
static volatile int s_media_lock = 1;
void ipp_server_set_media_lock(int on) { s_media_lock = on ? 1 : 0; }
int  ipp_server_get_media_lock(void)  { return s_media_lock; }

// 构造打印机属性应答（更贴近 Mopria/AirPrint 期望，但只声明我们真正转发的格式）
static int build_printer_attrs(ipp_pkt_t *p, uint32_t reqid, const char *ip)
{
    ipp_u16(p, p->ver ? p->ver : 0x0101);   // 回显请求 IPP 版本（Mopria=2.0）
    ipp_u16(p, 0x0000);            // status successful-ok
    ipp_u32(p, reqid);

    ipp_u8(p, IPP_TAG_OPERATION);
    ipp_add_str(p, IPP_TAG_CHARSET, "attributes-charset", "utf-8");
    ipp_add_str(p, IPP_TAG_NATLANG, "attributes-natural-language", "en");

    ipp_u8(p, IPP_TAG_PRINTER);
    char puri[64];
    snprintf(puri, sizeof(puri), "ipp://%s:631/ipp/print", ip ? ip : "0.0.0.0");
    ipp_add_str(p, IPP_TAG_URI, "printer-uri-supported", puri);

    ipp_add_str(p, IPP_TAG_KEYWORD, "uri-authentication-supported", "none");
    ipp_add_str(p, IPP_TAG_KEYWORD, "uri-security-supported", "none");
    // printer-name 语法为 name(127)，必须用 0x42 nameWithoutLanguage；
    // 旧代码用 0x44 keyword，严格客户端按 name 语法校验会判属性非法。
    // printer-name 与 mDNS 实例名同源，随身份模式（/prnid）切换；
    // HP Print Service 按 make-and-model/1284 ID 匹配型号库，HP 模式下宣称 DJ2130，
    // 客户端走标准 IPP+PWG Raster 路径（桥转 PCL3GUI），无需 HP 网络驱动。
    ipp_add_str(p, IPP_TAG_NAME, "printer-name",
                printer_discovery_printer_name_str());
    ipp_add_str(p, IPP_TAG_TEXT, "printer-make-and-model",
                printer_discovery_make_model_str());
    ipp_add_str(p, IPP_TAG_TEXT, "printer-info", "ESP32 USB Print Bridge");
    ipp_add_str(p, IPP_TAG_TEXT, "printer-location", "Local USB");

    char moreinfo[64];
    snprintf(moreinfo, sizeof(moreinfo), "http://%s/", ip ? ip : "esp32-printer.local");
    ipp_add_str(p, IPP_TAG_URI, "printer-more-info", moreinfo);

    ipp_add_int(p, IPP_TAG_INT, "printer-up-time",
                (uint32_t)(xTaskGetTickCount() / configTICK_RATE_HZ));

    bool connected = usb_printer_is_connected();
    bool issue = usb_printer_has_issue();
    int pstate = connected ? (issue ? 5 : 3) : 5;   // 3=idle 4=processing 5=stopped
    ipp_add_int(p, IPP_TAG_ENUM, "printer-state", (uint32_t)pstate);
    ipp_add_str(p, IPP_TAG_KEYWORD, "printer-state-reasons",
                connected ? (issue ? "media-needed" : "none") : "offline");
    ipp_add_bool(p, "printer-is-accepting-jobs", connected ? 1 : 0);
    ipp_add_int(p, IPP_TAG_INT, "queued-job-count", 0);

    ipp_add_str(p, IPP_TAG_KEYWORD, "ipp-versions-supported", "1.1");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "2.0");

    // operations-supported
    ipp_attr_begin(p, IPP_TAG_ENUM, "operations-supported");
    ipp_val_int(p, IPP_OP_PRINT_JOB);
    ipp_attr_begin(p, IPP_TAG_ENUM, NULL); ipp_val_int(p, IPP_OP_VALIDATE_JOB);
    ipp_attr_begin(p, IPP_TAG_ENUM, NULL); ipp_val_int(p, IPP_OP_CREATE_JOB);
    ipp_attr_begin(p, IPP_TAG_ENUM, NULL); ipp_val_int(p, IPP_OP_SEND_DOCUMENT);
    ipp_attr_begin(p, IPP_TAG_ENUM, NULL); ipp_val_int(p, IPP_OP_CANCEL_JOB);
    ipp_attr_begin(p, IPP_TAG_ENUM, NULL); ipp_val_int(p, IPP_OP_GET_JOB_ATTRS);
    ipp_attr_begin(p, IPP_TAG_ENUM, NULL); ipp_val_int(p, IPP_OP_GET_JOBS);
    ipp_attr_begin(p, IPP_TAG_ENUM, NULL); ipp_val_int(p, IPP_OP_GET_PRINTER_ATTRS);

    ipp_add_str(p, IPP_TAG_CHARSET, "charset-configured", "utf-8");
    ipp_add_str(p, IPP_TAG_CHARSET, "charset-supported", "utf-8");
    ipp_add_str(p, IPP_TAG_NATLANG, "natural-language-configured", "en");
    ipp_add_str(p, IPP_TAG_NATLANG, "generated-natural-language-supported", "en");

    // 【方向调整 2026-11-05：接入 Android 系统打印服务 / Mopria Print Service】
    // 这类插件是 driverless：靠 mDNS 发现 + IPP Get-Printer-Attributes 协商能力，
    // 在手机端把任意文档渲染成标准光栅后提交。DJ2130 是 USB host-based 机型，
    // HP 没有为它提供无线/网络驱动，HP Print Service Plugin 的型号库匹配不到 DJ2130，
    // 该路径不可行；可行路径是让插件走 PWG Raster —— 桥已实现
    // image/pwg-raster / image/urf → PCL3GUI 转换（hpcups 权威序列），
    // 手机端渲染、桥端转换，不需要安装任何 HP 驱动。
    //
    // 【为什么必须收敛声明】旧版同时宣称 pdf/jpeg/vnd.hp-PCL/octet-stream/pwg/urf
    // 共 6 种格式，但桥只能转换 PWG 与 URF：PDF/JPEG 收到即安全丢弃，其余按裸字节
    // 透传给只认 PCL3GUI 的 DJ2130。客户端（WPS 等）优先挑 application/pdf，或按
    // default 选 application/octet-stream 时，IPP 层仍返回 job-state=9 completed，
    // 于是界面「连接正常、能退出」但物理无输出 —— 正是本次要修的症状。
    // 收敛后只保留桥真能出纸的格式，并把 default 指向 PWG Raster，强制客户端走
    // 转换链路；application/octet-stream 仅作 RFC 兼容兜底且排最后，不作 default。
    // 注意：必须与 printer_discovery.c 的 TXT pdl= 完全一致，否则插件按 TXT 挑到
    // IPP 未声明的格式会判「不支持 IPP」。
    ipp_add_mime(p, "document-format-default", "image/pwg-raster");
    ipp_add_mime(p, "document-format-supported", "image/pwg-raster");
    ipp_add_more_mime(p, "image/urf");
    ipp_add_more_mime(p, "application/octet-stream");

    // 【彩色能力如实降级】桥的输出链路是 1bit 黑白光栅，故仍声明单色。
    // 注意：这并不能保证插件一定提交 black_1 —— 实测 Mopria 在单色模式下
    // 提交的仍是 8bpp sGray（见 DS_PWG 头判据），因此转换器必须支持 8/24bpp
    // 抖动，不能靠「声明单色」来回避。声明 color 只会让数据量翻 3 倍而输出
    // 仍是黑白，反而降低 MCU 处理余量。
    ipp_add_bool(p, "color-supported", 0);
    // 语法修正：sides-supported 是 1setOf keyword（旧用 enum 会被当成 4 字节
    // 整数、按 keyword 读出 NUL 串）；multiple-document-jobs-supported 是
    // boolean；copies-supported 是 rangeOfInteger（8 字节），旧写 4 字节整数
    // 会让严格解析器从此处开始错位、后续属性全部报废。
    ipp_add_str(p, IPP_TAG_KEYWORD, "sides-supported", "one-sided");
    ipp_add_bool(p, "multiple-document-jobs-supported", 0);
    ipp_add_range(p, "copies-supported", 1, 1);
    ipp_add_int(p, IPP_TAG_ENUM, "orientation-requested-default", 3);   // portrait
    ipp_add_int(p, IPP_TAG_ENUM, "orientation-requested-supported", 3);
    ipp_add_str(p, IPP_TAG_KEYWORD, "media-default", "iso_a4_210x297mm");
    ipp_add_str(p, IPP_TAG_KEYWORD, "media-supported", "iso_a4_210x297mm");
    // V1.1 扩展声明（默认关闭）：1setOf keyword 的附加取值 name-length=0。
    if (s_media_ext) {
        ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "na_letter_8.5x11in");
        ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "na_legal_8.5x14in");
        ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "iso_a5_148x210mm");
    }

    // 【纸型尺寸显式化 2026-11-05】此前只给了 media-default/supported 两个 keyword，
    // 完全没有 media-col / media-size 集合。Mopria/WPS 在 Get-Printer-Attributes
    // 里拿不到可打印尺寸，只能按自身区域默认（实测回退成 Letter 612x792pt /
    // 2550x3300），与用户装的 A4 纸不符；手机端即便在 UI 选了 A4，若协商阶段
    // 没有权威尺寸也会沿用缓存的 Letter 光栅。IPP Everywhere 规定驱动less 客户端
    // 依据 media-size-supported(1setOf collection) 计算光栅宽高，此处按 PWG 单位
    // 1/100 mm 给出唯一的 A4：21000 x 29700（= 210x297mm ≈ 595x842pt）。
    // 保持 media-supported 只有 A4，不补 Letter，避免诱导客户端继续按 Letter 渲染。
    ipp_add_str(p, IPP_TAG_KEYWORD, "media-col-supported", "media-size");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "media-source");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "media-type");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "media-left-margin");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "media-right-margin");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "media-top-margin");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "media-bottom-margin");
    ipp_add_coll_int2(p, "media-size-supported", "x-dimension", 21000, "y-dimension", 29700);
    // V1.1：1setOf collection 的附加取值同样是 begCollection(name-length=0)，
    // 每个集合仍严格按 RFC 8010 §3.1.6/§3.1.7 逐成员编码（vlen=0，无成员计数）。
    if (s_media_ext) {
        ipp_add_coll_int2(p, NULL, "x-dimension", 21590, "y-dimension", 27940); // Letter
        ipp_add_coll_int2(p, NULL, "x-dimension", 21590, "y-dimension", 35560); // Legal
        ipp_add_coll_int2(p, NULL, "x-dimension", 14800, "y-dimension", 21000); // A5
    }
    // V1.2：补默认 media-col 集合。此前只有「支持哪些尺寸」没有「默认用哪一页」，
    // 自动发现类客户端在添加打印机阶段拿不到默认纸型就回退 Letter 并缓存。
    // 无论 media_ext 开关如何，默认集合恒为 A4（与 media-default 一致）。
    ipp_add_mediacol_default(p, 21000, 29700);
    ipp_add_int(p, IPP_TAG_INT, "media-left-margin-supported", 0);
    ipp_add_int(p, IPP_TAG_INT, "media-right-margin-supported", 0);
    ipp_add_int(p, IPP_TAG_INT, "media-top-margin-supported", 0);
    ipp_add_int(p, IPP_TAG_INT, "media-bottom-margin-supported", 0);
    ipp_add_str(p, IPP_TAG_KEYWORD, "print-scaling-default", "auto-fit");
    ipp_add_str(p, IPP_TAG_KEYWORD, "print-scaling-supported", "auto");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "auto-fit");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "fill");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "fit");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "none");

    ipp_add_resolution(p, "printer-resolution-default", 300);
    ipp_add_resolution(p, "printer-resolution-supported", 300);
    if (s_media_ext) ipp_add_resolution(p, NULL, 600);   // V1.1 附加取值

    // IPP Everywhere / Mopria 协商 PWG Raster 时会读这组属性，用来决定光栅的
    // 位深、色彩与分辨率。桥输出为 1bit 黑白 / 300dpi / 单面，如实声明可避免
    // 插件提交 600dpi 光栅。位深同时声明 black_1 与 sgray_8：实测 Mopria 单色
    // 模式仍提交 8bpp sGray，转换器现已支持 1/8/24bpp → 1bit Bayer 抖动，
    // 声明与实际能力对齐。与 color-supported=0、print-color-mode=monochrome 一致。
    ipp_add_str(p, IPP_TAG_KEYWORD, "pwg-raster-document-type-supported", "black_1");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "sgray_8");
    ipp_add_str(p, IPP_TAG_KEYWORD, "pwg-raster-document-sheet-back", "normal");
    ipp_add_resolution(p, "pwg-raster-document-resolution-supported", 300);
    if (s_media_ext) ipp_add_resolution(p, NULL, 600);   // V1.1 附加取值

    ipp_add_str(p, IPP_TAG_KEYWORD, "compression-supported", "none");
    ipp_add_str(p, IPP_TAG_KEYWORD, "pdl-override-supported", "attempted");

    // ---- IPP Everywhere / Mopria 常查的补充属性 ----
    // HP Print Service / Mopria / WPS 在能力协商阶段会逐项查询；缺失时往往走
    // 「保守/未知设备」分支，加大「打印机连接异常」概率。补齐后能力描述自洽。
    // 注意：均为只读能力声明，不承诺实际渲染（见文件头限制说明）。
    // 【身份模式化】printer-device-id 随 /prnid 切换：通用模式保持 IPP Everywhere
    // 身份（WPS/Mopria 已验证）；HP 模式宣称 MFG:HP/MDL:DeskJet 2130 series，
    // 供 HP Print Service 型号库匹配。CMD 如实写 PCL3GUI（桥的下游真实语言）。
    ipp_add_str(p, IPP_TAG_TEXT, "printer-device-id",
                printer_discovery_device_id_str());
    ipp_add_str(p, IPP_TAG_URI, "printer-uuid",
                "urn:uuid:8d4a1c2b-0000-1000-8000-0020ff66aa77");
    ipp_add_datetime(p, "printer-current-time");
    ipp_add_str(p, IPP_TAG_KEYWORD, "printer-mandatory-job-attributes", "document-format");
    ipp_add_str(p, IPP_TAG_KEYWORD, "job-creation-attributes-supported", "document-format");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "copies");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "job-name");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "media");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "media-col");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "print-scaling");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "print-quality");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "print-color-mode");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "printer-resolution");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "orientation-requested");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "sides");
    ipp_add_str(p, IPP_TAG_KEYWORD, "document-format-varying-attributes", "document-format");
    // 只声明 monochrome：桥的输出是 1bit 黑白光栅，声明 color 会诱导插件提交
    // 24bpp srgb_8（虽可抖动，但数据量 3 倍且输出仍是黑白），无实际收益。
    ipp_add_str(p, IPP_TAG_KEYWORD, "print-color-mode-supported", "monochrome");
    ipp_add_int(p, IPP_TAG_ENUM, "print-quality-supported", 3);       // normal
    ipp_attr_begin(p, IPP_TAG_ENUM, NULL); ipp_val_int(p, 4);          // draft
    ipp_attr_begin(p, IPP_TAG_ENUM, NULL); ipp_val_int(p, 5);          // best
    ipp_add_str(p, IPP_TAG_URI, "printer-supply-info-uri", moreinfo);
    ipp_add_str(p, IPP_TAG_KEYWORD, "which-jobs-supported", "completed");
    ipp_attr_begin(p, IPP_TAG_KEYWORD, NULL); ipp_val_str(p, "not-completed");
    ipp_add_str(p, IPP_TAG_KEYWORD, "reference-uri-schemes-supported", "ipp");

    ipp_u8(p, IPP_TAG_END);
    if (p->len >= p->cap) ESP_LOGW(TAG, "IPP 属性应答接近/超过缓冲上限，可能被截断");
    return p->len;
}

// 构造作业状态应答
static int build_job_attrs(ipp_pkt_t *p, uint32_t reqid, uint32_t job_id, const char *ip)
{
    ipp_u16(p, p->ver ? p->ver : 0x0101);   // 回显请求 IPP 版本
    ipp_u16(p, 0x0000);
    ipp_u32(p, reqid);

    ipp_u8(p, IPP_TAG_OPERATION);
    ipp_add_str(p, IPP_TAG_CHARSET, "attributes-charset", "utf-8");
    ipp_add_str(p, IPP_TAG_NATLANG, "attributes-natural-language", "en");

    ipp_u8(p, IPP_TAG_JOB);
    char juri[96];
    snprintf(juri, sizeof(juri), "ipp://%s:631/ipp/print/jobs/%" PRIu32, ip ? ip : "0.0.0.0", job_id);
    ipp_add_str(p, IPP_TAG_URI, "job-uri", juri);
    ipp_add_int(p, IPP_TAG_INT, "job-id", job_id);
    // RFC 8011 §5.3.7 / PWG IPP Guide：3=pending 5=processing 9=completed。
    // 旧代码把 3 误当成 completed（注释也写错）。Android/WPS/Mopria 提交作业后
    // 会轮询 Get-Job-Attributes，永远拿到 pending → 界面一直停在「打印机打印」转圈。
    // 本固件是透传桥，文档已送入 USB 队列即视为完成，返回 completed 语义正确。
    ipp_add_int(p, IPP_TAG_ENUM, "job-state", 9);
    ipp_add_str(p, IPP_TAG_KEYWORD, "job-state-reasons", "completed-successfully");
    ipp_add_str(p, IPP_TAG_NAME, "job-name", "ESP32-Print");
    char puri[96];
    snprintf(puri, sizeof(puri), "ipp://%s:631/ipp/print", ip ? ip : "0.0.0.0");
    ipp_add_str(p, IPP_TAG_URI, "job-printer-uri", puri);
    ipp_add_str(p, IPP_TAG_NAME, "job-originating-user-name", "client");
    ipp_add_int(p, IPP_TAG_INT, "job-impressions-completed", 1);
    ipp_add_int(p, IPP_TAG_INT, "job-media-sheets-completed", 1);
    ipp_u8(p, IPP_TAG_END);
    return p->len;
}

// Get-Jobs：本机不持久化作业，返回空作业集（仅操作属性段）
static int build_jobs(ipp_pkt_t *p, uint32_t reqid)
{
    ipp_u16(p, p->ver ? p->ver : 0x0101);   // 回显请求 IPP 版本
    ipp_u16(p, 0x0000);
    ipp_u32(p, reqid);
    ipp_u8(p, IPP_TAG_OPERATION);
    ipp_add_str(p, IPP_TAG_CHARSET, "attributes-charset", "utf-8");
    ipp_add_str(p, IPP_TAG_NATLANG, "attributes-natural-language", "en");
    ipp_u8(p, IPP_TAG_END);
    return p->len;
}

// 最小成功应答（Validate-Job / Cancel-Job / 未知操作）
static int build_ok(ipp_pkt_t *p, uint32_t reqid)
{
    ipp_u16(p, p->ver ? p->ver : 0x0101);   // 回显请求 IPP 版本
    ipp_u16(p, 0x0000);
    ipp_u32(p, reqid);
    ipp_u8(p, IPP_TAG_OPERATION);
    ipp_add_str(p, IPP_TAG_CHARSET, "attributes-charset", "utf-8");
    ipp_add_str(p, IPP_TAG_NATLANG, "attributes-natural-language", "en");
    ipp_u8(p, IPP_TAG_END);
    return p->len;
}

// 构造 Create-Job 应答（Windows 两阶段打印的第一步）
static int build_create_job_response(ipp_pkt_t *p, uint32_t reqid, uint32_t job_id, const char *ip)
{
    ipp_u16(p, p->ver ? p->ver : 0x0101);   // 回显请求 IPP 版本
    ipp_u16(p, 0x0000);
    ipp_u32(p, reqid);
    ipp_u8(p, IPP_TAG_OPERATION);
    ipp_add_str(p, IPP_TAG_CHARSET, "attributes-charset", "utf-8");
    ipp_add_str(p, IPP_TAG_NATLANG, "attributes-natural-language", "en");
    ipp_u8(p, IPP_TAG_JOB);
    char juri[96];
    snprintf(juri, sizeof(juri), "ipp://%s:631/ipp/print/jobs/%" PRIu32, ip ? ip : "0.0.0.0", job_id);
    ipp_add_str(p, IPP_TAG_URI, "job-uri", juri);
    ipp_add_int(p, IPP_TAG_INT, "job-id", job_id);
    // Create-Job 只是建作业、文档还没到，按 RFC 8011 应为 3=pending。
    // 旧注释误写「3=completed」；作业完成状态由 Send-Document / Get-Job-Attributes
    // 的 build_job_attrs() 返回 9=completed。
    ipp_add_int(p, IPP_TAG_ENUM, "job-state", 3);
    ipp_add_str(p, IPP_TAG_KEYWORD, "job-state-reasons", "none");
    ipp_add_str(p, IPP_TAG_NAME, "job-name", "ESP32-Print");
    ipp_u8(p, IPP_TAG_END);
    return p->len;
}

// ---- 非 POST 的 HTTP 端点探测应答 ----
// WPS(Android) / HP 打印服务 / Mopria 在正式发 IPP POST 之前，常先用
// GET /、OPTIONS /、HEAD /ipp/print、GET /ipp/print 确认 631 上确实跑着 IPP 服务。
// 旧实现要么识别不到 OPTIONS，要么因「无请求体」一直等 recv 直到超时直接关闭，
// 客户端拿不到任何 HTTP 响应，于是报「不支持IPP协议」/「打印机连接异常」。
// 这里对这些探测一律立即返回合法 HTTP 响应；GET 到 IPP 路径时按 CUPS 习惯
// 直接回一份 Get-Printer-Attributes 应答体（application/ipp），HEAD 只回头部。
// 【发送健壮性 2026-11-05】Get-Printer-Attributes 应答约 2.7KB；打印机上线后
// 内部 RAM / lwIP pbuf 紧张时，一次性 send() 会阻塞在 TCP_SND_BUF 上，而
// SO_SNDTIMEO 默认 0（无限等待）→ IPP 工作线程永久占死。6 个线程卡满后，
// 新连接连 91B 响应头都拿不到，手机端即报「打印机连接异常」。
// 现场实测：小应答（72B）0.01s 完整返回并 FIN；2741B 应答只发 91B 头、
// body 0B、12s 无 FIN；连续几次后 IPP 完全无响应。
// 对策：设置发送超时 + 非阻塞小分块 + 有限重试，保证线程一定会释放；
// 分块也降低单次 pbuf 申请量，在内存紧张时更容易把整份应答发完。
#define IPP_SND_TIMEOUT_S   3
#define IPP_SND_CHUNK       1024
#define IPP_SND_MAX_RETRY   30

static int send_all(int cli, const char *buf, int len)
{
    int off = 0, retry = 0;
    while (off < len) {
        int want = len - off;
        if (want > IPP_SND_CHUNK) want = IPP_SND_CHUNK;
        int r = send(cli, buf + off, want, MSG_DONTWAIT);
        if (r > 0) { off += r; retry = 0; continue; }
        if (r == 0) break;
        int e = errno;
        if ((e == EAGAIN || e == EWOULDBLOCK || e == ENOMEM) && retry < IPP_SND_MAX_RETRY) {
            retry++;
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        ESP_LOGW(TAG, "[发送] send 失败 off=%d/%d errno=%d，放弃剩余数据", off, len, e);
        break;
    }
    return off;
}

static void handle_http_probe(int cli, const char *method, const char *path,
                              const char *local_ip)
{
    static const char *server = "ESP32-IPP/1.0";
    char hdr[256];

    if (strcmp(method, "OPTIONS") == 0) {
        int hl = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nServer: %s\r\n"
            "Allow: GET, HEAD, POST, OPTIONS\r\n"
            "Content-Length: 0\r\nConnection: close\r\n\r\n", server);
        send_all(cli, hdr, hl);
        return;
    }

    bool head_only = (strcmp(method, "HEAD") == 0);

    // GET / 或 /index*：给人工/浏览器一个可读的状态页，便于排查 631 是否存活。
    if (strcmp(method, "GET") == 0 &&
        (path[0] == '\0' || strcmp(path, "/") == 0 || stristr(path, "index") != NULL)) {
        static const char *html =
            "<!doctype html><html><head><meta charset=\"utf-8\">"
            "<title>ESP32 Print Bridge</title></head><body>"
            "<h1>ESP32-S3 Wireless Print Bridge</h1>"
            "<p>IPP endpoint: ipp://";
        char body[512];
        int bl = snprintf(body, sizeof(body),
            "%s%s:631/ipp/print</p><p>HP DeskJet 2130 over USB Host</p></body></html>",
            html, local_ip ? local_ip : "0.0.0.0");
        int hl = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nServer: %s\r\n"
            "Content-Type: text/html; charset=utf-8\r\n"
            "Content-Length: %d\r\nConnection: close\r\n\r\n", server, bl);
        send_all(cli, hdr, hl);
        if (!head_only) send_all(cli, body, bl);
        return;
    }

    // 其余路径（/ipp/print、/printer、/ 之外的任何路径）一律返回 IPP 属性应答。
    // 4096：补齐 driverless 格式与 Mopria 补充属性后应答约 2.1KB，
    // 旧的 2048 会被 ipp_u8 静默截断，导致响应缺少 end-of-attributes 标签。
    uint8_t *resp = malloc(4096);
    if (!resp) {
        static const char *err =
            "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        send_all(cli, err, (int)strlen(err));
        return;
    }
    ipp_pkt_t rp = { resp, 0, 4096, 0x0101 };   // 探测应答固定 IPP/1.1
    int rl = build_printer_attrs(&rp, 1, local_ip);
    int hl = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nServer: %s\r\n"
        "Content-Type: application/ipp\r\n"
        "Content-Length: %d\r\nConnection: close\r\n\r\n", server, rl);
    send_all(cli, hdr, hl);
    if (!head_only) send_all(cli, (const char *)resp, rl);
    free(resp);
}

// ---- 连接读取器：先耗尽首包残留，再从 socket 读 ----
typedef struct {
    int cli;
    const uint8_t *init;
    int init_len;
    int init_pos;
} conn_reader_t;

static int crecv(conn_reader_t *c, uint8_t *buf, int want)
{
    int total = 0;
    while (total < want && c->init_pos < c->init_len) {
        buf[total++] = c->init[c->init_pos++];
    }
    if (total < want) {
        // 单次 recv 超时由 SO_RCVTIMEO 控制（handle_client 已设置 30s），
        // 超时返回 -1，让调用方跳出循环，避免异常客户端永久占用任务。
        int r = recv(c->cli, (char *)buf + total, want - total, 0);
        if (r > 0) total += r;
        else if (r == 0) return total;      // 对端关闭
        else return -1;                     // 超时/错误
    }
    return total;
}

static bool sock_readable(int cli, int timeout_ms)
{
    fd_set fds; FD_ZERO(&fds); FD_SET(cli, &fds);
    struct timeval tv = { .tv_sec = timeout_ms / 1000, .tv_usec = (timeout_ms % 1000) * 1000 };
    return select(cli + 1, &fds, NULL, NULL, &tv) > 0;
}

// ==================== IPP 作业诊断（定位「不出纸」） ====================
// 手机/WPS 到底提交了什么格式（PDF / PWG Raster / URF / JPEG / PCL / 裸字节），
// 只有真正收到作业才能确定。这里记录每次作业的 document-format、前 16 字节
// magic、末尾 8 字节和送入打印桥的总字节数，通过 /status 持久暴露，
// 避免依赖「刚好在打印那一刻抓串口」的时序。DJ2130 是主机驱动型打印机，
// 只认 PCL3GUI/PCL3 字节流；若客户端发 PDF/光栅，数据虽被送到 USB 也不会出纸。
typedef struct {
    uint16_t op;
    char     fmt[64];
    uint8_t  head[16];
    int      head_len;
    uint8_t  tail[8];
    int      tail_len;
    int      total;
    int      fed;      // 已喂入的文档数据块数：0 表示本次请求并非文档作业
} job_diag_t;

static char s_last_job[1024] = "{}";
static portMUX_TYPE s_last_job_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_job_seq = 0;

// ---- 作业链路诊断（不依赖串口）----
// 现场「通信中断」时串口往往来不及抓，而打开串口又会经 DTR/RTS 触发 ESP32 复位、
// 把 RAM 里的作业证据清空。这里把接收方式、PWG 头字段、转换行数、入队/丢弃原因
// 累加成一段文本，随 ipp_last_job 一起从 /status 输出：一次打印后读 /status 即可
// 离线定位，无需用户在打印瞬间守着串口。
static char s_job_extra[512];
static portMUX_TYPE s_job_extra_mux = portMUX_INITIALIZER_UNLOCKED;
static char s_job_http[96] = "http(?)";
static volatile bool s_via_proxy = false;

// 只允许 key=value; 形式的纯文本，避免破坏外层 JSON 字符串
static void job_extra(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    taskENTER_CRITICAL(&s_job_extra_mux);
    size_t n = strlen(s_job_extra);
    if (n + 1 < sizeof(s_job_extra))
        vsnprintf(s_job_extra + n, sizeof(s_job_extra) - n, fmt, ap);
    taskEXIT_CRITICAL(&s_job_extra_mux);
    va_end(ap);
}

// 最近一次作业原文（最多 64KB），供 /lastjob 下载到 PC 侧分析。
// 只靠 head/tail magic 无法判断 PDF 内部是「整页位图」还是「文字+嵌入字体」，
// 而这直接决定后续能否在 MCU 上做格式转换，所以必须能取回全文。
// IPP 任务写、httpd 任务读：作业开始时 ready=false，publish 时才置 true 作发布屏障。
// Mopria 单页 8bpp Letter 测试页约 147KB；Android WPS 实测 A4 300dpi 单页
// PWG 作业为 404978 B，160KB 只覆盖前 40%，后半段无法取证。提高到 512KB
// 并用 PSRAM 分配（与 OUT_CAPTURE_CAP 同策略），可完整抓下一页。
// 【2026-11-07】Mopria 把多页串在同一个 Print-Job 里：实测 2 页作业
// 715543 B，512KB 只抓到第 1 页 + 第 2 页页头，无法取证后续页。
// PSRAM 空闲约 7MB，提高到 2MB 可完整抓下常见多页作业。
// malloc 失败时 job_diag_feed 直接跳过捕获，不影响正常打印链路。
#define JOB_CAPTURE_CAP (2 * 1024 * 1024)
static uint8_t *s_job_doc = NULL;
static int s_job_doc_len = 0;
static volatile bool s_job_doc_ready = false;

const char *ipp_server_last_job_json(void) { return s_last_job; }

const uint8_t *ipp_server_last_job_doc(int *len)
{
    if (!s_job_doc_ready || !s_job_doc) { if (len) *len = 0; return NULL; }
    if (len) *len = s_job_doc_len;
    return s_job_doc;
}

// ===== 输出字节流捕获（供 /lastout 下载）=====
// /lastjob 抓的是「进桥的输入文档」（PWG Raster），只能证明手机发了什么，
// 无法证明桥是否正确生成了 PCL3GUI。这里抓取 ds_enq() 实际送进 print_bridge
// 的每一个字节 —— 即桥交给 USB 打印机的最终 PCL3GUI 命令流；同时让 9100 RAW
// 通道把 PC 端 HP 官方驱动的输出原样抓下来作为黄金参考。两者可在 PC 侧逐命令
// 对照，回答「WPS 的文档在桥上是否被正确转换」以及「与 HP 驱动输出差在哪」。
// 512KB 放 PSRAM：HP Windows 驱动一张测试页约 240KB，96KB 会被截断；PSRAM 8MB
// 完全够用，且不挤占内部 RAM。桥自身 A4 300dpi 1bpp RLE 整页约 38KB。
// 多页作业每页约 165KB PCL3GUI，4 页就会超 512KB；同步扩到 2MB 以便
// /lastout 能完整取回「桥实际送往打印机」的多页命令流做逐页核对。
#define OUT_CAPTURE_CAP (2 * 1024 * 1024)
static uint8_t *s_out_buf = NULL;
static int s_out_len = 0;
static volatile bool s_out_ready = false;
static const char *s_out_src = "none";

void ipp_server_out_begin(const char *src)
{
    if (!s_out_buf) {
        s_out_buf = heap_caps_malloc(OUT_CAPTURE_CAP, MALLOC_CAP_SPIRAM);
        if (!s_out_buf) s_out_buf = malloc(OUT_CAPTURE_CAP);
    }
    s_out_ready = false;
    s_out_len = 0;
    s_out_src = src ? src : "unknown";
}

void ipp_server_out_feed(const uint8_t *d, int n)
{
    if (!s_out_buf || !d || n <= 0) return;
    int left = OUT_CAPTURE_CAP - s_out_len;
    if (left <= 0) return;
    int take = (n < left) ? n : left;
    memcpy(s_out_buf + s_out_len, d, take);
    s_out_len += take;
}

void ipp_server_out_end(void) { s_out_ready = true; }

const uint8_t *ipp_server_last_out_doc(int *len, const char **src)
{
    if (!s_out_ready || !s_out_buf) {
        if (len) *len = 0;
        if (src) *src = "none";
        return NULL;
    }
    if (len) *len = s_out_len;
    if (src) *src = s_out_src;
    return s_out_buf;
}

static void job_diag_init(job_diag_t *d, uint16_t op)
{
    memset(d, 0, sizeof(*d));
    d->op = op;
    snprintf(d->fmt, sizeof(d->fmt), "%s", "(未声明)");
    taskENTER_CRITICAL(&s_job_extra_mux);
    s_job_extra[0] = 0;
    taskEXIT_CRITICAL(&s_job_extra_mux);
    // 记录本次请求是 631 直连还是经 80 反代、Content-Length/chunked/Expect，
    // 用于区分「Mopria 走哪条链路」与「通信中断发生在哪一段」。
    job_extra("%s;via=%s;", s_job_http, s_via_proxy ? "proxy80" : "direct631");
    // 注意：此处不能清空 s_job_doc / s_job_doc_ready。
    // handle_client 对未知 op 的 chunked 请求也会调用 decode_chunked()，
    // 若在这里重置，手机打印后紧跟的一次 Get-Job-Attributes 轮询就会把
    // 刚捕获的 PDF 原文抹掉。改为在第一次真正喂入文档数据时才开启新捕获。
}

// 按 IPP 属性结构提取 document-format（不能简单扫 0x03，属性值里也可能出现）
static void job_diag_set_fmt(job_diag_t *d, const uint8_t *buf, int len)
{
    static const char KEY[] = "document-format";
    int i = 8;
    while (i < len) {
        uint8_t tag = buf[i];
        if (tag < 0x10) { i++; if (tag == IPP_TAG_END) return; continue; }
        if (i + 3 > len) return;
        int namelen = (buf[i + 1] << 8) | buf[i + 2];
        int vi = i + 3 + namelen;
        if (vi + 2 > len) return;
        int vallen = (buf[vi] << 8) | buf[vi + 1];
        if (vi + 2 + vallen > len) return;
        if (namelen == (int)(sizeof(KEY) - 1) &&
            memcmp(buf + i + 3, KEY, namelen) == 0) {
            int n = (vallen < (int)sizeof(d->fmt) - 1) ? vallen : (int)sizeof(d->fmt) - 1;
            memcpy(d->fmt, buf + vi + 2, n);
            d->fmt[n] = 0;
            return;
        }
        i = vi + 2 + vallen;
    }
}

static void job_diag_feed(job_diag_t *d, const uint8_t *data, int len)
{
    if (!data || len <= 0) return;
    if (d->fed == 0) {
        // 确认这是真正的文档作业，才开启新一轮捕获
        if (!s_job_doc) {
            s_job_doc = heap_caps_malloc(JOB_CAPTURE_CAP, MALLOC_CAP_SPIRAM);
            if (!s_job_doc) s_job_doc = malloc(JOB_CAPTURE_CAP);
        }
        s_job_doc_len = 0;
        s_job_doc_ready = false;
    }
    d->fed++;
    if (s_job_doc && s_job_doc_len < JOB_CAPTURE_CAP) {
        int take = JOB_CAPTURE_CAP - s_job_doc_len;
        if (take > len) take = len;
        memcpy(s_job_doc + s_job_doc_len, data, take);
        s_job_doc_len += take;
    }
    if (d->head_len < 16) {
        int take = 16 - d->head_len;
        if (take > len) take = len;
        memcpy(d->head + d->head_len, data, take);
        d->head_len += take;
    }
    if (len >= 8) {
        memcpy(d->tail, data + len - 8, 8);
        d->tail_len = 8;
    } else if (d->tail_len < 8) {
        int room = 8 - d->tail_len;
        int take = (len < room) ? len : room;
        memcpy(d->tail + d->tail_len, data, take);
        d->tail_len += take;
    } else {
        int keep = 8 - len;
        memmove(d->tail, d->tail + len, keep);
        memcpy(d->tail + keep, data, len);
    }
    d->total += len;
}

static void hexstr(char *out, size_t cap, const uint8_t *v, int n)
{
    size_t o = 0;
    for (int i = 0; i < n && o + 3 < cap; i++) {
        int w = snprintf(out + o, cap - o, "%02X", v[i]);
        if (w < 0) break;
        o += (size_t)w;
    }
    if (o < cap) out[o] = 0;
}

static void job_diag_publish(job_diag_t *d)
{
    // 非文档类请求（能力查询、Get-Job-Attributes 轮询等）不覆盖上一次作业诊断，
    // 也不改变捕获状态，保证打印完成后随时能取回 /lastjob 原文。
    if (d->total <= 0) return;
    char hh[64] = {0}, th[32] = {0}, asc[20] = {0};
    hexstr(hh, sizeof(hh), d->head, d->head_len);
    hexstr(th, sizeof(th), d->tail, d->tail_len);
    for (int i = 0; i < d->head_len && i < 16; i++)
        asc[i] = (d->head[i] >= 0x20 && d->head[i] < 0x7F) ? (char)d->head[i] : '.';
    asc[d->head_len < 16 ? d->head_len : 16] = 0;

    uint32_t seq;
    taskENTER_CRITICAL(&s_last_job_mux);
    seq = ++s_job_seq;
    taskEXIT_CRITICAL(&s_last_job_mux);

    char tmp[1024];
    snprintf(tmp, sizeof(tmp),
        "{\"op\":%u,\"fmt\":\"%s\",\"bytes\":%d,\"captured\":%d,\"head\":\"%s\",\"head_ascii\":\"%s\","
        "\"tail\":\"%s\",\"seq\":%u,\"extra\":\"%s\"}",
        (unsigned)d->op, d->fmt, d->total, s_job_doc_len, hh, asc, th,
        (unsigned)seq, s_job_extra);
    size_t l = strlen(tmp) + 1;
    if (l > sizeof(s_last_job)) l = sizeof(s_last_job);
    taskENTER_CRITICAL(&s_last_job_mux);
    memcpy(s_last_job, tmp, l);
    taskEXIT_CRITICAL(&s_last_job_mux);
    s_job_doc_ready = true;
    ESP_LOGI(TAG, "[作业#%u] op=0x%04X fmt=%s bytes=%d captured=%d head=%s (%s) tail=%s | %s",
             (unsigned)seq, (unsigned)d->op, d->fmt, d->total, s_job_doc_len, hh, asc, th,
             s_job_extra);
}

// ==================== IPP 属性段解析 ====================
// 规则（与参考项目 WARMW00D/ESP32-S3-PrintServer 的 IppCodec.h 一致，已被真实
// Windows / Android Mopria 客户端验证）：
//   - tag < 0x10：分隔符标签。0x01=operation-attributes 0x02=job-attributes
//     0x03=end-of-attributes（文档从它之后开始）0x04=printer-attributes
//   - tag >= 0x10：属性标签，固定结构为
//         tag | nameLen(2) | name | valueLen(2) | value
//     其中 nameLen == 0 表示沿用上一个属性名（多值属性，如 document-format-supported）。
// 不能按 RFC 的 tag 位去判断“带名/带值”：实际客户端（如 Windows）在
// attributes-charset 等属性上使用的标签组合与教科书示例并不完全一致，
// 按位判断会导致解析错位、找不到 end-of-attributes，从而把客户端挂死。
static int find_doc_start(const uint8_t *buf, int len)
{
    int i = 8; // 跳过 8 字节 IPP 头部
    while (i < len) {
        uint8_t tag = buf[i];
        if (tag < 0x10) {
            i++;
            if (tag == IPP_TAG_END) return i;   // 文档起点
            continue;                          // 其他分隔符，跳过
        }
        // 属性标签：nameLen(2) + name + valueLen(2) + value
        if (i + 3 > len) break;
        int namelen = (buf[i + 1] << 8) | buf[i + 2];
        int vi = i + 3 + namelen;
        if (vi + 2 > len) break;
        int vallen = (buf[vi] << 8) | buf[vi + 1];
        i = vi + 2 + vallen;
        if (i > len) break;
    }
    return -1;
}

// ============ 文档接收器：PWG Raster → PCL3GUI 转换（best-effort） ============
// 让提交 image/pwg-raster 的客户端（Android Mopria / 系统打印服务）也能在 DJ2130 出纸，
// 而不是“声明了能力却字节透传导致不出纸”。旧实现只是把光栅原样发给 DJ2130，而 DJ2130
// 主机型打印机只认 PCL3GUI，不认裸光栅。
//
// 机制：在把文档喂给打印桥之前，先把 PWG Raster（PackBits 压缩的 1bpp 扫描行）解码为
// PCL3GUI 光栅命令（ESC*b#M + RLE 扫描行）。该序列与网页 /print 的图片打印通道完全一致
// （已在 DJ2130 验证可出图），因此桥上转换出的 PCL 也能出纸。
//
// 诚实限定（不夸大）：
//  - PWG：仅支持"双阶 1bit 黑白"（BitsPerPixel==1）。异常一律安全丢弃整个作业
//    （绝不向打印机灌非 PCL 数据），并打日志明确标注。
//  - URF：支持 UNIRAST 容器，1bpp 直接转换；8bpp(sGray)/24bpp(sRGB) 经 4x4 Bayer
//    有序抖动转 1bit 黑白（色彩信息不保真，属如实降级）。异常安全丢弃。
//  - PDF/JPEG：MCU 无法渲染，虽因 driverless 校验要求仍对外声明，
//    但收到后一律安全丢弃并打日志，绝不透传非 PCL 字节。
#define DS_PASS 0   // 原样透传（PCL/octet-stream 等）
#define DS_PWG  1   // PWG Raster 桥上转换为 PCL3GUI
#define DS_DROP 2   // 已判定无法转换：后续字节全部丢弃，绝不灌入打印机
#define DS_URF  3   // URF (UNIRAST 容器) 桥上解码并转换为 PCL3GUI

// URF 解析阶段
#define U_HDR   0   // 累积 12 字节文件头（magic+页数）
#define U_PHDR  1   // 累积 32 字节页头
#define U_ROWS  2   // 行数据（字节状态机）
#define U_DONE  3   // 全部页完成，剩余字节丢弃
// URF 行内字节状态
#define US_REP  0   // 等待行重复计数字节
#define US_CMD  1   // 等待命令字节
#define US_PIX  2   // 重复像素：已取像素，按计数写入
#define US_LIT  3   // 字面量：逐像素拷贝
#define US_FILL 4   // 用下一像素填满行尾

typedef struct {
    int      mode;          // DS_PASS / DS_PWG / DS_DROP / DS_URF
    bool     committed;     // PWG/URF：首页头已解析且开始转换为 true
    uint8_t *hdr;  int hdr_len; int hdr_cap;   // 累积的 sync(4)+page header(1796)
    uint8_t *scan;         // 解出的单行扫描线缓冲（bpl 字节）
    uint8_t *rle;          // 单行 RLE 编码缓冲（<= 2*bpl）
    uint8_t *row;  int row_len; int row_cap;   // 当前压缩行缓冲
    uint32_t W, H, bpl, xdpi;
    int      rows_left;
    int      dpi;
    int      media;         // 0=A4(26) 1=Letter(2)
    bool     started;       // 已发出 PCL 头 + 起始光栅
    // ---- URF (UNIRAST) 流式解码状态 ----
    int      uphase;        // U_HDR / U_PHDR / U_ROWS / U_DONE
    uint8_t  uacc[32];      // 头部累积（文件头 12B / 页头 32B）
    int      uacc_len;
    uint32_t upages, upage_idx;
    uint32_t ubpp, ubppb;   // 每像素位数(1/8/24) / 每像素字节数
    uint32_t usrc_bpl;      // 解码后的源行字节数 = W * ubppb
    uint8_t *uline;  int uline_len;   // 当前解码中的源行
    int      urep_left;     // 当前行剩余重复份数
    int      urow;          // 本页已发出行数（供 Bayer 抖动取模）
    int      ustate;        // US_* 行内字节状态
    int      uop_pix, uop_lit;          // 当前操作剩余像素数
    uint8_t  upix[4]; int upix_n;      // 正在累积的像素字节
    // ---- PWG 源行位深（Mopria 实测提交 8bpp sGray，并非 black_1）----
    uint32_t pbpp;         // 源像素位数：1 / 8 / 24
    int      out_bpl;      // 送给 PCL 的 1bpp 位行字节数 = (W+7)/8
    int      prow;         // 本页已发出行数（Bayer 抖动取模用）
    // ---- PWG 5102.4 §4.4 行解码状态 ----
    // 与 TIFF PackBits 语义【相反】，且每行开头有 1 字节 repetition count。
    int      csz;          // 每个「颜色值」占的字节数：1bpp/8bpp=1，24bpp=3
    uint32_t rep_lines;    // 诊断：由 repetition count 展开的行数
    uint32_t rep_cmds;     // 诊断：解析过的行命令数
    // ---- 输出攒批 ----
    // HP 官方 hpcups 驱动用 PCL_BUFFER_SIZE 把光栅命令攒成大块再送 USB；
    // 旧实现每行拆成 2 次 ds_enq（ESC*b#W 前缀 + RLE 数据），一页 3507 行
    // 就是 7000 多次 5~11 字节的环形缓冲条目，每个条目各触发一次 USB bulk 写。
    // 实测 DJ2130 只印出前约 1690 行，与「小包洪水导致打印机侧缓冲/流控溢出」
    // 高度吻合。这里把输出合成 4KB 大块，PCL3GUI 字节流保持逐字节不变。
    uint8_t *obuf;         // 攒批缓冲（PSRAM 优先）
    int      obuf_len;
    int      batch_items;   // 原始 ds_enq 调用次数（诊断）
    int      batch_flushes; // 实际入队次数（诊断）
    int      enq_waits;     // 因缓冲满而背压等待的次数（诊断，0 为理想）
    // ---- 600dpi 输出几何（2026-11-06 A 方案）----
    // DJ2130 是 600dpi 原生光栅设备，HP hpcups 驱动送 600dpi 几何
    // (&u600D / *t600R / *r4891S，5633 行含 *bY 跳过)。桥旧版照搬输入
    // PWG 的 300dpi 声明并逐行发 3507 行，打印机按 600dpi 步进时只覆盖
    // 3507/600 = 5.84 英寸，恰好是 A4 的「上半页」——与用户目检的
    // 「上半页有黑条纹、下半页空白」完全吻合。现固定 600dpi 输出：
    // 水平每像素复制 xscale 份、垂直每源行发 yscale 次，并用
    // ESC*b{n}Y 跳过全白行、页尾补行，命令结构与 HP 驱动同构。
    int      src_dpi;
    int      xscale, yscale;
    uint8_t *wide;            // 水平放大后的 1bpp 位行
    int      wide_bpl;
    int      blank_pending;   // 累计待跳过的空白输出行数
    // ---- 多页 PWG Raster（Mopria 把 N 页串在同一个 Print-Job 里）----
    // 每页 = 1796B 页头 + 压缩行数据；首页额外带 4B "RaS2" 文件同步字，
    // 后续页页头直接以 "PwgRaster" 开头（2026-11-07 实机取证）。
    int      pages_done;      // 已完整转换的页数（/status 诊断）
    bool     hdr_mode;        // 页尾已发，正在等待/累积下一页页头
    uint8_t *nhdr;            // 下一页页头累积缓冲
    int      nhdr_len, nhdr_cap;
    bool     pwg_stopped;     // 已确认没有更多页：后续字节静默忽略
    // ---- V1.1 纸张规格自适应（按发来的页头规格决定打印范围）----
    // V1.0 只有 1x/2x 两档缩放、A4/Letter 两档纸型；150dpi 只铺半页、
    // 1200dpi 溢出，且不理会纸张尺寸。V1.1 用有理数缩放 + 纸面几何适配。
    int      x_num, x_den;    // 水平缩放 = 600/src_dpi 约分后的有理数
    int      y_num, y_den;    // 垂直缩放（同比例）
    int      y_acc;           // 分数缩放的 Bresenham 累加器（降采样抽取用）
    uint16_t *xmap;           // 输出像素 -> 源像素映射；0xFFFF = 纸面留白
    int      out_w;           // 实际输出光栅宽（像素），供 *r#S
    int      paper_w, paper_h;// 纸面 600dpi 几何（像素）
    int      target_h;        // adapt 时本页应发到的总输出行数（纸面高）
    int      pad_top;         // 内容小于纸面时的顶部留白行数
    int      rows_planned;    // 本页已规划的输出行数（含待 flush 的空白行）
    int      media_code;      // PCL &l#A 纸型代码（A4=26 / Letter=2 / ...）
    bool     adapt;           // 是否启用范围适配（补白/裁剪/顶部定位）
} doc_sink_t;

#define DS_BATCH_CAP 4096
#define DS_OUT_DPI   600

// ============ ESP32Print V1.1：按发来的纸张规格自动适应打印范围 ============
//  V1.0 的边界：缩放只有 1x/2x（150dpi 只铺半页、1200dpi 溢出）、纸型只有
//  A4/Letter 两档且按页宽粗判、页头 Margins/ImgBox/PageSize[1] 全部忽略。
//  V1.1 改动：
//   * 输出仍固定 600dpi（DJ2130 原生光栅步进，硬件约束，不能跟随输入）；
//   * 缩放 = 600/src_dpi，用有理数 num/den 表达，支持 150dpi 的 4x、
//     200dpi 的 3x、1200dpi 的 1/2 抽取，并用 Bresenham 累加器做降采样；
//   * 打印范围由页头 PageSize[0/1]（pt = 1/72 inch）换算成 600dpi 纸面几何：
//     内容小于纸面时居中补白，大于纸面时居中裁剪，不越界也不留大片空白；
//   * 纸型按 (宽pt, 高pt) 查表选 PCL &l#A，未知尺寸取最接近的标准纸型；
//   * 【回归保护】300dpi + A4/Letter 是 V1.0 全部实机验收过的真实作业形态
//     （Android WPS 2550x3300@300、Mopria 2480x3507@300），这类作业强制
//     adapt=false，输出字节流与 V1.0 完全一致，不触碰已验收主线。
#define DS_MAX_OUT_W 8192      // 输出光栅宽上限，防异常页头把缓冲撑爆

static int ds_gcd(int a, int b) { while (b) { int t = a % b; a = b; b = t; } return a ? a : 1; }
static int ds_abs_i(int v)     { return v < 0 ? -v : v; }
static int ds_pt_to_px(int pt)
{ return (int)(((int64_t)pt * DS_OUT_DPI + 36) / 72); }   // 四舍五入

// HP PCL5 常用纸型枚举（&l#A）。只列有把握的标准代码；B5、信封、自定义
// 尺寸由「最接近」规则回退到其中一种，不臆造未经验证的代码。
typedef struct { int wpt, hpt, code; const char *name; } ds_paper_t;
static const ds_paper_t ds_papers[] = {
    { 595,  842, 26, "A4"        },
    { 612,  792,  2, "Letter"    },
    { 612, 1008,  3, "Legal"     },
    { 420,  595, 25, "A5"        },
    { 522,  756,  1, "Executive" },
    { 842, 1191, 27, "A3"        },
};
#define DS_PAPER_N ((int)(sizeof(ds_papers) / sizeof(ds_papers[0])))

static int ds_pick_paper(int wpt, int hpt, int *code)
{
    if (wpt <= 0 || hpt <= 0 || wpt > 2000 || hpt > 2000) {
        // 页头没给纸张尺寸（URF、异常 PWG）：沿用 V1.0 的按页宽兜底
        *code = (wpt > 605 && wpt <= 2000) ? 2 : 26;
        return -1;
    }
    int best = 0;
    long best_d = 0x7fffffffL;
    for (int i = 0; i < DS_PAPER_N; i++) {
        // 宽度权重更高：PCL 纸型主要由走纸宽度决定
        long d = (long)ds_abs_i(wpt - ds_papers[i].wpt) * 3 +
                 (long)ds_abs_i(hpt - ds_papers[i].hpt);
        if (d < best_d) { best_d = d; best = i; }
    }
    *code = ds_papers[best].code;
    return best;
}

// 统一计算本页几何。首页 PWG、后续页 PWG、URF 三处共用，避免各自写死。
// W/H = 源位图像素；wpt/hpt = PageSize；dpi_raw = 页头 HWResolution。
static void ds_setup_geometry(doc_sink_t *s, uint32_t W, uint32_t H,
                              uint32_t wpt, uint32_t hpt, uint32_t dpi_raw)
{
    // V1.0 白名单只认 150/300/600/1200，其它回退 300（200dpi 被误当 300dpi）。
    // V1.1 接受 24..1200 任意 dpi，交给有理缩放处理。
    int sd = (dpi_raw >= 24 && dpi_raw <= 1200) ? (int)dpi_raw : 300;
    s->src_dpi = sd;
    int g = ds_gcd(DS_OUT_DPI, sd);
    s->x_num = DS_OUT_DPI / g;  s->x_den = sd / g;
    s->y_num = s->x_num;        s->y_den = s->x_den;
    s->y_acc = 0;
    // xscale/yscale 仅作「V1.0 原路径」兼容字段，公式与 V1.0 逐字保持一致，
    // 使 /status 的 out=...x#y#... 诊断在基准作业上完全相同。
    s->xscale = (DS_OUT_DPI / sd >= 2) ? 2 : 1;
    s->yscale = s->xscale;
    s->dpi = DS_OUT_DPI;
    s->out_bpl = (int)((W + 7) / 8);

    int pw = (int)wpt, ph = (int)hpt;
    int paper_idx = ds_pick_paper(pw, ph, &s->media_code);
    // 【V1.2 A4 锁定】只纠正「非 A4 输入」：纸型码、纸面 600dpi 几何、
    // 打印范围宽 *r#S 与走纸行数全部按 A4 计算，输出 ESC&l26A。
    // A4 输入（含 595x841 / 595x842 两种常见舍入）一条分支都不进，
    // 逐字节保持 V1.0/V1.1 已验收形态；换 Letter/A5 纸时用 /paper?lock=0 关闭。
    // 注意：客户端把 A4 源页缩到 ~82% 塞进 Letter 光栅的那次缩放发生在
    // 手机端渲染阶段，桥无法无损还原；锁定消除的是「Letter 页头打在 A4 纸上」
    // 造成的超宽裁切、走纸长度错配与左右/上下不对称留白。
    if (s_media_lock && paper_idx >= 0 && s->media_code != 26) {
        pw = 595; ph = 842;
        paper_idx = ds_pick_paper(pw, ph, &s->media_code);
    }
    if (pw <= 0 || pw > 2000) pw = (s->media_code == 2) ? 612 : 595;
    if (ph <= 0 || ph > 2000) ph = (s->media_code == 2) ? 792 : 842;
    s->paper_w = ds_pt_to_px(pw);
    s->paper_h = ds_pt_to_px(ph);
    s->media = (s->media_code == 26) ? 0 : 1;       // 兼容 V1.0 诊断语义

    int content_w = (int)(((int64_t)W * s->x_num + s->x_den / 2) / s->x_den);
    int content_h = (int)(((int64_t)H * s->y_num + s->y_den / 2) / s->y_den);
    const char *pname = (paper_idx >= 0) ? ds_papers[paper_idx].name : "default";

    // 打印范围判定（几何驱动，而非按 dpi/纸型白名单）：
    // 内容在 600dpi 输出几何下已铺满纸面（误差内）→ 无需适配，走 V1.0 原路径。
    // 这条同时覆盖全部已验收作业：300dpi A4 的 4960x7014 对 4958x7008、
    // 300dpi Letter 的 5100x6600 对 5100x6600，误差都 <0.5%。
    // 【2026-11-07 修正】早先用 (sd==300 && 页宽∈{595,612}) 做白名单过宽：
    // 会把「300dpi 但内容远小于纸面」的作业也强制不适配。改为按几何判断后，
    // 任何真实铺满纸面的作业仍逐字节保持 V1.0，同时小图/异种 dpi 都能自适应。
    int tol_w = s->paper_w / 200 + 16;              // ≈0.5% + 16px
    int tol_h = s->paper_h / 200 + 16;
    bool shape_ok = (ds_abs_i(content_w - s->paper_w) <= tol_w &&
                     ds_abs_i(content_h - s->paper_h) <= tol_h &&
                     s->x_den == 1 && s->x_num <= 2);
    s->adapt = !shape_ok;

    if (s->xmap) { free(s->xmap); s->xmap = NULL; }
    s->rows_planned = 0;
    if (!s->adapt) {
        // ---- V1.0 原路径：内容宽即输出宽，不补白、不裁剪、不定位 ----
        s->out_w     = (int)(W * (uint32_t)s->xscale);
        s->wide_bpl  = s->out_bpl * s->xscale;
        s->target_h  = 0;
        s->pad_top   = 0;
    } else {
        // ---- V1.1 范围适配：打印范围 = 纸面 600dpi 几何 ----
        s->out_w = s->paper_w;
        if (s->out_w > DS_MAX_OUT_W) s->out_w = DS_MAX_OUT_W;
        if (s->out_w < 8) s->out_w = 8;
        s->wide_bpl = (s->out_w + 7) / 8;
        s->target_h = s->paper_h;
        if (s->target_h > 20000) s->target_h = 20000;
        // 内容比纸面宽 → 居中裁剪（x_off 为正）；比纸面窄 → 居中留白（x_off 为负）。
        // 负值必须显式判 <0：C 的整数除法向零截断，(j+x_off)<0 时会被算成源像素 0，
        // 把左侧留白误印成内容首列。
        int x_off = (content_w > s->out_w)
                    ?  (content_w - s->out_w) / 2
                    : -((s->out_w - content_w) / 2);
        s->xmap = malloc((size_t)s->out_w * sizeof(uint16_t));
        if (!s->xmap) {
            ESP_LOGW(TAG, "V1.1 xmap 分配失败(%d px)，降级为 V1.0 几何", s->out_w);
            s->adapt     = false;                  // 内存不足安全降级
            s->out_w     = (int)(W * (uint32_t)s->xscale);
            s->wide_bpl  = s->out_bpl * s->xscale;
            s->target_h  = 0;
            s->pad_top   = 0;
        } else {
            for (int j = 0; j < s->out_w; j++) {
                int64_t t  = (int64_t)j + x_off;
                int64_t sx = (t < 0) ? -1 : (t * s->x_den) / s->x_num;
                s->xmap[j] = (sx >= 0 && sx < (int64_t)W) ? (uint16_t)sx : 0xFFFF;
            }
            // 内容比纸面矮则垂直居中；比纸面高则顶对齐、页尾裁掉超出部分
            s->pad_top = (content_h < s->target_h) ? (s->target_h - content_h) / 2 : 0;
        }
    }
    ESP_LOGI(TAG, "[V1.1] paper=%dx%dpt(%s,code=%d) %dx%dpx src=%ddpi "
             "scale=%d/%d content=%dx%d out_w=%d range=%dx%d adapt=%d pad_top=%d",
             pw, ph, pname, s->media_code, s->paper_w, s->paper_h, sd,
             s->x_num, s->x_den, content_w, content_h, s->out_w,
             s->out_w, s->target_h, (int)s->adapt, s->pad_top);
}

// 按映射表把源 1bpp 位行展开成纸面宽的输出位行（0xFFFF 位置留白）。
static void ds_expand_map(const uint8_t *src, int bpl, const uint16_t *map,
                          int out_w, uint8_t *dst, int dst_bpl)
{
    memset(dst, 0, dst_bpl);
    for (int j = 0; j < out_w; j++) {
        uint16_t sx = map[j];
        if (sx == 0xFFFF) continue;
        int bi = sx >> 3;
        if (bi >= bpl) continue;
        if (src[bi] & (uint8_t)(0x80u >> (sx & 7)))
            dst[j >> 3] |= (uint8_t)(0x80u >> (j & 7));
    }
}

// 空白行推进模式（运行时可由 /pcly?mode=N 切换，无需重烧固件）。
// 0=安全小 Y(<=200，对齐 HP golden 最大 217)；
// 1=大 Y(<=1024，复现 *b300Y)；2=完全不用 Y、空白行逐行发 *b#W。
static volatile int s_y_mode = 0;
void ipp_server_set_y_mode(int mode) { s_y_mode = (mode >= 0 && mode <= 2) ? mode : 0; }
int  ipp_server_get_y_mode(void)     { return s_y_mode; }

static uint32_t ds_be32(const uint8_t *p)
{ return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }

// 4x4 Bayer 有序抖动阈值表（0..15），用于 8/24bpp → 1bit。PWG 与 URF 共用。
static const uint8_t ds_bayer4[16] = {
     0,  8,  2, 10,
    12,  4, 14,  6,
     3, 11,  1,  9,
    15,  7, 13,  5
};

// 有序抖动的端点保护。Bayer 阈值映射为 bayer*17，范围 0..255，其中 thr=0
// 会让「纯黑 v=0」满足不了 v<thr，被误判成白点 —— 每 16 个纯黑像素丢 1 个，
// 实测整页墨点少 6.23%（10348440 -> 9704180），纯黑文字/线条会出现白点噪点。
// 纯白 v=255 在 thr=255 处同理需恒白。中间灰阶保持原有 Bayer 抖动不变。
static inline uint8_t ds_dither_bit(uint16_t v, uint16_t thr)
{
    if (v == 0)   return 1;                 // 纯黑必为墨点
    if (v >= 255) return 0;                 // 纯白必为空白
    return (v < thr) ? 1 : 0;
}

// 把 scan 缓冲中的 8bpp sGray / 24bpp sRGB 源行【原地】转成 1bpp MSB-first 位行，
// 结果写在前 out_bpl 字节，随后可直接交给 ds_emit_row_rle。
// 原地转换安全的前提：8/24bpp 时 out_bpl <= bpl，且写位置 x>>3 始终小于
// 读位置 x（x>=1 时 (x>>3) < x），不会覆盖尚未读取的源像素。
static void ds_pwg_line_to_1bpp(doc_sink_t *s)
{
    const uint8_t *src = s->scan;
    uint8_t *dst = s->scan;
    for (uint32_t x = 0; x < s->W; x++) {
        // 阈值映射到 0..255（bayer*17，最大 255）。旧 URF 用 (bayer+1)*16 会在
        // bayer=15 时溢出成 0，使 1/16 像素恒为白点，这里统一为正确映射。
        uint16_t thr = (uint16_t)(ds_bayer4[(s->prow & 3) * 4 + (x & 3)] * 17);
        uint8_t bit;
        if (s->pbpp == 8) {
            bit = ds_dither_bit(src[x], thr);
        } else {
            const uint8_t *p = src + x * 3;
            uint32_t lum = ((uint32_t)p[0] * 299 + p[1] * 587 + p[2] * 114) / 1000;
            bit = ds_dither_bit((uint16_t)lum, thr);
        }
        if ((x & 7) == 0) dst[x >> 3] = 0;      // 该目标字节的源像素早已读过
        if (bit) dst[x >> 3] |= (uint8_t)(0x80u >> (x & 7));
    }
    s->prow++;
}

static void doc_sink_init(doc_sink_t *s) { memset(s, 0, sizeof(*s)); s->mode = DS_PASS; }

static void doc_sink_begin(doc_sink_t *s, const char *fmt)
{
    bool converted = fmt && (strcmp(fmt, "image/pwg-raster") == 0 ||
                             strcmp(fmt, "image/urf") == 0);
    ipp_server_out_begin(converted ? "ipp-convert-pcl3gui" : "ipp-raw-passthrough");
    if (fmt && strcmp(fmt, "image/pwg-raster") == 0) {
        job_extra("mode=PWG;");
        s->mode = DS_PWG;
        // 多留 32 字节：Mopria/Android 可能在 sync 后附加 "PwgRaster" 等厂商签名，
        // 使 1796 字节 CUPS 页头整体后移。多收的部分会在确定页头起点后原样喂回行解码。
        s->hdr_cap = 4 + 1796 + 32;
        s->hdr = malloc(s->hdr_cap);
        s->hdr_len = 0;
    } else if (fmt && strcmp(fmt, "image/urf") == 0) {
        s->mode = DS_URF;                      // UNIRAST 容器：桥上解码转 PCL3GUI
        s->uphase = U_HDR;
        s->uacc_len = 0;
    } else if (fmt && (strcmp(fmt, "application/pdf") == 0 ||
                       strcmp(fmt, "image/jpeg") == 0)) {
        // ESP32 无法渲染 PDF/JPEG：安全丢弃，绝不把非 PCL 字节灌进 DJ2130。
        // 【能力声明已收敛】build_printer_attrs 不再宣称 pdf/jpeg（否则 Mopria/WPS
        // 会优先选 PDF，导致「IPP 报 completed 但物理无输出」）。此分支仅作异常兜底：
        // 客户端硬发这两种格式时明确告警，便于从串口 fmt= 行定位问题。
        ESP_LOGW(TAG, "document-format=%s 无法桥上渲染，丢弃作业（请用 image/pwg-raster 提交）", fmt);
        job_extra("mode=DROP:unrenderable;");
        s->mode = DS_DROP;
    } else {
        job_extra("mode=PASS;");
        s->mode = DS_PASS;                      // PCL / octet-stream 等：原样透传
    }
}

// 【2026-11-06 根因修复】PWG 5102.4 §4.4 的行编码与 TIFF PackBits 语义【相反】，
// 且每行开头还有一个 1 字节 repetition count。旧实现照搬 TIFF PackBits，把
// 「重复控制字节」当成字面量、把「字面量控制字节」当成重复，又漏读行重复计数，
// 于是每行吃掉约 1188 字节压缩数据（正常约 123 字节），40 万字节的作业只解出
// 340/3300 行，且解出的像素全是噪声 —— 实机表现为 A4 顶部一条黑色矩形块。
//
// 规范原文（PWG 5102.4-2012 §4.4 Page Bitmap）：
//   "Each line of raster data begins with a repetition count from 1 to 256 that is
//    encoded using a single octet containing 'count - 1'. After the repetition
//    count, whole color values for that line are run-length encoded using a
//    PackBits-like algorithm: 1 to 128 repeated colors are encoded using an initial
//    octet containing 'count - 1' followed by the color value octet(s) while 2 to
//    128 non-repeating colors are encoded using an initial octet containing
//    '257 - count' followed by the color value octet(s)."
// 即：n<128 => 重复 (n+1) 个颜色值，后跟【1 个】颜色值；
//     n>128 => 字面量 (257-n) 个颜色值，后跟【(257-n)*csz】字节；n==128 为 no-op。
// csz = 一个颜色值占的字节数：1bpp/8bpp=1，24bpp=3。
//
// 离线取证：用本语义解码 /lastjob 抓到的 160KB 原始流，解出 1622 行、96.3% 白色
// 像素，并成功还原出《江苏省医疗住院收费票据（电子）》完整版面（标题/公章/二维码/
// 表格），证实这才是客户端真实编码。
//
// 压缩数据不足以凑齐一整行时返回 -1 且【不修改 *pos】，调用方保留全部数据等待
// 后续字节再试，因此绝不会越界读、也不会吞掉半行数据（可重复试探，幂等）。
static int ds_pwg_line(const uint8_t *comp, int clen, int *pos,
                       uint8_t *out, int target, int csz)
{
    int produced = 0, p = 0;
    while (produced < target && p < clen) {
        int n = comp[p++];
        if (n == 128) continue;                 // no-op
        if (n < 128) {                          // 重复 (n+1) 个颜色值，只带 1 个颜色值
            int cnt = n + 1;
            if (p + csz > clen) return -1;      // 颜色值未收齐：整行待补
            int room = target - produced;
            int take = (cnt * csz <= room) ? cnt : (room / csz);
            for (int i = 0; i < take; i++)
                memcpy(out + produced + i * csz, comp + p, csz);
            produced += take * csz;
            p += csz;                           // 该段消耗固定 1 个颜色值
        } else {                                // 字面量 (257-n) 个颜色值
            int cnt = 257 - n;
            int bytes = cnt * csz;
            if (p + bytes > clen) return -1;    // 字面量未收齐：整行待补
            int room = target - produced;
            int take = (bytes <= room) ? bytes : (room / csz) * csz;
            memcpy(out + produced, comp + p, take);
            produced += take;
            p += bytes;                         // 整段必须消耗；超出本行部分丢弃
        }
    }
    *pos = p;
    return produced;
}

// 旧 TIFF PackBits 语义（保留供 /pwgmode?mode=1 回退对照，默认不使用）。
static int ds_packbits_tiff(const uint8_t *comp, int clen, int *pos,
                            uint8_t *out, int target)
{
    int produced = 0, p = 0;
    while (produced < target && p < clen) {
        int n = comp[p++];
        if (n == 128) continue;
        else if (n < 128) {
            int lit = n + 1;
            if (p + lit > clen) return -1;
            int room = target - produced;
            int take = (lit <= room) ? lit : room;
            for (int i = 0; i < take; i++) out[produced++] = comp[p++];
            p += (lit - take);
        } else {
            if (p + 1 > clen) return -1;
            int rep = 257 - n;
            int room = target - produced;
            int take = (rep <= room) ? rep : room;
            uint8_t b = comp[p++];
            for (int i = 0; i < take; i++) out[produced++] = b;
        }
    }
    *pos = p;
    return produced;
}

// 行解码语义开关（运行时可由 /pwgmode?mode=N 切换，无需重烧固件）。
// 0 = PWG 5102.4 规范语义 + 行重复计数（默认，已实证正确）
// 1 = 旧 TIFF PackBits 语义，无行重复计数（用于对照/回退）
static volatile int s_pwg_mode = 0;
void ipp_server_set_pwg_mode(int mode) { s_pwg_mode = (mode == 1) ? 1 : 0; }
int  ipp_server_get_pwg_mode(void)     { return s_pwg_mode; }

// 【2026-11-06 修复：物理打印只出上半页】USB 是慢速链路，环形缓冲瞬时满是
// 正常现象。旧实现只等 3s 就判 DS_DROP，剩余光栅行全部静默丢弃（实测
// rows=1625/3507;convert=INCOMPLETE;enq_fail=257）。这里改为「背压」：
// 以 250ms 为一片持续重试入队，直到成功或 120s 兜底上限（打印机彻底失联）。
// 扩到 PSRAM 256KB 后整页可一次装下，正常情况下根本不会触发等待。
#define DS_ENQ_SLICE_MS     250
#define DS_ENQ_MAX_WAIT_MS  120000
static esp_err_t ds_enqueue_patient(doc_sink_t *s, const uint8_t *p, int n)
{
    TickType_t t0 = xTaskGetTickCount();
    for (;;) {
        esp_err_t r = print_bridge_enqueue(p, n, pdMS_TO_TICKS(DS_ENQ_SLICE_MS));
        if (r == ESP_OK) return ESP_OK;
        s->enq_waits++;
        if ((xTaskGetTickCount() - t0) >= pdMS_TO_TICKS(DS_ENQ_MAX_WAIT_MS)) {
            ESP_LOGE(TAG, "背压等待超过 %dms，打印机可能失联", DS_ENQ_MAX_WAIT_MS);
            return r;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// 把攒批缓冲里累积的字节一次性送入打印桥环形缓冲。
// 仅在「长时间无法入队（打印机失联）」时才放弃作业，绝不因瞬时缓冲满丢弃。
static void ds_batch_flush(doc_sink_t *s)
{
    if (!s->obuf || s->obuf_len <= 0) return;
    int n = s->obuf_len;
    s->obuf_len = 0;                 // 先归零，失败也不会重复发同一批
    esp_err_t r = ds_enqueue_patient(s, s->obuf, n);
    s->batch_flushes++;
    if (r != ESP_OK) {
        ESP_LOGE(TAG, "环形缓冲入队失败(%d)，放弃本作业（打印可能不完整）", r);
        job_extra("enq_fail=%d;", (int)r);
        s->mode = DS_DROP;
    }
}

// 入队到打印桥（经 4KB 攒批）。PCL3GUI 字节流与旧版逐字节一致，只是
// 把 7000 多个 5~11B 小包合成约 10 个大包，降低 USB bulk 传输次数。
// /lastout 捕获放在攒批之前，保证抓到的仍是原始产出顺序。
static void ds_enq(doc_sink_t *s, const uint8_t *data, size_t len)
{
    if (!data || len <= 0) return;
    // 捕获桥实际产出的 PCL3GUI 字节（/lastout），与 /lastjob 的输入文档配对验证。
    ipp_server_out_feed(data, (int)len);
    s->batch_items++;
    if (s->mode == DS_DROP) return;   // 已放弃：捕获仍记，但不再送往 USB

    if (!s->obuf) {
        s->obuf = heap_caps_malloc(DS_BATCH_CAP, MALLOC_CAP_SPIRAM);
        if (!s->obuf) s->obuf = malloc(DS_BATCH_CAP);
        if (!s->obuf) {
            ESP_LOGE(TAG, "攒批缓冲分配失败，退化为直发");
            esp_err_t r = ds_enqueue_patient(s, data, (int)len);
            if (r != ESP_OK) {
                job_extra("enq_fail=%d;", (int)r);
                s->mode = DS_DROP;
            }
            return;
        }
        s->obuf_len = 0;
    }

    size_t off = 0;
    while (off < len) {
        if (s->obuf_len >= DS_BATCH_CAP) ds_batch_flush(s);
        if (s->mode == DS_DROP) return;
        int room = DS_BATCH_CAP - s->obuf_len;
        int take = (int)(len - off);
        if (take > room) take = room;
        memcpy(s->obuf + s->obuf_len, data + off, take);
        s->obuf_len += take;
        off += take;
    }
}

// 发出 PCL3GUI 光栅头（每页一次）。序列逐字节复刻 HP 官方 hpcups 驱动
// Pcl3Gui::StartPage（hplip 3.26.4 prnt/hpcups/Pcl3Gui.cpp），已在 DJ2130
// 实机验证可物理出纸（2026-11-05 测试4）。切勿省略 ESC&l-2H（预装纸）。
static void ds_emit_header(doc_sink_t *s)
{
    char buf[32]; int n;
    static const uint8_t media_sub[5] = {0x0D, 0x03, 0x00, 0x00, 0x00};
    uint8_t crd[8] = {2, 1, 0, 0, 0, 0, 0, 2};   // format=2, 1 dye, resX, resY, 2 levels
    crd[2] = (uint8_t)(s->dpi >> 8); crd[3] = (uint8_t)(s->dpi & 0xFF);
    crd[4] = (uint8_t)(s->dpi >> 8); crd[5] = (uint8_t)(s->dpi & 0xFF);
#define DS_CMD(...) do { \
        n = snprintf(buf, sizeof(buf), __VA_ARGS__); \
        ds_enq(s, (uint8_t*)buf, n); \
    } while (0)
    DS_CMD("%cE", 0x1B);                                   // ESC E 复位
    DS_CMD("%c&l1H", 0x1B);                                // 纸源
    DS_CMD("%c&l0M", 0x1B);                                // 普通纸
    DS_CMD("%c&l%dA", 0x1B, s->media_code);                // V1.1 按页头规格查表
    DS_CMD("%c*o1M", 0x1B);                                // 打印质量
    DS_CMD("%c*o5W", 0x1B);                                // 媒体子类型块
    ds_enq(s, media_sub, sizeof(media_sub));
    DS_CMD("%c*g8W", 0x1B);                                // Configure Raster Data
    ds_enq(s, crd, sizeof(crd));
    DS_CMD("%c&u%dD", 0x1B, s->dpi);                       // 单位（固定 600dpi 输出）
    DS_CMD("%c*t%dR", 0x1B, s->dpi);                       // 分辨率
    DS_CMD("%c*r%uS", 0x1B, (unsigned)s->out_w);           // V1.1 实际打印范围宽
    DS_CMD("%c*r1A", 0x1B);                                // grafStart：进入光栅
    DS_CMD("%c*b2M", 0x1B);                                // HP 模式2（TIFF 风格 RLE）
    DS_CMD("%c*b0S", 0x1B);                                // 种子行复位
    // 页顶保持 *p0Y：HP golden 用 *p242Y（600dpi 下 0.4in 上边距），
    // 但桥的输入 PWG 是整页位图、垂直放大后恰好铺满 A4 11.69in，
    // 再加 242 会超页导致下半被裁，故此处不照搬。
    DS_CMD("%c*p0Y", 0x1B);                                // 顶部光标
    DS_CMD("%c&l-2H", 0x1B);                               // 预装纸（触发吸纸）
#undef DS_CMD
    // V1.1：顶部留白以空白行推进实现，首次黑行前由 ds_flush_blank 发出；
    // adapt=false 时 pad_top=0，与 V1.0 完全一致。
    s->blank_pending = s->pad_top;
    s->rows_planned  = s->pad_top;
    s->y_acc         = 0;
    ESP_LOGI(TAG, "[600dpi] 输出几何 dpi=%d W=%u->%u xscale=%d yscale=%d 源dpi=%d "
             "scale=%d/%d adapt=%d pad_top=%d target_h=%d",
             s->dpi, (unsigned)s->W, (unsigned)s->out_w,
             s->xscale, s->yscale, s->src_dpi,
             s->x_num, s->x_den, (int)s->adapt, s->pad_top, s->target_h);
    s->started = true;
}

// 对单行 1bpp 字节做 TIFF 风格 RLE 并发送：ESC*b#W + 数据。
// 重复控制字节 = 257-run（run∈[2,128] → 255..129），与 hpcups Mode2.cpp 一致。
static void ds_emit_row_rle(doc_sink_t *s, const uint8_t *line, int bpl)
{
    int rl = 0, i = 0;
    while (i < bpl) {
        if (i + 1 < bpl && line[i] == line[i+1]) {
            int run = 2; while (i + run < bpl && line[i+run] == line[i] && run < 128) run++;
            s->rle[rl++] = (uint8_t)(257 - run);              // PCL TIFF 重复控制字节
            s->rle[rl++] = line[i]; i += run;
        } else {
            int hdr = rl++;                     // 预留前缀位置（不能覆盖第一个数据字节）
            int lit = 0;
            while (i < bpl && lit < 128) {
                if (i + 1 < bpl && line[i] == line[i+1]) break;
                s->rle[rl++] = line[i++]; lit++;
            }
            s->rle[hdr] = (uint8_t)((lit - 1) & 0xFF);   // 字面量计数：n-1 表示 n 字节
        }
    }
    char pre[16]; int pn = snprintf(pre, sizeof(pre), "%c*b%dW", 0x1B, rl);
    ds_enq(s, (uint8_t*)pre, pn);
    if (rl > 0) ds_enq(s, s->rle, rl);
}

// ---------- 600dpi 输出：水平 2x 放大 + 空白行跳过 + 垂直双倍行 ----------
// 1bpp MSB-first：把每个源 bit 复制成相邻 2 bit，1 字节 -> 2 字节。
static void ds_expand_x2(const uint8_t *src, int n, uint8_t *dst)
{
    for (int i = 0; i < n; i++) {
        uint8_t b = src[i];
        uint16_t w = 0;
        for (int k = 0; k < 8; k++)
            if (b & (0x80u >> k)) w |= (uint16_t)(0x3u << (14 - 2 * k));
        dst[2 * i]     = (uint8_t)(w >> 8);
        dst[2 * i + 1] = (uint8_t)(w & 0xFF);
    }
}

// 把累计的空白行推进到页尾。三种模式用于二分定位 DJ2130 的 *bY 行为：
// 【取证背景】HP golden 的 46 次 *bY 单次最大 217，从未超过 255；而桥 600dpi
// 条纹页发出 18 个 *b300Y。若打印机把 Y 参数按 8 位截断(300&0xFF=44)，
// 每个条纹周期就从 100+300=400 行缩成 100+44=144 行，18 段共 2592 行
// @600dpi = 4.32 in，条纹全挤在上 37%——与用户目检「纸中部无条纹」吻合。
//   模式 0：单次 Y <= 200，把 300 拆成 200+100，总行数不变（默认）
//   模式 1：单次 Y <= 1024，原样发 *b300Y（复现问题）
//   模式 2：完全不发 *bY，空白行逐行发全白 *b#W（验证 Y 是否根本不生效）
static void ds_flush_blank(doc_sink_t *s)
{
    if (s_y_mode == 2) {
        int wbpl = s->wide_bpl;
        if (s->wide && wbpl > 0) {
            memset(s->wide, 0, wbpl);
            while (s->blank_pending > 0) {
                ds_emit_row_rle(s, s->wide, wbpl);
                s->blank_pending--;
            }
        }
        return;
    }
    int cap = (s_y_mode == 1) ? 1024 : 200;
    while (s->blank_pending > 0) {
        int n = s->blank_pending > cap ? cap : s->blank_pending;
        char pre[16];
        int pn = snprintf(pre, sizeof(pre), "%c*b%dY", 0x1B, n);
        ds_enq(s, (uint8_t *)pre, pn);
        s->blank_pending -= n;
    }
}

// 【V1.1】本源行应产生多少条 600dpi 输出行。
// 有理缩放 y_num/y_den 用 Bresenham 累加器实现：150dpi=4/1→每行 4 条，
// 200dpi=3/1→3 条，600dpi=1/1→1 条，1200dpi=1/2→隔行取 1 条（降采样抽取）。
// adapt 时还要受纸面高度 target_h 裁剪，内容超高只打印纸面范围内的部分。
static int ds_row_repeat(doc_sink_t *s)
{
    if (s->y_den <= 0 || s->y_num <= 0) return s->yscale ? s->yscale : 1;
    int n = 0;
    s->y_acc += s->y_num;
    while (s->y_acc >= s->y_den) { s->y_acc -= s->y_den; n++; }
    if (s->adapt && s->target_h > 0) {
        int room = s->target_h - s->rows_planned;
        if (room <= 0) return 0;
        if (n > room) n = room;
    }
    return n;
}

// 送入一行【源】1bpp 位行，按 600dpi 输出几何展开。
// 全白行不产生 *bW，改为累计空白行号由 *bY 推进（HP hpcups 同构做法）。
// adapt=false 时与 V1.0 完全同构（xscale/yscale 整数 1x/2x + ds_expand_x2）；
// adapt=true 时按 xmap 把源像素映射到纸面 600dpi 光栅宽，留白处补 0。
static void ds_emit_row_600(doc_sink_t *s, const uint8_t *line, int bpl)
{
    if (!s->wide) return;                       // 缓冲分配失败时不产生坏流
    int n = s->adapt ? ds_row_repeat(s) : s->yscale;
    if (n <= 0) return;                         // 降采样丢弃 / 已裁到纸面底部
    s->rows_planned += n;
    int blank = 1;
    for (int i = 0; i < bpl; i++) if (line[i]) { blank = 0; break; }
    if (blank) {
        s->blank_pending += n;
        return;
    }
    // 【关键顺序】必须先推进空白段、再展开本行黑数据。模式 2 的
    // ds_flush_blank() 会把 s->wide 整体 memset(0) 用来发全白行；若先
    // ds_expand_x2() 写好了黑行，紧接的 flush 会把它擦成白行——实测
    // 整页 7014 个 *bW 全白、条纹完全消失。mode 0/1 不写 wide，故无此问题。
    ds_flush_blank(s);
    if (s->adapt) {
        ds_expand_map(line, bpl, s->xmap, s->out_w, s->wide, s->wide_bpl);
    } else if (s->xscale == 2) {
        ds_expand_x2(line, bpl, s->wide);
    } else {
        memcpy(s->wide, line, bpl);
    }
    int wbpl = s->adapt ? s->wide_bpl : (bpl * s->xscale);
    for (int r = 0; r < n; r++)
        ds_emit_row_rle(s, s->wide, wbpl);
}

// 【2026-11-07 多页】把「页尾」与「作业尾」拆开：UEL(ESC%-12345X) 是作业级
// 结束符，不应夹在两页之间。单页作业时两段紧邻发出，字节流与旧版完全一致；
// 多页作业时只有最后一页之后才发 UEL，中间仅 *rC + FF 走纸。
static void ds_emit_page_end(doc_sink_t *s)
{
    char buf[16]; int n;
    // 【V1.1】内容小于纸面时，pad_top 已在页头发过；这里补足底部留白，
    // 使本页总输出行数严格等于纸面 600dpi 高度 target_h（物理走纸长度一致）。
    // adapt=false 时 target_h=0，不额外发任何行，字节流与 V1.0 相同。
    if (s->adapt && s->target_h > 0) {
        int rest = s->target_h - s->rows_planned;
        if (rest > 0) s->blank_pending += rest;
    }
    ds_flush_blank(s);                                          // 页尾补行（golden: *b217Y）
    n = snprintf(buf, sizeof(buf), "%c*b0V", 0x1B);             // 种子行复位（HP 同构）
    ds_enq(s, (uint8_t*)buf, n);
    n = snprintf(buf, sizeof(buf), "%c*b0W", 0x1B);             // 空行收尾（HP 同构）
    ds_enq(s, (uint8_t*)buf, n);
    n = snprintf(buf, sizeof(buf), "%c*rC", 0x1B);              // 结束光栅（hpcups FormFeed）
    ds_enq(s, (uint8_t*)buf, n);
    n = snprintf(buf, sizeof(buf), "%c", 0x0C);                 // FF 出纸
    ds_enq(s, (uint8_t*)buf, n);
    // 每页独立计数：下一页的 ds_emit_header 会按新页几何重新设置。
    s->rows_planned = 0;
    s->y_acc = 0;
}

static void ds_emit_job_end(doc_sink_t *s)
{
    char buf[16]; int n;
    n = snprintf(buf, sizeof(buf), "%cE", 0x1B);                // 复位
    ds_enq(s, (uint8_t*)buf, n);
    n = snprintf(buf, sizeof(buf), "%c%%-12345X", 0x1B);        // UEL
    ds_enq(s, (uint8_t*)buf, n);
}

static void ds_emit_end(doc_sink_t *s)   // 单页/URF/异常收尾：页尾 + 作业尾
{
    ds_emit_page_end(s);
    ds_emit_job_end(s);
}

// 把 row 缓冲中的压缩数据解出整行并发送，直至不足一整行。
// 注意：不能要求 row_len 达到 row_cap 才解行——末尾若干行永远凑不满缓冲，
// 会一直不发；改为只要缓冲非空就尝试，由行解码器判定「整行是否收齐」。
//
// 【2026-11-06 修复】PWG 5102.4 每行开头 1 字节 repetition count（值 = 重复次数-1），
// 表示该行内容要连续输出 (值+1) 次。旧实现把它当成压缩控制字节吃掉了，
// 既丢行又让整条压缩流错位。这里先取 rep、再解一行、最后按 rep 重复送行。
static void ds_flush_rows(doc_sink_t *s)
{
    int guard = 0;
    while (s->rows_left > 0 && s->row_len > 0 && guard++ < 200000) {
        int rep = 1;                       // 本行重复次数（1..256）
        int skip = 0;                     // 行数据起点（规范语义下先跳过 rep 字节）
        int pos = 0, got;

        if (s_pwg_mode == 0) {
            if (s->row_len < 1) break;
            rep = (int)s->row[0] + 1;
            skip = 1;
            got = ds_pwg_line(s->row + skip, s->row_len - skip, &pos,
                              s->scan, (int)s->bpl, s->csz);
        } else {
            got = ds_packbits_tiff(s->row, s->row_len, &pos,
                                   s->scan, (int)s->bpl);
        }
        // got 为 int、s->bpl 为 uint32_t：必须显式 cast 到 int。
        // 否则 -1（整行未收齐）会被提升为无符号后「大于」bpl，判断失效。
        if (got < (int)s->bpl) break;      // 整行未收齐，保留数据等后续字节

        s->rep_cmds++;
        // s->bpl 是【源行】字节数（8bpp 时 = W，24bpp 时 = 3W）。
        // 解出的灰阶/彩色像素需先经有序抖动降为 1bpp 位行，长度 out_bpl，
        // 才能送进只认 1bit 光栅的 PCL3GUI 模式2 RLE 编码器。
        // 注意：抖动是【原地】转换，scan 前 bpl 字节会被覆写成 out_bpl 位行，
        // 因此 rep>1 时必须在首次抖动前把源行存下，重复行重新抖动。
        // 但 Bayer 相位按 prow 递增，重复行本应同相位；为保持字节流稳定，
        // 这里对重复行直接复用首次抖动的位行（视觉无差异，且避免二次破坏源数据）。
        if (s->pbpp == 8 || s->pbpp == 24) ds_pwg_line_to_1bpp(s);
        int emit = (rep < s->rows_left) ? rep : s->rows_left;
        for (int r = 0; r < emit; r++) {
            ds_emit_row_600(s, s->scan, s->out_bpl);
            s->rows_left--;
        }
        s->rep_lines += emit;
        int used = skip + pos;
        if (used < s->row_len) memmove(s->row, s->row + used, s->row_len - used);
        s->row_len -= used;
        if (s->rows_left == 0) {
            // 本页收尾（*rC + FF）。同一 Print-Job 里通常还有下一页：不能停在
            // 这里，否则 rows_left==0 会让 ds_feed_rows 的循环直接跳过后续
            // 所有字节 —— 这正是「多页文件只打印第一页」的根因。
            ds_emit_page_end(s);
            s->pages_done++;
            ESP_LOGI(TAG, "[PWG] 第 %d 页转换完成(%u 行)，等待下一页页头",
                     s->pages_done, (unsigned)s->H);
            s->hdr_mode = true;
            s->nhdr_cap = 4 + 1796 + 32 + 8;
            if (!s->nhdr) s->nhdr = malloc(s->nhdr_cap);
            s->nhdr_len = 0;
            // 同一个 512B 分块可能跨页边界：row 缓冲里残留的正是下一页页头的
            // 前几个字节，必须先转存，不能直接丢掉。
            if (s->nhdr && s->row_len > 0) {
                int n = (s->row_len < s->nhdr_cap) ? s->row_len : s->nhdr_cap;
                memcpy(s->nhdr, s->row, n);
                s->nhdr_len = n;
            }
            s->row_len = 0;
            break;
        }
    }
}

// 【2026-11-07 多页修复】同一 Print-Job 内的第 2..N 页页头。
// 首页：文件以 4B "RaS2" 开头，随后是 1796B CUPS/PWG 页头；
// 后续页（Mopria 实测）：页头直接以 "PwgRaster" 开头，字段偏移与首页相同
// （W@+372 H@+376 bpp@+388 bpl@+392 dpi@+276 PageSize@+352），没有文件同步字。
// 这里统一在缓冲前补 4B 伪 "RaS2"，使页头字段落在 +4 偏移，复用首页校验逻辑。
static bool ds_pwg_next_page(doc_sink_t *s)
{
    const int NEED = 4 + 1796 + 32;
    if (!s->nhdr || s->nhdr_len < NEED) return false;
    if (!(s->nhdr[0] == 'R' && s->nhdr[1] == 'a' &&
          s->nhdr[2] == 'S' && s->nhdr[3] == '2')) {
        if (s->nhdr_len + 4 > s->nhdr_cap) return false;
        memmove(s->nhdr + 4, s->nhdr, s->nhdr_len);
        memcpy(s->nhdr, "RaS2", 4);
        s->nhdr_len += 4;
    }
    int base = -1;
    uint32_t W = 0, H = 0, bpp = 0;
    int bpl = 0;
    for (int cand = 0; cand <= 32; cand += 4) {
        const uint8_t *h = s->nhdr + 4 + cand;
        if (h + 396 > s->nhdr + s->nhdr_len) break;
        uint32_t w = ds_be32(h + 372), hh = ds_be32(h + 376);
        uint32_t bp = ds_be32(h + 388);
        int pl = (int)ds_be32(h + 392);
        int ex = -1;
        if (bp == 1)       ex = (int)((w + 7) / 8);
        else if (bp == 8)  ex = (int)w;
        else if (bp == 24) ex = (int)w * 3;
        if (ex < 0 || w == 0 || w > 10000 || hh == 0 || hh > 10000 ||
            pl < ex || pl > ex + 64 || pl > 8192) continue;
        W = w; H = hh; bpp = bp; bpl = pl; base = 4 + cand; break;
    }
    if (base < 0) return false;             // 不是页头：文档到此为止
    const uint8_t *h = s->nhdr + base;

    // 每页几何可能不同；页尾已 flush，旧缓冲可安全释放后按新尺寸重分配。
    free(s->scan); free(s->wide); free(s->rle); free(s->row);
    s->scan = NULL; s->wide = NULL; s->rle = NULL; s->row = NULL;
    s->W = W; s->H = H; s->bpl = (uint32_t)bpl; s->pbpp = bpp;
    s->csz = (bpp == 24) ? 3 : 1;
    s->out_bpl = (int)((W + 7) / 8);
    s->prow = 0;
    s->xdpi = ds_be32(h + 276);
    uint32_t wpts = ds_be32(h + 352);
    uint32_t hpts = ds_be32(h + 356);
    // 【V1.1】每页几何可不同：重新计算缩放、纸型、打印范围与像素映射表。
    ds_setup_geometry(s, W, H, wpts, hpts, s->xdpi);
    s->scan = malloc(s->bpl);
    s->wide = malloc(s->wide_bpl);
    s->rle  = malloc((size_t)s->wide_bpl * 2 + 16);
    s->row_cap = (int)s->bpl * 2 + 256;
    s->row = malloc(s->row_cap);
    if (!s->scan || !s->wide || !s->rle || !s->row) {
        ESP_LOGW(TAG, "多页 PWG 第 %d 页缓冲分配失败，停止后续页", s->pages_done + 1);
        return false;
    }
    s->row_len = 0;
    s->rows_left = (int)H;
    s->blank_pending = 0;
    s->hdr_mode = false;                  // 必须先清，ds_flush_rows 可能再次置位
    // 页头之后多收的字节是下一页的压缩行数据，原样喂回行解码器。
    int doc_start = base + 1796;
    int tail = s->nhdr_len - doc_start;
    uint8_t leftover[64];
    if (tail > (int)sizeof(leftover)) tail = (int)sizeof(leftover);
    if (tail > 0) memcpy(leftover, s->nhdr + doc_start, tail);
    s->nhdr_len = 0;
    ds_emit_header(s);
    // 诊断串只有 512B，逐页写会挤掉末尾的 rows=/convert= 结论；
    // 逐页几何走串口日志，/status 只在 doc_sink_end 汇总一个 pages=N。
    ESP_LOGI(TAG, "[PWG] 第 %d 页页头 W=%u H=%u bpp=%u bpl=%d dpi=%u",
             s->pages_done + 1, (unsigned)W, (unsigned)H, (unsigned)bpp, bpl,
             (unsigned)s->xdpi);
    if (tail > 0) {
        if (tail > s->row_cap) tail = s->row_cap;
        memcpy(s->row, leftover, tail);
        s->row_len = tail;
        ds_flush_rows(s);
    }
    return true;
}

// 把任意长度的压缩数据分块推入 row 缓冲并即时解行发送。
// 关键：绝不一次性 memcpy 超过 row_cap 的字节（旧实现在此堆溢出导致固件 panic）。
// 页尾后进入 hdr_mode 累积下一页页头，实现单 Print-Job 多页连续输出。
static void ds_feed_rows(doc_sink_t *s, const uint8_t *data, int len)
{
    int off = 0, guard = 0;
    while (off < len && s->mode == DS_PWG && guard++ < 200000) {
        if (s->pwg_stopped) break;
        if (s->hdr_mode) {
            const int NEED = 4 + 1796 + 32;
            if (!s->nhdr) { s->pwg_stopped = true; break; }
            int need = NEED - s->nhdr_len;
            if (need > 0) {
                int take = (len - off < need) ? (len - off) : need;
                if (take > s->nhdr_cap - s->nhdr_len) take = s->nhdr_cap - s->nhdr_len;
                if (take <= 0) { s->pwg_stopped = true; break; }
                memcpy(s->nhdr + s->nhdr_len, data + off, take);
                s->nhdr_len += take;
                off += take;
                if (s->nhdr_len < NEED) continue;   // 页头未收齐，等下一分块
            }
            // 收齐页头：ds_pwg_next_page 内部负责发新页 PCL 头，
            // 并把页头后多收的压缩行字节喂回行解码器。
            if (!ds_pwg_next_page(s)) {
                ESP_LOGI(TAG, "[PWG] 未检测到更多页头，共 %d 页，作业结束", s->pages_done);
                s->pwg_stopped = true;
                break;
            }
            continue;
        }
        if (s->rows_left <= 0) break;
        int room = s->row_cap - s->row_len;
        if (room <= 0) {
            // 缓冲已满却解不出一整行：压缩流异常，安全丢弃整个作业，
            // 绝不把裸 PackBits 字节透传给只认 PCL3GUI 的 DJ2130。
            ESP_LOGW(TAG, "PWG 行缓冲满(room=%d row_len=%d cap=%d)且无法解出整行，放弃转换",
                     room, s->row_len, s->row_cap);
            job_extra("rowfull=%d/%d;", s->row_len, s->row_cap);
            s->mode = DS_DROP;
            return;
        }
        int take = (len - off < room) ? (len - off) : room;
        memcpy(s->row + s->row_len, data + off, take);
        s->row_len += take;
        off += take;
        ds_flush_rows(s);
    }
}

// ===================== URF (UNIRAST) 流式解码 =====================
// 容器布局（依据 OpenPrinting/Apple 实现逆向，参考 IppPrinter UrfRasterConverter）：
//   文件头 12B："UNIRAST"+0x00 + 4B 大端页数（0=未知，读到 EOF）
//   每页：32B 页头（[0]=每像素位数 1/8/24，[1]=色彩空间 0=sGray/1=sRGB，
//         +12=W +16=H +20=dpi，均 4B 大端），其后为行数据。
//   行编码：首字节 repeat（本行重复 repeat+1 次），行内按【像素】PackBits：
//     命令 <0x80：下一像素重复 (cmd+1) 次
//     命令 =0x80：下一像素填满行尾
//     命令 >0x80：字面量 (257-cmd) 个像素
//   1bpp 时每像素占 1 字节（未打包，值 0/1），需重新打包为 PCL 的 MSB-first 位行。

// ds_bayer4 抖动表与 PWG 抖动函数共用，定义见上方（doc_sink_t 之后）。

// 源行解码完成：转 1bit 打包行，按重复份数发出
static void ds_urf_line_done(doc_sink_t *s)
{
    memset(s->scan, 0, s->bpl);
    for (uint32_t x = 0; x < s->W && (int)(x >> 3) < s->bpl; x++) {
        uint16_t thr = (uint16_t)(ds_bayer4[(s->urow & 3) * 4 + (x & 3)] * 17);
        uint8_t bit;
        if (s->ubpp == 1) {
            bit = s->uline[x] ? 1 : 0;
        } else if (s->ubpp == 8) {
            bit = ds_dither_bit(s->uline[x], thr);
        } else {
            const uint8_t *p = s->uline + x * 3;
            uint32_t lum = ((uint32_t)p[0] * 299 + p[1] * 587 + p[2] * 114) / 1000;
            bit = ds_dither_bit((uint16_t)lum, thr);
        }
        if (bit) s->scan[x >> 3] |= (uint8_t)(0x80u >> (x & 7));
    }
    while (s->urep_left > 0 && s->rows_left > 0) {
        ds_emit_row_600(s, s->scan, s->bpl);
        s->rows_left--; s->urow++; s->urep_left--;
    }
    s->uline_len = 0;
    s->urep_left = 0;
    if (s->rows_left == 0) {
        // 本页完成：结束光栅出纸；若还有下一页则回到页头阶段
        ds_emit_end(s);
        s->upage_idx++;
        if (s->upages == 0 || s->upage_idx < s->upages) {
            s->uphase = U_PHDR; s->uacc_len = 0; s->ustate = US_REP;
        } else {
            s->uphase = U_DONE;
        }
        return;
    }
    s->ustate = US_REP;
}

// 行内字节状态机：每喂 1 字节推进一次
static void ds_urf_byte(doc_sink_t *s, uint8_t b)
{
    switch (s->ustate) {
    case US_REP:
        s->urep_left = (int)b + 1;
        s->uline_len = 0;
        s->ustate = US_CMD;
        return;
    case US_CMD:
        s->upix_n = 0;
        if (b == 0x80)      { s->ustate = US_FILL; }
        else if (b < 0x80)  { s->uop_pix = (int)b + 1; s->ustate = US_PIX; }
        else                { s->uop_lit = 257 - (int)b; s->ustate = US_LIT; }
        return;
    default:
        break;                      // US_PIX / US_LIT / US_FILL：收集像素字节
    }
    s->upix[s->upix_n++] = b;
    if (s->upix_n < (int)s->ubppb) return;
    s->upix_n = 0;
    bool full = false;
    switch (s->ustate) {
    case US_PIX:
        while (s->uop_pix > 0 && s->uline_len < (int)s->usrc_bpl) {
            memcpy(s->uline + s->uline_len, s->upix, s->ubppb);
            s->uline_len += (int)s->ubppb;
            s->uop_pix--;
        }
        s->uop_pix = 0;             // 异常流（重复超出行宽）：丢弃剩余计数
        s->ustate = US_CMD;
        full = (s->uline_len >= (int)s->usrc_bpl);
        break;
    case US_LIT:
        if (s->uline_len + (int)s->ubppb <= (int)s->usrc_bpl) {
            memcpy(s->uline + s->uline_len, s->upix, s->ubppb);
            s->uline_len += (int)s->ubppb;
        }                           // 超行宽的像素：继续消耗保持对齐，但不写入
        if (--s->uop_lit == 0) s->ustate = US_CMD;
        full = (s->uline_len >= (int)s->usrc_bpl);
        break;
    case US_FILL:
        while (s->uline_len < (int)s->usrc_bpl) {
            memcpy(s->uline + s->uline_len, s->upix, s->ubppb);
            s->uline_len += (int)s->ubppb;
        }
        s->ustate = US_CMD;
        full = true;
        break;
    }
    if (full) ds_urf_line_done(s);
}

// URF 文档体分块喂入（流式：任意分块边界均正确）
static void ds_urf_feed(doc_sink_t *s, const uint8_t *data, int len)
{
    int off = 0;
    while (off < len) {
        if (s->mode != DS_URF) return;
        switch (s->uphase) {
        case U_HDR: {
            int need = 12 - s->uacc_len;
            int take = (len - off < need) ? (len - off) : need;
            memcpy(s->uacc + s->uacc_len, data + off, take);
            s->uacc_len += take; off += take;
            if (s->uacc_len < 12) return;
            if (memcmp(s->uacc, "UNIRAST", 7) != 0 || s->uacc[7] != 0x00) {
                ESP_LOGW(TAG, "URF magic 不符，放弃转换，丢弃作业");
                s->mode = DS_DROP; return;
            }
            s->upages = ds_be32(s->uacc + 8);
            s->upage_idx = 0;
            s->uphase = U_PHDR; s->uacc_len = 0;
            break;
        }
        case U_PHDR: {
            int need = 32 - s->uacc_len;
            int take = (len - off < need) ? (len - off) : need;
            memcpy(s->uacc + s->uacc_len, data + off, take);
            s->uacc_len += take; off += take;
            if (s->uacc_len < 32) return;
            uint32_t bpp = s->uacc[0], cs = s->uacc[1];
            uint32_t W = ds_be32(s->uacc + 12);
            uint32_t H = ds_be32(s->uacc + 16);
            uint32_t dpi = ds_be32(s->uacc + 20);
            if ((bpp != 1 && bpp != 8 && bpp != 24) || cs > 1 ||
                W == 0 || W > 10000 || H == 0 || H > 10000) {
                ESP_LOGW(TAG, "URF 页头非法(bpp=%u cs=%u W=%u H=%u)，放弃转换，丢弃作业",
                         (unsigned)bpp, (unsigned)cs, (unsigned)W, (unsigned)H);
                s->mode = DS_DROP; return;
            }
            s->ubpp = bpp;
            s->ubppb = (bpp + 7) / 8;
            s->usrc_bpl = W * s->ubppb;
            s->W = W; s->H = H;
            s->bpl = (int)((W + 7) / 8);
            s->out_bpl = s->bpl;
            // 【V1.1】URF 的 32B 页头不含纸张尺寸，传 0 走 ds_pick_paper 的
            // 「无尺寸」兜底（A4）。300dpi 时仍命中 V1.0 基准路径。
            ds_setup_geometry(s, W, H, 0, 0, dpi);
            s->media = 0;           // URF 默认 A4
            free(s->uline); free(s->scan); free(s->rle); free(s->wide);
            s->uline = malloc(s->usrc_bpl);
            s->scan = malloc(s->bpl);
            s->wide = malloc(s->wide_bpl);
            // rle 必须容纳【放大后】的行，否则 600dpi 宽行会堆溢出
            s->rle = malloc((size_t)s->wide_bpl * 2 + 16);
            if (!s->uline || !s->scan || !s->rle || !s->wide) {
                ESP_LOGW(TAG, "URF 转换缓冲分配失败，放弃转换，丢弃作业");
                free(s->uline); free(s->scan); free(s->rle); free(s->wide);
                s->uline = NULL; s->scan = NULL; s->rle = NULL; s->wide = NULL;
                s->mode = DS_DROP; return;
            }
            s->rows_left = (int)H;
            s->urow = 0; s->urep_left = 0; s->uline_len = 0;
            s->ustate = US_REP;
            s->committed = true;
            ds_emit_header(s);
            s->uphase = U_ROWS;
            break;
        }
        case U_ROWS:
            ds_urf_byte(s, data[off++]);
            break;
        default:                    // U_DONE
            return;                 // 页数已满：剩余字节静默丢弃
        }
    }
}

static void doc_sink_feed(doc_sink_t *s, const uint8_t *data, int len)
{
    if (len <= 0) return;
    if (s->mode == DS_DROP) return;            // 已放弃的作业：后续字节全部静默丢弃
    if (s->mode == DS_PASS) {
        // 未带 document-format 时按数据 magic 识别：PWG / URF 仍尝试转换
        if (!s->hdr && !s->committed && len >= 4 &&
            data[0]=='R' && data[1]=='a' && data[2]=='S' && data[3]=='2') {
            s->mode = DS_PWG; s->hdr_cap = 4 + 1796 + 32; s->hdr = malloc(s->hdr_cap); s->hdr_len = 0;
            if (!s->hdr) { s->mode = DS_DROP; return; }
        } else if (!s->committed && len >= 8 &&
                   memcmp(data, "UNIRAST", 7) == 0 && data[7] == 0x00) {
            s->mode = DS_URF; s->uphase = U_HDR; s->uacc_len = 0;
        } else if (!s->committed && len >= 4 &&
                   (memcmp(data, "%PDF", 4) == 0 ||
                    (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF))) {
            // 客户端未按协商格式提交，仍发 PDF/JPEG 裸流（或把 PDF 塞进
            // application/octet-stream）。ESP32 无法渲染，明确丢弃并告警，
            // 绝不把非 PCL3GUI 字节灌进 DJ2130（否则打印机静默拒收、界面却
            // 因 IPP 返回 completed 而显示「打印成功」，即「能退出但无输出」）。
            ESP_LOGW(TAG, "收到 PDF/JPEG 裸流但桥无法渲染，丢弃作业（请改用 image/pwg-raster 提交）");
            s->mode = DS_DROP;
            return;
        } else {
            ds_enq(s, data, len);
            return;
        }
    }
    if (s->mode == DS_URF) {
        ds_urf_feed(s, data, len);
        return;
    }
    // ---- DS_PWG ----
    if (!s->committed) {
        int need = s->hdr_cap - s->hdr_len;
        int take = (len < need) ? len : need;
        memcpy(s->hdr + s->hdr_len, data, take);
        s->hdr_len += take;
        if (s->hdr_len < s->hdr_cap) return;   // 等齐头部
        // 解析并校验头部
        if (!(s->hdr[0]=='R' && s->hdr[1]=='a' && s->hdr[2]=='S' && s->hdr[3]=='2')) {
            ESP_LOGW(TAG, "PWG magic 不符，放弃转换，丢弃作业");
            job_extra("hdr=FAIL:magic;");
            free(s->hdr); s->hdr = NULL; s->mode = DS_DROP; return;
        }
        // 按字段自洽性探测 1796 字节 CUPS 页头的真实起点：标准要求 base=4，
        // 但 Mopria 的头是 "RaS2PwgRaster\0\0\0..."，厂商签名可能使页头整体后移。
        // 【判据必须接受 1/8/24bpp】实测 Mopria 单色模式提交的是 8bpp sGray
        // （W=2480 H=3507 bpp=8 bpl=2480），旧判据写死 bp==1 会把整页判为非法
        // 而 DS_DROP，正是「355978 字节全收到、USB 零输出」的根因。
        int base = -1;
        uint32_t sel_bpp = 0;
        for (int cand = 0; cand <= 32; cand += 4) {
            const uint8_t *h = s->hdr + 4 + cand;
            if (h + 396 > s->hdr + s->hdr_cap) break;
            uint32_t w  = ds_be32(h + 372);
            uint32_t hh = ds_be32(h + 376);
            uint32_t bp = ds_be32(h + 388);
            int pl = (int)ds_be32(h + 392);
            int ex = -1;
            if (bp == 1)       ex = (int)((w + 7) / 8);
            else if (bp == 8)  ex = (int)w;
            else if (bp == 24) ex = (int)w * 3;
            if (ex < 0 || w == 0 || w > 10000 || hh == 0 || hh > 10000 ||
                pl < ex || pl > ex + 64 || pl > 8192) continue;
            base = 4 + cand; sel_bpp = bp; break;
        }
        if (base < 0) {
            // 把标准偏移读到的原值一并记录：/status 里可直接区分「页头布局不同」
            // 与「提交了桥不支持的位深」这两种完全不同的失败原因。
            uint32_t w0 = ds_be32(s->hdr + 4 + 372), h0 = ds_be32(s->hdr + 4 + 376);
            uint32_t b0 = ds_be32(s->hdr + 4 + 388);
            int p0 = (int)ds_be32(s->hdr + 4 + 392);
            ESP_LOGW(TAG, "PWG 页头不自洽或位深不支持(W=%u H=%u bpp=%u bpl=%d)，放弃转换",
                     (unsigned)w0, (unsigned)h0, (unsigned)b0, p0);
            job_extra("hdr=FAIL:W=%u,H=%u,bpp=%u,bpl=%d;",
                      (unsigned)w0, (unsigned)h0, (unsigned)b0, p0);
            free(s->hdr); s->hdr = NULL; s->mode = DS_DROP; return;
        }
        const uint8_t *h = s->hdr + base;
        s->W = ds_be32(h + 372);
        s->H = ds_be32(h + 376);
        s->bpl = (int)ds_be32(h + 392);        // 源行字节数（行解码目标）
        s->pbpp = sel_bpp;
        // PWG 5102.4 §4.4：行内 RLE 以「颜色值」为单位，24bpp 时一个颜色值 3 字节。
        s->csz = (sel_bpp == 24) ? 3 : 1;
        s->out_bpl = (int)((s->W + 7) / 8);   // 输出 1bpp 位行字节数
        s->prow = 0;
        s->xdpi = ds_be32(h + 276);
        uint32_t wpts = ds_be32(h + 352);
        job_extra("hdr=OK:base=%d,W=%u,H=%u,bpp=%u,bpl=%d,out=%d,dpi=%u;"
                  "pwgmode=%d,csz=%d,comp=%u;",
                  base, (unsigned)s->W, (unsigned)s->H, (unsigned)s->pbpp,
                  (int)s->bpl, s->out_bpl, (unsigned)s->xdpi,
                  s_pwg_mode, s->csz, (unsigned)ds_be32(h + 404));
        uint32_t hpts = ds_be32(h + 356);
        // 【V1.1】按页头 (PageSize pt, HWResolution) 统一计算缩放、纸型与打印范围。
        // 300dpi + A4/Letter 是 V1.0 全部实机验收形态，ds_setup_geometry 会置
        // adapt=false，下面这句诊断与输出字节流都保持 V1.0 原样。
        ds_setup_geometry(s, s->W, s->H, wpts, hpts, s->xdpi);
        job_extra("out=%ddpi,x%d,y%d,W%u->%d;", s->dpi, s->xscale, s->yscale,
                  (unsigned)s->W, s->adapt ? s->out_w : (s->wide_bpl * 8));
        // V1.2：把 A4 锁定态写进诊断串，便于从 /status 直接判断本次作业
        // 是按输入纸型转换（lock=0）还是被强制成 A4（lock=1）。
        job_extra("lock=%d;", s_media_lock);
        if (s->adapt)
            job_extra("v11:paper=%ux%upt,code=%d,px=%dx%d,sc=%d/%d,pad=%d;",
                      (unsigned)wpts, (unsigned)hpts, s->media_code,
                      s->paper_w, s->paper_h, s->x_num, s->x_den, s->pad_top);
        s->scan = malloc(s->bpl);
        s->wide = malloc(s->wide_bpl);
        s->rle  = malloc((size_t)s->wide_bpl * 2 + 16);  // rle 按放大后行宽分配
        // 【关键】PackBits 编码器可把每个像素写成独立字面量段，一行压缩数据
        // 最坏约 2*bpl 字节。旧值 bpl+64（8bpp Letter: 2550+64=2614）只比
        // 常规最坏值 2570 多 44B；Mopria 测试页中段的照片/渐变行一旦使用
        // 短字面量段（或夹带 0x80 no-op）就超出，触发「行缓冲满」误判 →
        // DS_DROP → 后续全部数据静默丢弃 → 只剩页顶若干行（实测
        // rows=107/3300，用户看到「A4 顶部一条黑条」）。按 2*bpl+256 留足。
        s->row_cap = (int)s->bpl * 2 + 256;
        s->row = malloc(s->row_cap);
        if (!s->scan || !s->rle || !s->row || !s->wide) {
            ESP_LOGW(TAG, "PWG 转换缓冲分配失败，放弃转换，丢弃作业");
            free(s->scan); free(s->rle); free(s->row); free(s->wide);
            s->scan = NULL; s->rle = NULL; s->row = NULL; s->wide = NULL;
            free(s->hdr); s->hdr = NULL; s->mode = DS_DROP; return;
        }
        s->row_len = 0;
        s->rows_left = (int)s->H;
        s->committed = true;
        ds_emit_header(s);
        // 页头之后的字节必须按原顺序喂回行解码器：hdr_cap 比标准头多留了 32 字节，
        // 其中已是真实压缩行数据；若页头起点后移（base>4），hdr 尾部还包含页头的
        // 最后几字节，跳过它们才能对齐第一行 PackBits 数据。
        int doc_start = base + 1796;
        int tail_in_hdr = s->hdr_len - doc_start;
        if (tail_in_hdr > 0) ds_feed_rows(s, s->hdr + doc_start, tail_in_hdr);
        free(s->hdr); s->hdr = NULL;
        if (len > take) ds_feed_rows(s, data + take, len - take);
        return;
    }
    // committed：分块累积压缩行并即时解码发送
    ds_feed_rows(s, data, len);
}

static void doc_sink_end(doc_sink_t *s)
{
    if (s->committed) {
        // 每个转换作业留一条可观测结论：成功了多少行、是否中途放弃。
        const char *kind = (s->mode == DS_URF) ? "URF" : "PWG";
        unsigned done = (unsigned)((int)s->H - s->rows_left);
        if (s->mode == DS_PWG && s->pages_done > 0)
            job_extra("pages=%d;", s->pages_done);
        // 残留未解字节 + 最终 mode：区分「源数据耗尽」与「行缓冲满导致放弃」。
        job_extra("rowbuf=%d;mode=%d;rep=%u/%u;", s->row_len, s->mode,
                  s->rep_lines, s->rep_cmds);
        job_extra("rows=%u/%u;%s", done, (unsigned)s->H,
                  (s->mode == DS_DROP || s->rows_left > 0) ? "convert=INCOMPLETE;" : "convert=OK;");
        // V1.1 汇总：仅自适应作业追加，V1.0 基准作业的诊断串保持逐字节不变。
        if (s->adapt)
            job_extra("v11:range=%dx%d,scale=%d/%d,pad=%d,code=%d;",
                      s->out_w, s->target_h, s->x_num, s->x_den,
                      s->pad_top, s->media_code);
        if (s->mode == DS_DROP || s->rows_left > 0) {
            ESP_LOGW(TAG, "%s→PCL3GUI 未完整转换(W=%u H=%u dpi=%d 已发%u行 剩余%d行 mode=%d)",
                     kind, (unsigned)s->W, (unsigned)s->H, s->dpi, done, s->rows_left, s->mode);
        } else {
            ESP_LOGI(TAG, "%s→PCL3GUI 转换完成(W=%u H=%u dpi=%d media=%d 共%u行)",
                     kind, (unsigned)s->W, (unsigned)s->H, s->dpi, s->media, done);
        }
    }
    if (s->committed && s->rows_left > 0) {
        if (s->mode == DS_PWG && s->row_len > 0) ds_flush_rows(s);
        // 无论正常收尾还是中途放弃，只要已下发过 PCL 光栅头，就必须发
        // ESC*rB + 复位 + 走纸，避免 DJ2130 停在光栅模式等待后续数据。
        if (s->rows_left > 0 && s->started) ds_emit_end(s);
    }
    // PWG 正常收尾：每页已发过 ds_emit_page_end，这里只在整个作业末尾补一次
    // ESC E + UEL，避免 UEL 夹在页与页之间让打印机重置。
    if (s->mode == DS_PWG && s->pages_done > 0 && s->rows_left == 0)
        ds_emit_job_end(s);
    // 【攒批收尾】页尾命令（*rC / FF / ESC E / UEL）也在攒批缓冲里，
    // 必须在作业结束前全部送出，否则打印机会一直停在光栅模式不出纸。
    ds_batch_flush(s);
    job_extra("batch=%d/%d;enq_wait=%d;", s->batch_flushes, s->batch_items,
              s->enq_waits);
    if (s->obuf) { free(s->obuf); s->obuf = NULL; s->obuf_len = 0; }
    if (s->scan) { free(s->scan); s->scan = NULL; }
    if (s->wide) { free(s->wide); s->wide = NULL; }
    if (s->xmap) { free(s->xmap); s->xmap = NULL; }   // V1.1 像素映射表
    if (s->rle)  { free(s->rle);  s->rle = NULL; }
    if (s->row)  { free(s->row);  s->row = NULL; }
    if (s->hdr)  { free(s->hdr);  s->hdr = NULL; }
    if (s->nhdr) { free(s->nhdr); s->nhdr = NULL; }
    if (s->uline){ free(s->uline);s->uline = NULL; }
    ipp_server_out_end();   // 发布屏障：本作业输出流可被 /lastout 读取
}

// 把文档体从连接流入打印桥；先累积 IPP 属性段直到 0x03（属性丢弃），其后才是文档。
// 支持 Content-Length 与裸 IPP（读到关闭）两种结束方式。
static void stream_doc(int cli, int content_len, conn_reader_t *cr,
                       uint8_t *ipp, int ipp_len, uint16_t op)
{
    // 属性累积缓冲放堆上：8KB 放栈上会挤爆 ipp_task 的栈
    uint8_t *abuf = malloc(8192);
    if (!abuf) return;
    job_diag_t diag;
    job_diag_init(&diag, op);
    doc_sink_t sink;
    doc_sink_init(&sink);
    int alen = 0;
    bool found = false; int doc_off = 0;

    int take = (ipp_len > 8192) ? 8192 : ipp_len;
    if (take < 0) take = 0;
    memcpy(abuf, ipp, take); alen = take;
    cr->init_pos = cr->init_len;   // 首包已拷入 abuf，init 缓冲视作耗尽

    // 注意：不能简单扫描 0x03 字节——属性名/值内部也可能出现 0x03，
    // 必须按 IPP 属性结构（tag + 2字节名长 + 名 + 2字节值长 + 值）解析，
    // 否则 doc_off 会落在属性中间，导致后续 content_len 计算错误而挂死。
    int ds = find_doc_start(abuf, alen);
    if (ds >= 0) { found = true; doc_off = ds; }

    while (!found && alen < 8192) {
        uint8_t tmp[256];
        int r = crecv(cr, tmp, sizeof(tmp));
        if (r <= 0) break;
        for (int i = 0; i < r && alen < 8192; i++) {
            abuf[alen++] = tmp[i];
        }
        ds = find_doc_start(abuf, alen);
        if (ds >= 0) { found = true; doc_off = ds; }
    }

    if (!found) {
        ESP_LOGW(TAG, "未找到 IPP 属性段结束标记，放弃文档转发（避免向打印机灌协议字节）");
        doc_sink_end(&sink);      // 先收尾，让 rows=/convert= 进入本次诊断串
        job_diag_publish(&diag);
        free(abuf);
        return;
    }
    job_diag_set_fmt(&diag, abuf, doc_off);
    doc_sink_begin(&sink, diag.fmt);
    int doc_in_abuf = alen - doc_off;
    if (doc_in_abuf > 0) {
        job_diag_feed(&diag, abuf + doc_off, doc_in_abuf);
        doc_sink_feed(&sink, abuf + doc_off, doc_in_abuf);
    }

    // content_len 是整个 HTTP body 的长度（IPP 头 + 属性段 + 文档），
    // 而 alen 是已经从 body 中读出的字节数，因此剩余待读字节 = content_len - alen。
    // 注意不能用 content_len - doc_in_abuf：那会把属性段长度也算进待读文档，
    // 导致服务端等待一个客户端根本不会发送的字节数而一直阻塞。
    if (content_len >= 0) {
        int remaining = content_len - alen;
        uint8_t buf[512];
        while (remaining > 0) {
            int want = (remaining > (int)sizeof(buf)) ? (int)sizeof(buf) : remaining;
            int r = crecv(cr, buf, want);
            if (r <= 0) { job_extra("end=short:%d,left=%d;", r, remaining); break; }
            job_diag_feed(&diag, buf, r);
            doc_sink_feed(&sink, buf, r);
            remaining -= r;
        }
        if (remaining <= 0) job_extra("end=cl_ok;");
    } else {
        // 裸 IPP：无长度，读到连接关闭为止
        uint8_t buf[512];
        int r;
        while ((r = crecv(cr, buf, sizeof(buf))) > 0) {
            job_diag_feed(&diag, buf, r);
            doc_sink_feed(&sink, buf, r);
        }
        job_extra("end=eof;");
    }
    doc_sink_end(&sink);          // 先收尾，让 rows=/convert= 进入本次诊断串
    job_diag_publish(&diag);
    free(abuf);
}

// 解码 HTTP chunked 并把文档字节流入打印桥；同时截取 IPP 头部提取 op/reqid。
static int drain_chunk_size_line(conn_reader_t *cr, long *size_out)
{
    char line[48]; int li = 0;
    while (li < (int)sizeof(line) - 1) {
        uint8_t c; int r = crecv(cr, &c, 1); if (r <= 0) return -1;
        if (c == '\n') { line[li] = 0; goto done; }
        if (c != '\r') line[li++] = (char)c;
    }
    return -1;
done:
    char *semi = strchr(line, ';'); if (semi) *semi = 0;
    *size_out = strtol(line, NULL, 16);
    return 0;
}

static int decode_chunked(int cli, conn_reader_t *cr, uint16_t *op, uint32_t *reqid)
{
    // 属性累积缓冲放堆上：8KB 放在 8KB 任务栈上会立刻爆栈
    uint8_t *acc = malloc(8192);
    if (!acc) return -1;
    job_diag_t diag;
    job_diag_init(&diag, *op);   // chunked 首包可能还没有 IPP 头，后面补正 op
    doc_sink_t sink;
    doc_sink_init(&sink);
    int acc_len = 0;
    bool attrs_done = false;
    long size;
    int chunks = 0;
    bool ended = false;
    while (drain_chunk_size_line(cr, &size) == 0) {
        if (size <= 0) { job_extra("end=term,chunks=%d;", chunks); ended = true; break; }  // 正常终止块
        chunks++;
        long rem = size;
        while (rem > 0) {
            uint8_t buf[512];
            int want = (rem > (int)sizeof(buf)) ? (int)sizeof(buf) : (int)rem;
            int r = crecv(cr, buf, want);
            if (r <= 0) {
                job_extra("end=err_data:%d,chunks=%d;", r, chunks);
                doc_sink_end(&sink); job_diag_publish(&diag); free(acc); return -1;
            }
            rem -= r;
            if (!attrs_done) {
                int take = (acc_len + r <= 8192) ? r : (8192 - acc_len);
                if (take > 0) { memcpy(acc + acc_len, buf, take); acc_len += take; }
                if (acc_len >= 8) {
                    uint16_t o = (acc[2] << 8) | acc[3];
                    // 【2026-11-06】经 80 端口代理的 chunked 流同样可能带 2 字节
                    // 前缀，使 op 读成 0x0101。不能移动 cr.init_pos（会破坏
                    // chunk-size 行的读取），改为只在累积缓冲内对齐视图。
                    int sync = 0;
                    if (!ipp_op_is_known(o)) {
                        int lim = acc_len < 64 ? acc_len : 64;
                        for (int k = 1; k + 7 < lim; k++) {
                            if (acc[k] != 0x01 || acc[k + 1] != 0x01) continue;
                            uint16_t cand = (uint16_t)((acc[k + 2] << 8) | acc[k + 3]);
                            if (!ipp_op_is_known(cand)) continue;
                            sync = k; o = cand;
                            ESP_LOGW(TAG, "[IPP] chunked 请求头错位 %d 字节，已对齐 op=0x%04X", k, o);
                            break;
                        }
                    }
                    if (sync) s_chunk_sync = sync;
                    uint8_t *aligned = acc + sync;
                    int aligned_len = acc_len - sync;
                    uint32_t rid = 0;
                    if (aligned_len >= 8)
                        rid = (aligned[4] << 24) | (aligned[5] << 16) | (aligned[6] << 8) | aligned[7];
                    *op = o; *reqid = rid;
                    // 按 IPP 属性结构定位文档起点，不能扫描 0x03 字节
                    int d = find_doc_start(aligned, aligned_len);
                    if (d >= 0) {
                        // 【V1.2.2】chunked 请求的 IPP 属性段完整留在 acc 里，
                        // d 即文档起点；此处抓 job template（media 等）供 /status 诊断。
                        if (o == IPP_OP_PRINT_JOB || o == IPP_OP_SEND_DOCUMENT)
                            ipp_capture_job_attrs(aligned, d);
                        attrs_done = true;
                        diag.op = o;
                        job_diag_set_fmt(&diag, aligned, d);
                        doc_sink_begin(&sink, diag.fmt);
                        int doc_off = sync + d;
                        if (doc_off < acc_len) {
                            job_diag_feed(&diag, acc + doc_off, acc_len - doc_off);
                            doc_sink_feed(&sink, acc + doc_off, acc_len - doc_off);
                        }
                    }
                }
                if (!attrs_done && acc_len >= 8192) {
                    attrs_done = true;   // 极端：属性超长，强制转流式
                }
                if (take < r) {
                    job_diag_feed(&diag, buf + take, r - take);
                    doc_sink_feed(&sink, buf + take, r - take);
                }
            } else {
                job_diag_feed(&diag, buf, r);
                doc_sink_feed(&sink, buf, r);
            }
        }
        uint8_t crlf[2];
        int cn = crecv(cr, crlf, 2);
        if (cn < 2) {   // 块后 CRLF：不足 2 字节仅表示 TCP 拆包，需读满而非放弃整个作业
            while (cn > 0 && cn < 2) {
                int rn = crecv(cr, crlf + cn, 2 - cn);
                if (rn <= 0) break;
                cn += rn;
            }
            if (cn < 2) {
                job_extra("end=err_crlf:%d,chunks=%d;", cn, chunks);
                doc_sink_end(&sink); job_diag_publish(&diag); free(acc); return -1;
            }
        }
    }
    if (!ended) job_extra("end=err_sizeline,chunks=%d;", chunks);
    // 可选 trailer：可读则读掉，不强制解析；避免残留数据影响后续连接复用
    uint8_t skip[64]; int total = 0;
    while (total < (int)sizeof(skip) && sock_readable(cli, 50)) {
        int r = crecv(cr, skip + total, sizeof(skip) - total);
        if (r <= 0) break;
        total += r;
    }
    doc_sink_end(&sink);
    job_diag_publish(&diag);
    free(acc);
    return 0;
}

// 【分阶段接收超时】固定 6 个工作线程，一个连接占一个线程。Android 打印服务、
// 浏览器状态页轮询常留下「只写了半个 HTTP 头就挂住」的半开连接；旧版统一
// 30s SO_RCVTIMEO 让每个半开连接独占线程 30s，6 个线程全被占满后新的
// Get-Printer-Attributes / Print-Job 只能排队，客户端即表现为「通信中断 /
// 打印机连接异常」。实测：8 个半开连接 → 正常 IPP 请求 4s 超时；关掉半开连接
// 后 0.08s 立即恢复。ping 仍通、HTTP 响应头能回但 body 卡住，也由此解释：
// 并非 Wi-Fi 掉线，而是应用连接被耗尽。
// 因此：等待「请求头补全」阶段用短超时快速回收；一旦头完整（或为裸 IPP），
// 立即恢复长超时，保证 Mopria 收到 100 Continue 后渲染整页、chunked 作业
// 分块间隔等慢速场景不被误判断流。刻意不增加线程数，避免抬高内存占用。
#define IPP_HDR_RCV_TIMEOUT_S   5
#define IPP_DATA_RCV_TIMEOUT_S  30

static void handle_client(int cli)
{
    // 阶段一：只等请求头，短超时，快速回收半开/僵死连接
    struct timeval tv = { .tv_sec = IPP_HDR_RCV_TIMEOUT_S, .tv_usec = 0 };
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    // 发送超时：lwIP 默认 SO_SNDTIMEO=0（无限等待）。大应答在 pbuf 紧张时
    // 会让 send() 永久阻塞、占死工作线程，必须给一个有限上界。
    struct timeval snd_tv = { .tv_sec = IPP_SND_TIMEOUT_S, .tv_usec = 0 };
    setsockopt(cli, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

    // 本连接落到哪张网卡，响应里的所有 URI 就用哪个 IP（AP/LAN 各自可达）
    char local_ip[16];
    conn_local_ip(cli, local_ip, sizeof(local_ip));

    // 记录对端 IP 供 ipp_http 诊断：区分手机 Mopria 与 PC 验证脚本发起的请求。
    char peer_ip[16] = "-";
    {
        struct sockaddr_in pa; socklen_t pl = sizeof(pa);
        if (getpeername(cli, (struct sockaddr *)&pa, &pl) == 0 && pa.sin_family == AF_INET)
            inet_ntop(AF_INET, &pa.sin_addr, peer_ip, sizeof(peer_ip));
    }

    // 大缓冲放堆上：head/hdrbuf/resp 合计约 14KB，放在 8KB 任务栈上必爆栈，
    // 表现为客户端收到畸形短响应或连接被直接关闭。
    uint8_t *head = malloc(8192);
    if (!head) { close(cli); return; }
    int n = recv(cli, head, 8192, 0);
    if (n <= 0) { free(head); close(cli); return; }

    // 解析 HTTP 请求首行（method / path / version）来识别 HTTP 请求。
    // 旧实现只按前两个字节认 PO/GE/HT/HE：OPTIONS 完全识别不到（被当成裸 IPP，
    // 回一段二进制 IPP 报文），而 GET/HEAD 虽被识别，却因没有请求体会卡在下面
    // 等 body 的 recv 上直到 30s 超时、然后直接关闭连接且不回任何 HTTP 响应。
    // Android/WPS/Mopria/HP 打印服务正是先用 GET/OPTIONS/HEAD 探测 631 端点，
    // 收不到合法 HTTP 响应就判定「不支持IPP协议」。
    char first_line[160] = {0};
    {
        int fl = 0;
        while (fl < (int)sizeof(first_line) - 1 && fl < n &&
               head[fl] != '\r' && head[fl] != '\n') {
            first_line[fl] = (char)head[fl]; fl++;
        }
    }
    bool http_mode = (stristr(first_line, "HTTP/1.") != NULL);
    char method[16] = {0};
    char path[128] = {0};
    if (http_mode) {
        int i = 0;
        while (i < (int)sizeof(method) - 1 && first_line[i] && first_line[i] != ' ') {
            method[i] = (char)toupper((unsigned char)first_line[i]); i++;
        }
        const char *sp = strchr(first_line, ' ');
        if (sp) {
            const char *ps = sp + 1;
            const char *pe = strchr(ps, ' ');
            int pl = pe ? (int)(pe - ps) : (int)strlen(ps);
            if (pl > (int)sizeof(path) - 1) pl = (int)sizeof(path) - 1;
            memcpy(path, ps, pl);
        }
    }

    char *hend = NULL;
    for (int i = 0; i + 3 < n; i++) {
        if (head[i]=='\r' && head[i+1]=='\n' && head[i+2]=='\r' && head[i+3]=='\n') { hend = (char*)&head[i+4]; break; }
    }
    if (http_mode && !hend) {
        int got = n;
        while (got < 8192 - 4) {
            int r = recv(cli, head + got, 8192 - got, 0);
            if (r <= 0) break;
            got += r;
            for (int i = 0; i + 3 < got; i++) {
                if (head[i]=='\r' && head[i+1]=='\n' && head[i+2]=='\r' && head[i+3]=='\n') { hend = (char*)&head[i+4]; break; }
            }
            if (hend) break;
        }
        n = got;
    }
    if (http_mode && !hend) {
        ESP_LOGW(TAG, "[连接] 请求头未收完整（半开连接），已回收工作线程");
        free(head); close(cli); return;
    }

    // 阶段二：请求头已完整（或为裸 IPP）。后续 IPP 头、Expect:100-continue
    // 之后才发来的 body、chunked 文档流都可能因手机端渲染整页 / 网络抖动而
    // 停顿，恢复长超时，避免把真实打印作业误判为断流。
    struct timeval data_tv = { .tv_sec = IPP_DATA_RCV_TIMEOUT_S, .tv_usec = 0 };
    setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &data_tv, sizeof(data_tv));

    int content_len = -1;
    bool chunked = false, expect_100 = false;
    char fwd_ip[16] = {0};
    if (http_mode && hend) {
        int hdr_len = (int)(hend - (char*)head);
        char *hdrbuf = malloc(4096);
        if (!hdrbuf) { free(head); close(cli); return; }
        int hl = (hdr_len < 4095) ? hdr_len : 4095;
        memcpy(hdrbuf, head, hl); hdrbuf[hl] = 0;
        char *cl = stristr(hdrbuf, "Content-Length:"); if (cl) content_len = atoi(cl + 15);
        char *te = stristr(hdrbuf, "Transfer-Encoding:"); if (te && stristr(te, "chunked")) chunked = true;
        char *ex = stristr(hdrbuf, "Expect:"); if (ex && stristr(ex, "100-continue")) expect_100 = true;
        // 端口 80 反向代理（net_print.c）转发 IPP 请求时注入本头，告知真正的本机
        // 接口 IP；否则代理经 127.0.0.1 连接，conn_local_ip 会得到不可达的 127.0.0.1。
        // 优先采用该值构造 printer-uri / job-uri，保证客户端可回连。
        char *fp = stristr(hdrbuf, "X-Esp32-Local-Ip:");
        if (fp) {
            fp += 17;
            while (*fp == ' ' || *fp == '\t') fp++;
            int k = 0;
            while (*fp && *fp != '\r' && *fp != '\n' && k < 15) fwd_ip[k++] = *fp++;
            fwd_ip[k] = 0;
        }
        free(hdrbuf);
    }

    // Expect: 100-continue 必须在【任何可能阻塞等待 body 的 recv 之前】发出。
    // 旧实现放在解析 IPP op 之后：非 chunked 请求若首包只有 HTTP 头，固件会
    // 在「再 recv 一次以凑齐 8 字节 IPP 头」处阻塞等 body，而客户端坚持等
    // 100 Continue —— 双方互等直到客户端超时自行发 body，Android Mopria /
    // Windows 即表现为「通信中断」。实测：header 单独发出后 2s 内收不到任何
    // 字节，body 一发才连着 200 OK 一起回来。
    if (expect_100) {
        send(cli, "HTTP/1.1 100 Continue\r\n\r\n", 25, 0);
    }

    // 若来自 loopback 且携带代理注入的接口 IP，覆盖 local_ip，保证 URI 可达。
    // 仅接受合法点分 IPv4（7~15 字符、仅含数字与 '.'），拒绝任何异常/垃圾值，
    // 避免把未初始化或畸形字节写进 printer-uri / job-uri 导致客户端拿到不可达地址。
    if (fwd_ip[0]) {
        size_t fl = strlen(fwd_ip);
        bool valid = (fl >= 7 && fl <= 15);
        for (size_t i = 0; valid && i < fl; i++) {
            char c = fwd_ip[i];
            valid = (c == '.' || (c >= '0' && c <= '9'));
        }
        int dots = 0;
        for (size_t i = 0; valid && i < fl; i++) if (fwd_ip[i] == '.') dots++;
        valid = valid && (dots == 3);
        if (valid) {
            strncpy(local_ip, fwd_ip, sizeof(local_ip) - 1);
            local_ip[sizeof(local_ip) - 1] = 0;
        }
    }

    // 记录本次请求的 HTTP 传输形态，随 ipp_last_job.extra 暴露到 /status：
    // Mopria 是 631 直连还是经 80 反代、Content-Length 还是 chunked、是否
    // Expect:100-continue —— 现场报「通信中断」时这是最关键的分辨信息。
    // 单作业场景下够用；并发连接时以最后一次赋值为准（诊断用途，不影响打印）。
    snprintf(s_job_http, sizeof(s_job_http), "http(cl=%d,chunked=%d,expect100=%d)",
             content_len, (int)chunked, (int)expect_100);
    s_via_proxy = (fwd_ip[0] != 0);

    // 非 POST 的 HTTP 探测：立即回合法 HTTP 响应并结束，绝不进入下面「等 body」逻辑。
    // 只有 POST 才承载 IPP 请求体，需要继续解析 op / reqid / 文档流。
    if (http_mode && strcmp(method, "POST") != 0) {
        handle_http_probe(cli, method, path, local_ip);
        free(head);
        close(cli);
        return;
    }

    conn_reader_t cr = { .cli = cli, .init = head, .init_len = n, .init_pos = http_mode ? (int)(hend - (char*)head) : 0 };

    // 已从 socket 读入的 HTTP 请求体字节数。close() 前必须按 Content-Length
    // 把剩余请求体全部读走，否则 lwIP 会因接收队列非空而发 RST，客户端会把
    // 已经收到的完整 IPP 应答一并丢弃（详见下方 drain 说明）。
    int hdr_len   = http_mode ? (int)(hend - (char*)head) : 0;
    int body_read = http_mode ? (n - hdr_len) : 0;
    if (body_read < 0) body_read = 0;

    uint8_t *ipp = http_mode ? (uint8_t*)hend : head;
    int ipp_len = http_mode ? (n - (int)(hend - (char*)head)) : n;
    uint16_t op = 0; uint32_t reqid = 0;
    // 诊断：保留重同步前的原始头部字节，便于取证客户端是否多带前缀。
    uint8_t *ipp_raw     = ipp;
    int      ipp_raw_len = ipp_len;
    int      ipp_resync  = 0;
    s_chunk_sync         = 0;

    // chunked 传输时，IPP 头在第一个 chunk 内，首包可能只有 HTTP 头。
    // 此时不能因 ipp_len < 8 直接断开——必须先读完 chunk 才能拿到 op/reqid。
    bool op_known = false;
    if (ipp_len >= 8) {
        op = (ipp[2] << 8) | ipp[3];
        reqid = (ipp[4] << 24) | (ipp[5] << 16) | (ipp[6] << 8) | ipp[7];
        op_known = true;
    } else if (!chunked) {
        // 非 chunked 且首包不足 8 字节：再等一次（可能是分片到达）
        if (ipp_len < 8192) {
            // 【缓冲越界修复】head 只有 8192 字节，写入偏移必须包含 HTTP 头长度，
            // 剩余空间也要扣掉头长度；旧写法用 8192 - ipp_len 会在客户端一次发来
            // 超大 body 时越界写坏堆（Expect:100-continue 场景下首包只有头）。
            int room = 8192 - hdr_len - ipp_len;
            int r = room > 0 ? recv(cli, head + hdr_len + ipp_len, room, 0) : 0;
            if (r > 0) {
                ipp_len += r;
                body_read += r;
                if (ipp_len >= 8) {
                    op = (ipp[2] << 8) | ipp[3];
                    reqid = (ipp[4] << 24) | (ipp[5] << 16) | (ipp[6] << 8) | ipp[7];
                    op_known = true;
                }
            }
        }
        if (!op_known) { free(head); close(cli); return; }
    }

    // 【2026-11-06 修复 Mopria「能发现但加不进去」】部分客户端在 IPP 报文前
    // 多带 1~2 字节前缀（\r\n / 长度字节），使 op 被读成 0x0101（即 IPP
    // version 1.1）而非 0x000B，进而走错应答分支，客户端取不到打印机属性。
    // 非 chunked 且 op 未知时，在首包前 64 字节内重新同步到标准 IPP 头。
    // chunked 请求由 decode_chunked() 自行从 chunk 数据里解 op，不在此处理，
    // 否则会破坏 chunk-size 行的读取位置。
    if (op_known && !chunked && !ipp_op_is_known(op)) {
        int lim = ipp_len < 64 ? ipp_len : 64;
        for (int k = 1; k + 7 < lim; k++) {
            if (ipp[k] != 0x01 || ipp[k + 1] != 0x01) continue;
            uint16_t cand = (uint16_t)((ipp[k + 2] << 8) | ipp[k + 3]);
            if (!ipp_op_is_known(cand)) continue;
            cr.init_pos += k;          // 后续 crecv 同步跳过前缀字节
            ipp        += k;
            ipp_len    -= k;
            ipp_resync  = k;
            op          = cand;
            reqid = (ipp[4] << 24) | (ipp[5] << 16) | (ipp[6] << 8) | ipp[7];
            ESP_LOGW(TAG, "[IPP] 请求头错位 %d 字节，已重新同步 op=0x%04X", k, op);
            break;
        }
    }

    if (!http_mode) {
        int ds = find_doc_start(ipp, ipp_len);
        if (ds < 0 && ipp_len < 8192) {
            int r = recv(cli, head + ipp_len, 8192 - ipp_len, 0);
            if (r > 0) ipp_len += r;
        }
    }

    // 100 Continue 已在读完 HTTP 头后立即发出（见上方），此处不再重复发送。

    // 【2026-11-07 修复 Mopria「能发现打印机，点击提示打印机目前无法使用」】
    // lwIP 在 close() 时若 socket 接收队列仍残留未读数据，会直接发 RST 而不是
    // FIN，客户端会把「已经收到、尚在缓冲里」的完整 IPP 应答一并丢弃。现场
    // Mopria 用 IPP/2.0 + Expect:100-continue + Content-Length:2155 发
    // Get-Printer-Attributes，旧实现能力查询分支不消费请求体就 close()，
    // 实测响应被截断在 1531B 后 ConnectionResetError，客户端连试 8 次判设备不可用。
    // 因此：非文档类操作在构造应答前，按 Content-Length 把剩余请求体读干净，
    // 保证 close() 时接收队列为空。文档流已由 stream_doc/decode_chunked 消费完，
    // 不能在此重复 drain。
    if (http_mode && !chunked && content_len > 0 &&
        op != IPP_OP_PRINT_JOB && op != IPP_OP_SEND_DOCUMENT) {
        int left = content_len - body_read;
        if (left > 0) {
            // drain 用短超时：客户端异常不发满 body 时不能占死工作线程 30s。
            struct timeval dtv = { .tv_sec = 2, .tv_usec = 0 };
            setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &dtv, sizeof(dtv));
            uint8_t sink[512];
            while (left > 0) {
                int want = left > (int)sizeof(sink) ? (int)sizeof(sink) : left;
                int r = recv(cli, (char*)sink, want, 0);
                if (r <= 0) break;
                left -= r;
            }
            struct timeval rtv = { .tv_sec = IPP_DATA_RCV_TIMEOUT_S, .tv_usec = 0 };
            setsockopt(cli, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
        }
    }

    // RFC 8011 §4.1.4.1：应答 version-number 应回显请求版本。Mopria 发 2.0，
    // 旧实现固定回 1.1 却又声明 ipp-versions-supported=1.1,2.0，严格客户端
    // 可能据此拒绝应答。仅接受 major=1/2 且 minor<=2 的合理版本，防止把错位字节
    // 或 chunk-size 行当成版本号。
    uint16_t req_ver = 0x0101;
    if (ipp_len >= 2) {
        uint8_t major = ipp[0], minor = ipp[1];
        if ((major == 1 || major == 2) && minor <= 2)
            req_ver = (uint16_t)((major << 8) | minor);
    }

    uint8_t *resp = malloc(4096);
    if (!resp) { free(head); close(cli); return; }
    ipp_pkt_t rp = { resp, 0, 4096, req_ver };
    int rl = 0;
    bool send_http = http_mode;

    if (op == IPP_OP_PRINT_JOB) {
        if (chunked) decode_chunked(cli, &cr, &op, &reqid);
        else stream_doc(cli, content_len, &cr, ipp, ipp_len, op);
        rl = build_job_attrs(&rp, reqid, 1, local_ip);
    } else if (op == IPP_OP_CREATE_JOB) {
        rl = build_create_job_response(&rp, reqid, 1, local_ip);
    } else if (op == IPP_OP_SEND_DOCUMENT) {
        if (chunked) decode_chunked(cli, &cr, &op, &reqid);
        else stream_doc(cli, content_len, &cr, ipp, ipp_len, op);
        rl = build_job_attrs(&rp, reqid, 1, local_ip);
    } else if (op == IPP_OP_GET_PRINTER_ATTRS || op == IPP_OP_CUPS_GET_PRINTERS) {
        // chunked 时 op 藏在 chunk 内，需要先解包才能知道是哪一类请求
        if (chunked) {
            decode_chunked(cli, &cr, &op, &reqid);
            if (op == IPP_OP_GET_PRINTER_ATTRS || op == IPP_OP_CUPS_GET_PRINTERS) {
                rl = build_printer_attrs(&rp, reqid, local_ip);
            } else if (op == IPP_OP_GET_JOBS) {
                rl = build_jobs(&rp, reqid);
            } else {
                rl = build_job_attrs(&rp, reqid, 1, local_ip);
            }
        } else {
            rl = build_printer_attrs(&rp, reqid, local_ip);
        }
    } else if (op == IPP_OP_GET_JOBS) {
        rl = build_jobs(&rp, reqid);
    } else if (op == IPP_OP_GET_JOB_ATTRS) {
        rl = build_job_attrs(&rp, reqid, 1, local_ip);
    } else if (op == IPP_OP_CANCEL_JOB) {
        rl = build_ok(&rp, reqid);
    } else if (chunked) {
        // op 未知（chunked 首包无 IPP 头）：先解包再决定应答
        decode_chunked(cli, &cr, &op, &reqid);
        if (op == IPP_OP_GET_PRINTER_ATTRS || op == IPP_OP_CUPS_GET_PRINTERS) {
            rl = build_printer_attrs(&rp, reqid, local_ip);
        } else if (op == IPP_OP_GET_JOBS) {
            rl = build_jobs(&rp, reqid);
        } else if (op == IPP_OP_CREATE_JOB) {
            rl = build_create_job_response(&rp, reqid, 1, local_ip);
        } else {
            rl = build_job_attrs(&rp, reqid, 1, local_ip);
        }
    } else {
        rl = build_ok(&rp, reqid);
    }

    // 记录本次连接最终解析到的 IPP 操作（诊断：HP Print Service / HP Smart 的握手行为）
    ipp_op_log(op);
    ipp_http_log(s_via_proxy ? "proxy80" : "direct631", peer_ip, method, path,
                 content_len, chunked, expect_100,
                 ipp_resync ? ipp_resync : (int)s_chunk_sync,
                 ipp_raw, ipp_raw_len, op);
    // 抓取 Get-Printer-Attributes 的 requested-attributes（诊断：HP 客户端缺什么属性）
    if (op == IPP_OP_GET_PRINTER_ATTRS || op == IPP_OP_CUPS_GET_PRINTERS) {
        ipp_capture_requested_attrs(ipp, ipp_len);
    } else if (!chunked && (op == IPP_OP_PRINT_JOB || op == IPP_OP_SEND_DOCUMENT)) {
        // 【V1.2.2】非 chunked Print-Job：IPP 属性段完整留在 ipp 缓冲里
        ipp_capture_job_attrs(ipp, ipp_len);
    }

    if (send_http) {
        char hdr[160];
        int hl = snprintf(hdr, sizeof(hdr),
            "HTTP/1.1 200 OK\r\nContent-Type: application/ipp\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", rl);
        // 属性应答补齐后约 2.1KB，单次 send() 在 LWIP 上可能短写；
        // 必须循环发完，否则客户端拿到被截断的 IPP 报文会判「打印机连接异常」。
        send_all(cli, hdr, hl);
        send_all(cli, (const char*)resp, rl);
    } else {
        send_all(cli, (const char*)resp, rl);
    }
    free(resp);
    free(head);
    close(cli);
}

// ---- IPP 并发连接：固定工作线程池 + 待处理队列 ----
// 【为什么废弃「每连接一个任务」】旧实现 accept 后为每个连接创建 16KB 栈任务，
// 且 listen backlog 只有 4。Android Mopria 在打印期间会并发开状态查询连接
// (Get-Printer-Attributes / Get-Job-Attributes)，实测并发 3/6/10 条时只有
// 2/3/4 条成功，其余收到 RST(WinError 10054)。客户端据此判「打印机通讯时出错」
// 并取消正在传输的 Print-Job —— 现场表现为作业只送到 ~154KB/99 行就被切断，
// 桥把收到的半页补发 FF 出纸，于是只印出页顶一条黑条。
// 现在：任务启动时一次性创建固定数量的工作任务（内存恒定），accept 只把 fd
// 投递到队列；即使瞬时并发超过工作任务数，也先排队，队列满时回明确 503
// 让客户端重试，绝不静默 close 成 RST。
#define IPP_WORKERS       6
#define IPP_ACCEPT_QUEUE  16
#define IPP_WORKER_STACK  8192     // handle_client 大缓冲均在堆上，栈实测 <2KB
#define IPP_BACKLOG       12

static QueueHandle_t s_ipp_accept_q = NULL;

static void ipp_conn_task(void *arg)
{
    int cli;
    while (xQueueReceive(s_ipp_accept_q, &cli, portMAX_DELAY) == pdTRUE) {
        handle_client(cli);        // handle_client 内部负责 close(cli)
    }
}

static void ipp_task(void *arg)
{
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) { ESP_LOGE(TAG, "IPP socket 创建失败"); vTaskDelete(NULL); return; }
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(IPP_PORT);
    if (bind(listen_fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "IPP 绑定 631 失败"); close(listen_fd); vTaskDelete(NULL); return;
    }
    listen(listen_fd, IPP_BACKLOG);

    s_ipp_accept_q = xQueueCreate(IPP_ACCEPT_QUEUE, sizeof(int));
    if (!s_ipp_accept_q) { ESP_LOGE(TAG, "IPP 接受队列创建失败"); close(listen_fd); vTaskDelete(NULL); return; }
    int made = 0;
    for (int i = 0; i < IPP_WORKERS; i++) {
        if (xTaskCreate(ipp_conn_task, "ipp_conn", IPP_WORKER_STACK, NULL, 4, NULL) == pdPASS) made++;
    }
    ESP_LOGI(TAG, "IPP 打印服务监听中 (端口 %d, backlog=%d, 工作任务=%d/%d)",
             IPP_PORT, IPP_BACKLOG, made, IPP_WORKERS);

    while (1) {
        int cli = accept(listen_fd, NULL, NULL);
        if (cli < 0) continue;
        // 队列满：给一个明确可重试的 HTTP 响应，避免客户端把 RST 当「通讯出错」
        if (xQueueSend(s_ipp_accept_q, &cli, pdMS_TO_TICKS(3000)) != pdTRUE) {
            static const char busy[] =
                "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n"
                "Retry-After: 1\r\nConnection: close\r\n\r\n";
            send(cli, busy, sizeof(busy) - 1, 0);
            close(cli);
            ESP_LOGW(TAG, "IPP 连接队列已满，回 503 让客户端重试");
        }
    }
}

esp_err_t ipp_server_start(void)
{
    BaseType_t ok = xTaskCreate(ipp_task, "ipp_task", 8192, NULL, 4, NULL);
    if (ok != pdPASS) { ESP_LOGE(TAG, "创建 IPP 任务失败"); return ESP_ERR_NO_MEM; }
    return ESP_OK;
}
