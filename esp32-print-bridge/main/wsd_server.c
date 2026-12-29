/*
 * wsd_server.c — WS-Discovery 发现 + 最小化 WSD 打印服务
 *
 * 1) 发现：在 AP/STA 双网卡上监听 UDP 239.255.255.250:3702，应答 Windows 的
 *    Probe/Resolve，并周期发送 Hello，使 Windows“添加打印机”向导能自动看到本设备。
 * 2) 元数据：HTTP GET /wsd/metadata 返回 WSD 设备元数据（含打印服务端点）。
 * 3) 打印：HTTP POST /wsd/print 实现尽力而为的 WSD 打印服务，把 SOAP 中的文档
 *    （base64 内联或 MTOM 二进制）提取后转发给打印桥(USB)。
 *
 * 注：WSD 打印服务为实验性实现，需在真实 Windows 上验证；即使它不可用，
 * 既有的 TCP/IP(RAW 9100)/IPP(631) 透传路径始终可用且最可靠。
 */
#include "wsd_server.h"
#include "print_bridge.h"
#include "wifi_manager.h"
#include "usb_printer_host.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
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

static const char *TAG = "wsd";

#define WSD_PORT       3702
#define WSD_GROUP      "239.255.255.250"
#define WSD_DEVICE_UUID "urn:uuid:8d4a1c2b-0000-1000-8000-0020ff66aa77"
#define WSD_ANON       "urn:uuid:00000000-0000-0000-0000-000000000000"

// 打印服务命名空间（WSD Print Service）
#define NS_PRINT       "http://schemas.microsoft.com/ws/2006/02/printing/print"
#define NS_PRINT_SVC   "http://schemas.microsoft.com/ws/2006/02/printing/PrintService"

static int s_fd = -1;
static uint32_t s_msg_counter = 0;

// 已加入多播组的网卡 IP（AP + STA）
static char s_joined[3][16];
static int  s_joined_n = 0;

// ---------------- 工具 ----------------
static void joined_add(const char *ip)
{
    if (!ip || !ip[0] || strcmp(ip, "0.0.0.0") == 0) return;
    for (int i = 0; i < s_joined_n; i++) if (strcmp(s_joined[i], ip) == 0) return;
    if (s_joined_n >= 3) return;
    ip4_addr_t group, ifaddr;
    group.addr = inet_addr(WSD_GROUP);
    ifaddr.addr = inet_addr(ip);
    err_t e = igmp_joingroup(&ifaddr, &group);
    ESP_LOGI(TAG, "IGMP 加入 %s (网卡 %s): %d", WSD_GROUP, ip, e);
    strncpy(s_joined[s_joined_n], ip, 15); s_joined[s_joined_n][15] = '\0';
    s_joined_n++;
}

static void joined_remove(const char *ip)
{
    for (int i = 0; i < s_joined_n; i++) {
        if (strcmp(s_joined[i], ip) == 0) {
            ip4_addr_t group, ifaddr;
            group.addr = inet_addr(WSD_GROUP);
            ifaddr.addr = inet_addr(ip);
            igmp_leavegroup(&ifaddr, &group);
            for (int j = i; j < s_joined_n - 1; j++) strcpy(s_joined[j], s_joined[j+1]);
            s_joined_n--;
            return;
        }
    }
}

void wsd_set_sta(const char *ip)
{
    if (ip && ip[0] && strcmp(ip, "0.0.0.0") != 0) joined_add(ip);
    else {
        const char *ap_ip = wifi_manager_get_ap_ip();
        for (int i = s_joined_n - 1; i >= 0; i--) {
            if (strcmp(s_joined[i], ap_ip) != 0) joined_remove(s_joined[i]);
        }
    }
}

// 在缓冲区中提取 <tag>...</tag> 之间的内容，返回长度（不含标签），未找到返回 -1
static int extract_tag(const char *buf, const char *tag, char *out, int out_cap)
{
    char open[64];
    snprintf(open, sizeof(open), "<%s>", tag);
    char close[64];
    snprintf(close, sizeof(close), "</%s>", tag);
    const char *s = strstr(buf, open);
    if (!s) return -1;
    s += strlen(open);
    const char *e = strstr(s, close);
    if (!e) return -1;
    int len = (int)(e - s);
    if (len >= out_cap) len = out_cap - 1;
    memcpy(out, s, len);
    out[len] = '\0';
    return len;
}

static const char *next_uuid(void)
{
    static char buf[64];
    s_msg_counter++;
    snprintf(buf, sizeof(buf), "urn:uuid:8d4a1c2b-0000-1000-8000-%012X",
             (unsigned int)(s_msg_counter & 0xFFFFFFFFu));
    return buf;
}

// 选择应答中使用的 XAddrs IP：优先与请求方同子网的网卡
static const char *choose_ip(const struct sockaddr_in *from)
{
    const char *ap  = wifi_manager_get_ap_ip();
    const char *sta = wifi_manager_get_sta_ip();
    if (ap && ap[0] && strcmp(ap, "0.0.0.0") != 0) {
        uint32_t fa = from->sin_addr.s_addr;
        uint32_t aa = inet_addr(ap);
        if (((fa ^ aa) & 0x00FFFFFFu) == 0) return ap;   // 来自热点侧
    }
    if (sta && sta[0]) return sta;                        // 来自局域网侧
    if (ap && ap[0]) return ap;
    return "0.0.0.0";
}

// ---------------- 报文构造 ----------------
static int build_envelope_head(char *b, int cap, const char *action, const char *relates_to)
{
    int n = snprintf(b, cap,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<s:Envelope xmlns:s=\"http://www.w3.org/2003/05/soap-envelope\" "
        "xmlns:wsa=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
        "xmlns:wsd=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
        "xmlns:wsdp=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
        "xmlns:wsx=\"http://schemas.xmlsoap.org/ws/2004/09/mex\" "
        "xmlns:wsp=\"%s\" xmlns:wsp_svc=\"%s\">"
        "<s:Header>"
        "<wsa:Action>%s</wsa:Action>"
        "<wsa:MessageID>%s</wsa:MessageID>",
        NS_PRINT, NS_PRINT_SVC, action, next_uuid());
    if (relates_to) {
        n += snprintf(b + n, cap - n, "<wsa:RelatesTo>%s</wsa:RelatesTo>", relates_to);
    }
    n += snprintf(b + n, cap - n,
        "<wsa:To>%s</wsa:To>"
        "</s:Header><s:Body>", WSD_ANON);
    return n;
}

static void send_unicast(const uint8_t *data, int len, const struct sockaddr_in *to)
{
    struct sockaddr_in dst = *to;
    sendto(s_fd, (const char *)data, len, 0, (struct sockaddr *)&dst, sizeof(dst));
}

static void send_hello(const char *if_ip)
{
    if (!if_ip || !if_ip[0] || strcmp(if_ip, "0.0.0.0") == 0) return;
    char body[900];
    int n = build_envelope_head(body, sizeof(body),
        "http://schemas.xmlsoap.org/ws/2005/04/discovery/Hello", NULL);
    n += snprintf(body + n, sizeof(body) - n,
        "<wsd:Hello>"
        "<wsa:EndpointReference><wsa:Address>%s</wsa:Address></wsa:EndpointReference>"
        "<wsd:Types>wsdp:Device wsp:PrintDevice</wsd:Types>"
        "<wsd:Scopes></wsd:Scopes>"
        "<wsd:XAddrs>http://%s:80/wsd/metadata</wsd:XAddrs>"
        "<wsd:MetadataVersion>1</wsd:MetadataVersion>"
        "</wsd:Hello></s:Body></s:Envelope>", WSD_DEVICE_UUID, if_ip);
    struct in_addr mif; mif.s_addr = inet_addr(if_ip);
    setsockopt(s_fd, IPPROTO_IP, IP_MULTICAST_IF, &mif, sizeof(mif));
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET; to.sin_port = htons(WSD_PORT);
    to.sin_addr.s_addr = inet_addr(WSD_GROUP);
    sendto(s_fd, body, n, 0, (struct sockaddr*)&to, sizeof(to));
    ESP_LOGD(TAG, "WSD Hello 已发往 %s (网卡 %s)", WSD_GROUP, if_ip);
}

static void send_hello_all(void)
{
    for (int i = 0; i < s_joined_n; i++) send_hello(s_joined[i]);
}

static void handle_probe(const char *buf, const struct sockaddr_in *from)
{
    char msgid[80];
    if (extract_tag(buf, "wsa:MessageID", msgid, sizeof(msgid)) < 0)
        strcpy(msgid, WSD_ANON);
    const char *ip = choose_ip(from);
    char body[1100];
    int n = build_envelope_head(body, sizeof(body),
        "http://schemas.xmlsoap.org/ws/2005/04/discovery/ProbeMatch", msgid);
    n += snprintf(body + n, sizeof(body) - n,
        "<wsd:ProbeMatch>"
        "<wsa:EndpointReference><wsa:Address>%s</wsa:Address></wsa:EndpointReference>"
        "<wsd:Types>wsdp:Device wsp:PrintDevice</wsd:Types>"
        "<wsd:Scopes></wsd:Scopes>"
        "<wsd:XAddrs>http://%s:80/wsd/metadata</wsd:XAddrs>"
        "<wsd:MetadataVersion>1</wsd:MetadataVersion>"
        "</wsd:ProbeMatch></s:Body></s:Envelope>", WSD_DEVICE_UUID, ip);
    send_unicast((const uint8_t*)body, n, from);
    ESP_LOGI(TAG, "应答 Probe -> %s", inet_ntoa(from->sin_addr));
}

static void handle_resolve(const char *buf, const struct sockaddr_in *from)
{
    char msgid[80];
    if (extract_tag(buf, "wsa:MessageID", msgid, sizeof(msgid)) < 0)
        strcpy(msgid, WSD_ANON);
    const char *ip = choose_ip(from);
    char body[1100];
    int n = build_envelope_head(body, sizeof(body),
        "http://schemas.xmlsoap.org/ws/2005/04/discovery/ResolveMatch", msgid);
    n += snprintf(body + n, sizeof(body) - n,
        "<wsd:ResolveMatch>"
        "<wsa:EndpointReference><wsa:Address>%s</wsa:Address></wsa:EndpointReference>"
        "<wsd:Types>wsdp:Device wsp:PrintDevice</wsd:Types>"
        "<wsd:Scopes></wsd:Scopes>"
        "<wsd:XAddrs>http://%s:80/wsd/metadata</wsd:XAddrs>"
        "<wsd:MetadataVersion>1</wsd:MetadataVersion>"
        "</wsd:ResolveMatch></s:Body></s:Envelope>", WSD_DEVICE_UUID, ip);
    send_unicast((const uint8_t*)body, n, from);
    ESP_LOGI(TAG, "应答 Resolve -> %s", inet_ntoa(from->sin_addr));
}

static void handle_message(const char *buf, int len, const struct sockaddr_in *from)
{
    (void)len;
    if (strstr(buf, "2005/04/discovery/Probe") || strstr(buf, "/Probe</")) {
        handle_probe(buf, from);
    } else if (strstr(buf, "2005/04/discovery/Resolve") || strstr(buf, "/Resolve</")) {
        handle_resolve(buf, from);
    }
    // 忽略其它（Hello/Bye 来自其它设备等）
}

// ---------------- 发现任务 ----------------
static void wsd_task(void *arg)
{
    uint8_t in_buf[1500];
    struct sockaddr_in from;
    int64_t last_hello = 0;
    while (1) {
        fd_set rfds; FD_ZERO(&rfds);
        if (s_fd >= 0) FD_SET(s_fd, &rfds);
        struct timeval tv = {1, 0};
        int n = select(s_fd + 1, &rfds, NULL, NULL, &tv);

        int64_t now = (int64_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
        if (now - last_hello >= 30000) { last_hello = now; send_hello_all(); }

        if (n <= 0) continue;
        if (!FD_ISSET(s_fd, &rfds)) continue;
        socklen_t fl = sizeof(from);
        int r = recvfrom(s_fd, (char*)in_buf, sizeof(in_buf) - 1, 0,
                         (struct sockaddr*)&from, &fl);
        if (r <= 0) continue;
        in_buf[r] = '\0';
        handle_message((const char*)in_buf, r, &from);
    }
}

esp_err_t wsd_discovery_start(void)
{
    s_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_fd < 0) { ESP_LOGE(TAG, "WSD socket 创建失败"); return ESP_ERR_NO_MEM; }
    int yes = 1;
    setsockopt(s_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    struct sockaddr_in baddr = {0};
    baddr.sin_family = AF_INET; baddr.sin_port = htons(WSD_PORT);
    baddr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s_fd, (struct sockaddr*)&baddr, sizeof(baddr)) != 0) {
        ESP_LOGE(TAG, "WSD 绑定 :3702 失败"); close(s_fd); s_fd = -1; return ESP_FAIL;
    }
    joined_add(wifi_manager_get_ap_ip());
    BaseType_t ok = xTaskCreate(wsd_task, "wsd_task", 8192, NULL, 4, NULL);
    if (ok != pdPASS) { ESP_LOGE(TAG, "创建 WSD 任务失败"); return ESP_ERR_NO_MEM; }
    ESP_LOGI(TAG, "WSD 发现服务已启动（组播 %s:3702）", WSD_GROUP);
    return ESP_OK;
}

// ---------------- HTTP 设备元数据 ----------------
esp_err_t wsd_metadata_handler(httpd_req_t *req)
{
    // 关闭持久连接：Windows WSD 发现会反复拉取此端点，若不关闭会累积占用 httpd 槽位。
    httpd_resp_set_hdr(req, "Connection", "close");

    // 端点 IP 必须按「本次 HTTP 连接实际落到哪张网卡」生成：
    //   AP 侧客户端(192.168.4.x) 请求 -> 回 192.168.4.1
    //   LAN 侧客户端(192.168.0.x) 请求 -> 回 192.168.0.x
    // 旧实现固定优先写 STA/LAN IP，AP 侧客户端会拿到一个本网段不可达的地址，
    // 随后拉取 /wsd/print 元数据失败 -> 「打印机连接异常 / 不支持IPP协议」。
    const char *ap  = wifi_manager_get_ap_ip();
    const char *sta = wifi_manager_get_sta_ip();
    if (!ap || !ap[0] || strcmp(ap, "0.0.0.0") == 0) ap = "192.168.4.1";

    char ep_buf[16] = {0};

    // 1) 首选：HTTP Host 头就是「客户端实际用来访问本机的地址」——AP 侧为
    //    192.168.4.1，LAN 侧为 192.168.0.x，天然正确且最可靠。
    //    实测 httpd 会话 socket 上的 getsockname/getpeername 在本固件未能返回
    //    可用地址，会错误回落到 LAN IP，使 AP 侧客户端拿到不可达端点。
    size_t host_len = httpd_req_get_hdr_value_len(req, "Host");
    if (host_len > 0 && host_len < 64) {
        char host[64] = {0};
        if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK) {
            char *colon = strchr(host, ':');        // 去掉可能附带的 :port
            if (colon) *colon = '\0';
            if (inet_addr(host) != INADDR_NONE)     // 仅接受点分十进制 IPv4
                snprintf(ep_buf, sizeof(ep_buf), "%.15s", host);
        }
    }

    // 2) 兜底：仍按连接实际网卡 / 客户端来源子网判断
    if (!ep_buf[0]) {
        int sfd = httpd_req_to_sockfd(req);
        if (sfd >= 0) {
            struct sockaddr_in la; socklen_t ll = sizeof(la);
            if (getsockname(sfd, (struct sockaddr *)&la, &ll) == 0 &&
                la.sin_family == AF_INET && la.sin_addr.s_addr != htonl(INADDR_ANY)) {
                inet_ntop(AF_INET, &la.sin_addr, ep_buf, sizeof(ep_buf));
            }
            if (!ep_buf[0]) {
                struct sockaddr_in pa; socklen_t pl = sizeof(pa);
                if (getpeername(sfd, (struct sockaddr *)&pa, &pl) == 0 &&
                    pa.sin_family == AF_INET) {
                    bool from_ap = (((pa.sin_addr.s_addr ^ inet_addr(ap)) & 0x00FFFFFFu) == 0);
                    const char *pick = from_ap ? ap : ((sta && sta[0]) ? sta : ap);
                    snprintf(ep_buf, sizeof(ep_buf), "%.15s", pick);
                }
            }
        }
    }
    if (!ep_buf[0])
        snprintf(ep_buf, sizeof(ep_buf), "%.15s", (sta && sta[0]) ? sta : ap);
    const char *ep = ep_buf;   // 元数据里指向的打印服务端点：本次连接实际可达的网卡 IP

    char *doc = malloc(2200);
    if (!doc) { httpd_resp_send_500(req); return ESP_OK; }
    int n = snprintf(doc, 2200,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
        "<wsx:Metadata xmlns:wsx=\"http://schemas.xmlsoap.org/ws/2004/09/mex\" "
        "xmlns:wsa=\"http://schemas.xmlsoap.org/ws/2004/08/addressing\" "
        "xmlns:wsd=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\" "
        "xmlns:wsp=\"%s\" xmlns:wsp_svc=\"%s\">"
        "<wsx:MetadataSection Dialect=\"http://schemas.xmlsoap.org/ws/2006/02/devprof/ThisDevice\">"
          "<wsd:ThisDevice>"
            "<wsd:FriendlyName>ESP32 Print Bridge (HP Deskjet 2130)</wsd:FriendlyName>"
            "<wsd:Manufacturer>ESP32</wsd:Manufacturer>"
            "<wsd:ModelName>ESP32-S3 WiFi Print Bridge</wsd:ModelName>"
            "<wsd:DeviceType>Printer</wsd:DeviceType>"
            "<wsd:PresentationURL>http://%s:80/</wsd:PresentationURL>"
          "</wsd:ThisDevice>"
        "</wsx:MetadataSection>"
        "<wsx:MetadataSection Dialect=\"http://schemas.xmlsoap.org/ws/2006/02/devprof/ThisModel\">"
          "<wsd:ThisModel><wsd:Manufacturer>ESP32</wsd:Manufacturer>"
            "<wsd:ModelName>ESP32-S3 WiFi Print Bridge</wsd:ModelName></wsd:ThisModel>"
        "</wsx:MetadataSection>"
        "<wsx:MetadataSection Dialect=\"http://schemas.xmlsoap.org/ws/2006/02/devprof/Relationship\">"
          "<wsd:Relationship Type=\"http://schemas.xmlsoap.org/ws/2006/02/devprof/host\">"
            "<wsd:Host><wsa:EndpointReference>"
              "<wsa:Address>%s</wsa:Address></wsa:EndpointReference></wsd:Host>"
            "<wsd:Hosted>"
              "<wsa:EndpointReference><wsa:Address>%s</wsa:Address></wsa:EndpointReference>"
              "<wsp_svc:ServiceName>wsp_svc:PrintService</wsp_svc:ServiceName>"
              "<wsp_svc:ServiceNamespace>%s</wsp_svc:ServiceNamespace>"
              "<wsd:EndpointReference xmlns:wsd=\"http://schemas.xmlsoap.org/ws/2005/04/discovery\">"
                "<wsa:Address>http://%s:80/wsd/print</wsa:Address>"
              "</wsd:EndpointReference>"
            "</wsd:Hosted>"
          "</wsd:Relationship>"
        "</wsx:MetadataSection>"
        "</wsx:Metadata>",
        NS_PRINT, NS_PRINT_SVC, ep, WSD_DEVICE_UUID, WSD_DEVICE_UUID, NS_PRINT_SVC, ep);
    httpd_resp_set_type(req, "application/xml; charset=utf-8");
    httpd_resp_send(req, doc, n);
    free(doc);
    return ESP_OK;
}

// ---------------- WSD Discovery Proxy 稳定端点（HTTP POST SOAP Probe）----------------
// 现场 /status 的 http404 出现：
//   POST /StableWSDiscoveryEndpoint/schemas-xmlsoap-org_ws_2005_04_discovery
// 这是 Windows/Adobe/Mopria 走 WS-Discovery 时把 Probe 以 HTTP POST 发往的稳定
// 端点。旧实现未注册该路径 -> 404，客户端据此判「打印机目前无法使用」。
// 这里复用 UDP 3702 的 ProbeMatch 报文结构，返回合法 SOAP 应答，XAddrs 指向
// 已有的 /wsd/metadata，使客户端能继续拉取设备元数据。
static void http_ep_ip(httpd_req_t *req, char *out, size_t cap)
{
    out[0] = '\0';
    size_t hl = httpd_req_get_hdr_value_len(req, "Host");
    if (hl > 0 && hl < 64) {
        char host[64] = {0};
        if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK) {
            char *colon = strchr(host, ':');
            if (colon) *colon = '\0';
            if (inet_addr(host) != INADDR_NONE)
                snprintf(out, cap, "%.15s", host);
        }
    }
    if (!out[0]) {
        const char *sta = wifi_manager_get_sta_ip();
        const char *ap  = wifi_manager_get_ap_ip();
        snprintf(out, cap, "%.15s",
                 (sta && sta[0]) ? sta : ((ap && ap[0]) ? ap : "192.168.4.1"));
    }
}

esp_err_t wsd_probe_http_handler(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Connection", "close");

    // 必须把 SOAP 请求体读干净：httpd 关闭连接时若接收队列仍有未读数据，
    // lwIP 会发 RST，客户端收不到刚刚生成的应答。
    char probe[2048];
    int total = 0;
    if (req->content_len > 0) {
        while (total < (int)sizeof(probe) - 1 && total < req->content_len) {
            int r = httpd_req_recv(req, probe + total,
                                   (int)sizeof(probe) - 1 - total);
            if (r <= 0) break;
            total += r;
        }
    }
    probe[total] = '\0';

    char msgid[96];
    if (extract_tag(probe, "wsa:MessageID", msgid, sizeof(msgid)) < 0) {
        strncpy(msgid, WSD_ANON, sizeof(msgid) - 1);
        msgid[sizeof(msgid) - 1] = '\0';
    }

    char ep[16] = {0};
    http_ep_ip(req, ep, sizeof(ep));

    char *doc = malloc(1800);
    if (!doc) { httpd_resp_send_500(req); return ESP_OK; }
    int n = build_envelope_head(doc, 1800,
        "http://schemas.xmlsoap.org/ws/2005/04/discovery/ProbeMatches", msgid);
    n += snprintf(doc + n, 1800 - n,
        "<wsd:ProbeMatches><wsd:ProbeMatch>"
        "<wsa:EndpointReference><wsa:Address>%s</wsa:Address></wsa:EndpointReference>"
        "<wsd:Types>wsdp:Device wsp:PrintDevice</wsd:Types>"
        "<wsd:Scopes></wsd:Scopes>"
        "<wsd:XAddrs>http://%s:80/wsd/metadata</wsd:XAddrs>"
        "<wsd:MetadataVersion>1</wsd:MetadataVersion>"
        "</wsd:ProbeMatch></wsd:ProbeMatches></s:Body></s:Envelope>",
        WSD_DEVICE_UUID, ep);
    httpd_resp_set_type(req, "application/soap+xml; charset=utf-8");
    httpd_resp_send(req, doc, n);
    free(doc);
    return ESP_OK;
}

// ---------------- 最小化 WSD 打印服务 ----------------
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// 从整段 body 中提取文档并转发给打印桥。返回 0 成功，-1 失败。
static int wsd_extract_and_print(const char *body, int len)
{
    if (!usb_printer_is_connected()) {
        ESP_LOGW(TAG, "WSD 收到打印但打印机未连接（USB）");
        return -1;
    }
    const char *boundary = strstr(body, "boundary=");
    if (boundary) {
        // MTOM / MIME 多部分：找到“非 SOAP”的二进制文档部分
        char bnd[80];
        const char *b = boundary + 9;
        if (*b == '"' || *b == '\'') { b++; }
        int bi = 0;
        while (*b && *b != '"' && *b != '\'' && *b != '\r' && *b != '\n' && bi < (int)sizeof(bnd)-1)
            bnd[bi++] = *b++;
        bnd[bi] = '\0';
        char delim[96];
        snprintf(delim, sizeof(delim), "--%s", bnd);

        const char *part = strstr(body, delim);
        while (part) {
            const char *next = strstr(part + 4, delim);
            const char *hdr_end = NULL;
            // 在 part 内找空行（头结束）
            for (const char *p = part; p < (next ? next : body + len - 1); p++) {
                if ((p[0]=='\r'&&p[1]=='\n'&&p[2]=='\r'&&p[3]=='\n') ||
                    (p[0]=='\n'&&p[1]=='\n')) { hdr_end = p + (p[0]=='\r'?4:2); break; }
            }
            if (hdr_end && hdr_end < (next ? next : body + len)) {
                // 跳过 SOAP 部分（含 application/soap+xml 或 <s:Envelope）
                if (strstr(part, "soap+xml") == NULL && strstr(part, "<s:Envelope") == NULL) {
                    int plen = (int)((next ? next : body + len) - hdr_end);
                    if (plen > 0) {
                        // 去掉末尾可能的 \r\n 与结束边界前缀
                        while (plen > 0 && (hdr_end[plen-1]=='\r'||hdr_end[plen-1]=='\n')) plen--;
                        int sent = 0;
                        while (sent < plen) {
                            int chunk = (plen - sent > 512) ? 512 : (plen - sent);
                            if (print_bridge_enqueue((const uint8_t*)hdr_end + sent, chunk, pdMS_TO_TICKS(30000)) != ESP_OK)
                                return -1;
                            sent += chunk;
                        }
                        ESP_LOGI(TAG, "WSD(MTOM) 已转发文档 %d 字节", plen);
                        return 0;
                    }
                }
            }
            if (!next) break;
            part = strstr(next, delim);
        }
        ESP_LOGW(TAG, "WSD MTOM：未找到文档部分");
        return -1;
    }

    // base64 内联：<wsp:Document ...>BASE64</wsp:Document>
    const char *doc_open = strstr(body, "<wsp:Document");
    if (!doc_open) doc_open = strstr(body, "<Document");
    if (!doc_open) { ESP_LOGW(TAG, "WSD：未找到文档节点"); return -1; }
    const char *start = strchr(doc_open, '>');
    if (!start) return -1;
    start++;
    const char *end = strstr(start, "</wsp:Document>");
    if (!end) end = strstr(start, "</Document>");
    if (!end) return -1;

    // 干净的状态机：跳过空白/无关字符，只收集 base64 字符，凑满 4 个即解码入队
    const char *p = start;
    uint8_t vals[4]; int wi = 0; int declen = 0;
    while (p < end) {
        char c = *p++;
        if (c == '=') {
            // 填充结束：flush 当前窗口
            if (wi >= 2) {
                uint8_t out[3]; int outb = (wi == 3) ? 2 : 1;
                out[0] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
                if (wi == 3) out[1] = (uint8_t)(((vals[1] & 0x0F) << 4) | (vals[2] >> 2));
                if (print_bridge_enqueue(out, outb, pdMS_TO_TICKS(30000)) != ESP_OK) return -1;
                declen += outb;
            }
            break;
        }
        if (c == '\n' || c == '\r' || c == ' ' || c == '\t') continue;
        const char *fp = strchr(B64, c);
        if (!fp) continue;                       // 非 base64 字符（标签片段等）跳过
        vals[wi++] = (uint8_t)(fp - B64);
        if (wi == 4) {
            uint8_t out[3];
            out[0] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
            out[1] = (uint8_t)(((vals[1] & 0x0F) << 4) | (vals[2] >> 2));
            out[2] = (uint8_t)(((vals[2] & 0x03) << 6) | vals[3]);
            if (print_bridge_enqueue(out, 3, pdMS_TO_TICKS(30000)) != ESP_OK) return -1;
            declen += 3; wi = 0;
        }
    }
    // flush 末尾不足 4 字符的窗口（仅当未因 '=' 中断）
    if (wi >= 2) {
        uint8_t out[3]; int outb = (wi == 3) ? 2 : 1;
        out[0] = (uint8_t)((vals[0] << 2) | (vals[1] >> 4));
        if (wi == 3) out[1] = (uint8_t)(((vals[1] & 0x0F) << 4) | (vals[2] >> 2));
        if (print_bridge_enqueue(out, outb, pdMS_TO_TICKS(30000)) != ESP_OK) return -1;
        declen += outb;
    }
    ESP_LOGI(TAG, "WSD(base64) 已转发文档约 %d 字节", declen);
    return (declen > 0) ? 0 : -1;
}

static int build_print_response(char *b, int cap, const char *action_response, const char *relates_to, const char *body_inner)
{
    int n = build_envelope_head(b, cap, action_response, relates_to);
    n += snprintf(b + n, cap - n, "%s</s:Body></s:Envelope>", body_inner);
    return n;
}

// 构造一份“打印机能力”响应：Windows 在 WSD 安装过程中会用 GetPrinterElements /
// GetMetadata / WS-Transfer Get 等请求来探测设备，这里统一返回一份完整且合规的
// 打印机信息（名称/状态/PrintCapabilities/DefaultPrintTicket），避免安装握手卡死。
static int wsd_build_printer_elements(char *resp, int cap, const char *msgid)
{
    return build_print_response(resp, cap,
        "http://schemas.microsoft.com/ws/2006/02/printing/print/GetPrinterElementsResponse", msgid,
        "<GetPrinterElementsResponse xmlns=\"http://schemas.microsoft.com/ws/2006/02/printing/print\">"
        "<PrinterElements>"
        "<PrinterName>ESP32 Print Bridge (HP Deskjet 2130)</PrinterName>"
        "<PrinterInfo>ESP32-S3 USB print bridge for HP Deskjet 2130</PrinterInfo>"
        "<PrinterLocation>LAN</PrinterLocation>"
        "<PrinterUri>http://localhost/</PrinterUri>"
        "<PrinterState>Idle</PrinterState>"
        "<PrinterActive>true</PrinterActive>"
        "<PrintCapabilities>"
        "<ps:PrintCapabilities xmlns:ps=\"http://schemas.microsoft.com/windows/2003/08/printing/printschema\" version=\"1.0\">"
        "<ps:PageMediaSize><ps:PageMediaSizeName>NorthAmericaLetter</ps:PageMediaSizeName></ps:PageMediaSize>"
        "<ps:PageOrientation><ps:PageOrientationName>Portrait</ps:PageOrientationName></ps:PageOrientation>"
        "</ps:PrintCapabilities>"
        "</PrintCapabilities>"
        "<DefaultPrintTicket>"
        "<ps:PrintTicket xmlns:ps=\"http://schemas.microsoft.com/windows/2003/08/printing/printschema\" version=\"1.0\">"
        "<ps:JobCopiesAllDocuments><ps:Value>1</ps:Value></ps:JobCopiesAllDocuments>"
        "<ps:PageMediaSize><ps:PageMediaSizeName>NorthAmericaLetter</ps:PageMediaSizeName></ps:PageMediaSize>"
        "<ps:PageOrientation><ps:PageOrientationName>Portrait</ps:PageOrientationName></ps:PageOrientation>"
        "</ps:PrintTicket>"
        "</DefaultPrintTicket>"
        "</PrinterElements></GetPrinterElementsResponse>");
}

// WSD 打印能力（Windows 安装过程会请求 GetPrintCapabilities）
static int wsd_build_print_capabilities(char *resp, int cap, const char *msgid)
{
    return build_print_response(resp, cap,
        "http://schemas.microsoft.com/ws/2006/02/printing/print/GetPrintCapabilitiesResponse", msgid,
        "<GetPrintCapabilitiesResponse xmlns=\"http://schemas.microsoft.com/ws/2006/02/printing/print\">"
        "<PrintCapabilities>"
        "<ps:PrintCapabilities xmlns:ps=\"http://schemas.microsoft.com/windows/2003/08/printing/printschema\" version=\"1.0\">"
        "<ps:PageMediaSize><ps:PageMediaSizeName>NorthAmericaLetter</ps:PageMediaSizeName></ps:PageMediaSize>"
        "<ps:PageOrientation><ps:PageOrientationName>Portrait</ps:PageOrientationName></ps:PageOrientation>"
        "</ps:PrintCapabilities>"
        "</PrintCapabilities></GetPrintCapabilitiesResponse>");
}

// WSD 默认打印票据（Windows 安装过程会请求 GetPrintTicket）
static int wsd_build_print_ticket(char *resp, int cap, const char *msgid)
{
    return build_print_response(resp, cap,
        "http://schemas.microsoft.com/ws/2006/02/printing/print/GetPrintTicketResponse", msgid,
        "<GetPrintTicketResponse xmlns=\"http://schemas.microsoft.com/ws/2006/02/printing/print\">"
        "<PrintTicket>"
        "<ps:PrintTicket xmlns:ps=\"http://schemas.microsoft.com/windows/2003/08/printing/printschema\" version=\"1.0\">"
        "<ps:JobCopiesAllDocuments><ps:Value>1</ps:Value></ps:JobCopiesAllDocuments>"
        "<ps:PageMediaSize><ps:PageMediaSizeName>NorthAmericaLetter</ps:PageMediaSizeName></ps:PageMediaSize>"
        "</ps:PrintTicket>"
        "</PrintTicket></GetPrintTicketResponse>");
}

esp_err_t wsd_print_handler(httpd_req_t *req)
{
    // 关闭持久连接，避免 Windows 安装/发现握手期间累积占用 httpd 槽位。
    httpd_resp_set_hdr(req, "Connection", "close");
    // WS-Transfer Get（Windows 安装打印机时会用 HTTP GET 拉取打印服务端点）：
    // 返回打印机能力信息，避免在安装握手第一步就因 404/无响应而失败。
    if (req->method == HTTP_GET) {
        char *resp = malloc(2048);
        if (!resp) { httpd_resp_send_500(req); return ESP_OK; }
        int rl = wsd_build_printer_elements(resp, 2048, next_uuid());
        httpd_resp_set_type(req, "application/soap+xml; charset=utf-8");
        httpd_resp_send(req, resp, rl);
        free(resp);
        return ESP_OK;
    }

    // 读取完整 SOAP 请求体（WSD SendDocument 可能很大，用 SPIRAM 缓冲）
    int max_body = 6 * 1024 * 1024;
    char *body = heap_caps_malloc(max_body, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) body = malloc(512 * 1024);
    if (!body) { httpd_resp_send_500(req); return ESP_OK; }
    int total = 0, r;
    while (total < (max_body - 1)) {
        r = httpd_req_recv(req, body + total, max_body - 1 - total);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            break;
        }
        total += r;
        if (req->content_len && total >= req->content_len) break;
    }
    body[total] = '\0';

    char action[64] = {0}, msgid[80] = {0};
    extract_tag(body, "wsa:Action", action, sizeof(action));
    extract_tag(body, "wsa:MessageID", msgid, sizeof(msgid));

    char *resp = malloc(2048);
    if (!resp) { httpd_resp_send_500(req); free(body); return ESP_OK; }
    int rl = 0;
    if (strstr(action, "CreateJob") || strstr(body, "CreateJob")) {
        rl = build_print_response(resp, 2048,
            "http://schemas.microsoft.com/ws/2006/02/printing/print/CreateJobResponse", msgid,
            "<CreateJobResponse xmlns=\"http://schemas.microsoft.com/ws/2006/02/printing/print\">"
            "<JobId>1</JobId>"
            "<JobUri>http://localhost/wsd/print/job/1</JobUri>"
            "<JobStatus>Waiting</JobStatus></CreateJobResponse>");
    } else if (strstr(action, "SendDocument") || strstr(body, "SendDocument")) {
        int ret = wsd_extract_and_print(body, total);
        rl = build_print_response(resp, 2048,
            "http://schemas.microsoft.com/ws/2006/02/printing/print/SendDocumentResponse", msgid,
            "<SendDocumentResponse xmlns=\"http://schemas.microsoft.com/ws/2006/02/printing/print\">"
            "<JobStatus>Completed</JobStatus></SendDocumentResponse>");
        if (ret != 0) ESP_LOGW(TAG, "WSD SendDocument 文档提取失败");
    } else if (strstr(action, "GetPrinterElements") || strstr(body, "GetPrinterElements") ||
               strstr(action, "GetPrinterStatus") || strstr(body, "GetPrinterStatus") ||
               strstr(action, "GetMetadata") || strstr(body, "GetMetadata") ||
               strstr(action, "transfer/Get") || strstr(body, "<wxf:Get") ||
               strstr(body, "wsmex:GetMetadata") || strstr(body, "GetPrinterInfo")) {
        // WSD 安装握手（元数据交换 / WS-Transfer Get / 未知探测）统一回打印机能力
        rl = wsd_build_printer_elements(resp, 2048, msgid);
    } else if (strstr(action, "GetPrintCapabilities") || strstr(body, "GetPrintCapabilities")) {
        // Windows 安装时会请求打印能力，缺此响应会导致安装卡死/失败
        rl = wsd_build_print_capabilities(resp, 2048, msgid);
    } else if (strstr(action, "GetPrintTicket") || strstr(body, "GetPrintTicket")) {
        rl = wsd_build_print_ticket(resp, 2048, msgid);
    } else if (strstr(action, "GetJobElements") || strstr(body, "GetJobElements") ||
               strstr(action, "GetJobStatus") || strstr(body, "GetJobStatus")) {
        rl = build_print_response(resp, 2048,
            "http://schemas.microsoft.com/ws/2006/02/printing/print/GetJobElementsResponse", msgid,
            "<GetJobElementsResponse xmlns=\"http://schemas.microsoft.com/ws/2006/02/printing/print\">"
            "<JobElements><JobStatus>Completed</JobStatus></JobElements></GetJobElementsResponse>");
    } else if (strstr(action, "CancelJob") || strstr(body, "CancelJob")) {
        rl = build_print_response(resp, 2048,
            "http://schemas.microsoft.com/ws/2006/02/printing/print/CancelJobResponse", msgid,
            "<CancelJobResponse xmlns=\"http://schemas.microsoft.com/ws/2006/02/printing/print\">"
            "<JobStatus>Completed</JobStatus></CancelJobResponse>");
    } else {
        // 未知/握手类操作：回打印机能力信息，避免 Windows 端口安装卡死
        rl = wsd_build_printer_elements(resp, 2048, msgid);
    }

    httpd_resp_set_type(req, "application/soap+xml; charset=utf-8");
    httpd_resp_send(req, resp, rl);
    free(resp);
    free(body);
    return ESP_OK;
}
