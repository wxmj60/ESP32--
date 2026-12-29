// 极简 SNMPv1 应答器（仅实现 GET / GETNEXT 的响应，足以让 Windows 标准 TCP/IP
// 端口顺利完成状态轮询，消除「打印机状态错误」）。不实现完整的 AgentX/MIB，
// 只返回 Windows 端口状态探测所需的几个关键 OID（其中一部分按分支前缀返回通用值）。
//
// 支持的 OID（返回有效值）：
//   1.3.6.1.2.1.1.1.0        sysDescr                -> 设备描述字符串
//   1.3.6.1.2.1.1.2.0        sysObjectID             -> 本设备企业 OID
//   1.3.6.1.2.1.1.3.0        sysUpTime               -> 启动以来的厘秒数
//   1.3.6.1.2.1.1.4.0        sysContact              -> ""
//   1.3.6.1.2.1.1.5.0        sysName                 -> "esp32-printer"
//   1.3.6.1.2.1.1.6.0        sysLocation             -> ""
//   1.3.6.1.2.1.25.3.2.1.5.* hrPrinterStatus         -> 3（idle/就绪）
//   1.3.6.1.2.1.25.3.5.1.2.* hrPrinterDetectedErrorState -> ""（无错误）
//   1.3.6.1.2.1.43.*         Printer-MIB 通用状态      -> 3（idle/就绪）
//   1.3.6.1.2.1.1.*          其它 sysOID              -> 描述字符串
//   其它 OID                   -> 返回 NULL（不报错，Windows 容忍）

#include "snmp_responder.h"
#include <string.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "snmp";

#define SNMP_PORT 161
#define SYSNAME   "esp32-printer"
#define SYSDESCR  "ESP32-S3 Wireless Print Bridge (esp32-printer)"

// 启动基准时间（用于 sysUpTime，单位：厘秒）
static int64_t s_boot_us = 0;

// ---------- 写缓冲（用于拼装响应） ----------
typedef struct {
    uint8_t *buf;
    int      pos;
    int      cap;
} wbuf_t;

static void w_u8(wbuf_t *w, uint8_t b) {
    if (w->pos < w->cap) w->buf[w->pos] = b;
    w->pos++;
}
static void w_bytes(wbuf_t *w, const uint8_t *p, int n) {
    for (int i = 0; i < n; i++) w_u8(w, p[i]);
}

// 写入长度字段（BER，支持长格式），不做移位（前向写入，调用方已预留空间）
static void w_len(wbuf_t *w, int L) {
    if (L < 0x80) {
        w_u8(w, (uint8_t)L);
    } else if (L < 0x100) {
        w_u8(w, 0x81); w_u8(w, (uint8_t)L);
    } else if (L < 0x10000) {
        w_u8(w, 0x82); w_u8(w, (uint8_t)(L >> 8)); w_u8(w, (uint8_t)L);
    } else if (L < 0x1000000) {
        w_u8(w, 0x83); w_u8(w, (uint8_t)(L >> 16));
        w_u8(w, (uint8_t)(L >> 8)); w_u8(w, (uint8_t)L);
    } else {
        w_u8(w, 0x84); w_u8(w, (uint8_t)(L >> 24));
        w_u8(w, (uint8_t)(L >> 16)); w_u8(w, (uint8_t)(L >> 8)); w_u8(w, (uint8_t)L);
    }
}

// 打开一个 TLV：写入 tag 与 1 字节长度占位，返回长度字段位置（内容紧接其后）
static int tlv_open(wbuf_t *w, uint8_t tag) {
    int lenpos = w->pos;
    w_u8(w, tag);
    w_u8(w, 0x00); // 占位，tlv_close 时回填（必要时做长格式并移位）
    return lenpos;
}

// 关闭 TLV：根据内容长度回填长度；若 >=128 则转换为长格式并把内容右移
// 注意：tlv_open 已在 lenpos 写 tag、在 lenpos+1 写 1 字节长度占位，内容从 lenpos+2 开始。
static void tlv_close(wbuf_t *w, int lenpos) {
    int content_start = lenpos + 2;
    int L = w->pos - content_start;
    if (L < 0x80) {
        w->buf[lenpos + 1] = (uint8_t)L; // 长度字节回填到占位处（tag 不动）
        return;
    }
    // 需要长格式：计算长度字节数
    int nbytes;
    uint8_t head;
    if (L < 0x100)         { head = 0x81; nbytes = 1; }
    else if (L < 0x10000)  { head = 0x82; nbytes = 2; }
    else if (L < 0x1000000){ head = 0x83; nbytes = 3; }
    else                   { head = 0x84; nbytes = 4; }
    // 把内容 [content_start, w->pos) 右移 nbytes 字节（腾出 head+长度值 字段）
    int shift = nbytes;
    for (int i = w->pos - 1; i >= content_start; i--) {
        w->buf[i + shift] = w->buf[i];
    }
    w->buf[lenpos + 1] = head; // head 写到长度字段起始（即原占位位置）
    int t = L;
    for (int i = nbytes - 1; i >= 0; i--) {
        w->buf[lenpos + 2 + i] = (uint8_t)(t & 0xff);
        t >>= 8;
    }
    w->pos += shift;
}

// 直接写一个「tag + 长度 + 内容」的 TLV（长度前向已知）
static void w_tlv_raw(wbuf_t *w, uint8_t tag, const uint8_t *p, int n) {
    w_u8(w, tag);
    w_len(w, n);
    w_bytes(w, p, n);
}

// 写一个无符号整数（INTEGER / TIMETICKS），最小字节编码
static void w_uint(wbuf_t *w, uint8_t tag, uint32_t v) {
    uint8_t tmp[5];
    int n = 0;
    if (v == 0) { tmp[0] = 0; n = 1; }
    else {
        while (v) { tmp[n++] = (uint8_t)(v & 0xff); v >>= 8; }
        // 反转成 big-endian
        for (int i = 0, j = n - 1; i < j; i++, j--) {
            uint8_t t = tmp[i]; tmp[i] = tmp[j]; tmp[j] = t;
        }
    }
    w_tlv_raw(w, tag, tmp, n);
}

// ---------- OID 解析与匹配 ----------
static int oid_decode(const uint8_t *p, int len, uint32_t *out, int max) {
    int n = 0;
    while (len > 0 && n < max) {
        uint32_t v = 0;
        uint8_t c;
        do {
            c = *p++; len--;
            v = (v << 7) | (c & 0x7f);
        } while ((c & 0x80) && len > 0);
        if (n == 0) {
            uint32_t a = v / 40; if (a > 2) a = 2;
            uint32_t b = v - a * 40;
            out[0] = a; out[1] = b; n = 2;
        } else {
            out[n++] = v;
        }
    }
    return n;
}

static int oid_eq(const uint32_t *sub, int n, const uint32_t *pat, int m) {
    if (n != m) return 0;
    for (int i = 0; i < m; i++) if (sub[i] != pat[i]) return 0;
    return 1;
}
static int oid_prefix(const uint32_t *sub, int n, const uint32_t *pat, int m) {
    if (n < m) return 0;
    for (int i = 0; i < m; i++) if (sub[i] != pat[i]) return 0;
    return 1;
}

static uint32_t uptime100(void) {
    int64_t now = esp_timer_get_time();
    uint64_t cs = (uint64_t)(now - s_boot_us) / 10000ULL; // 厘秒
    return (uint32_t)(cs & 0xFFFFFFFFULL);
}

// 根据请求的 OID 填入值。返回 1 表示已知（tag 与 valbuf/vlen 有效），0 表示未知（应回 NULL）
static int snmp_value_for(const uint8_t *oid, int oidlen,
                          uint8_t *valbuf, int *vlen, uint8_t *tag) {
    uint32_t sub[32];
    int n = oid_decode(oid, oidlen, sub, 32);

    static const uint32_t sysdescr[]   = {1,3,6,1,2,1,1,1,0};
    static const uint32_t sysobjid[]   = {1,3,6,1,2,1,1,2,0};
    static const uint32_t sysup[]      = {1,3,6,1,2,1,1,3,0};
    static const uint32_t syscontact[] = {1,3,6,1,2,1,1,4,0};
    static const uint32_t sysname[]    = {1,3,6,1,2,1,1,5,0};
    static const uint32_t sysloc[]     = {1,3,6,1,2,1,1,6,0};
    static const uint32_t hrStatusPre[]= {1,3,6,1,2,1,25,3,2,1,5};
    static const uint32_t hrErrPre[]   = {1,3,6,1,2,1,25,3,5,1,2};
    static const uint32_t prtMibPre[]  = {1,3,6,1,2,1,43};
    static const uint32_t sysPre[]     = {1,3,6,1,2,1,1};
    static const uint32_t entOid[]     = {1,3,6,1,4,1,12345};

    if (oid_eq(sub, n, sysdescr, 9))   { *tag = 0x04; int l = (int)strlen(SYSDESCR); memcpy(valbuf, SYSDESCR, l); *vlen = l; return 1; }
    if (oid_eq(sub, n, sysobjid, 9))   { *tag = 0x06; uint8_t enc[16]; int e=0;
                                          // 编码 entOid（完整企业 OID）
                                          { int m = (int)(sizeof(entOid)/sizeof(entOid[0]));
                                            uint32_t a=entOid[0],b=entOid[1]; if(a>2)a=2; if(b>39&&a<2)b=39; enc[e++]=(uint8_t)(a*40+b);
                                            for(int i=2;i<m;i++){uint32_t v=entOid[i];uint8_t ch[5];int c=0;if(v==0){ch[0]=0;c=1;}else{while(v){ch[c++]=(uint8_t)((v&0x7f)|0x80);v>>=7;}ch[0]&=0x7f;for(int x=0,y=c-1;x<y;x++,y--){uint8_t t=ch[x];ch[x]=ch[y];ch[y]=t;}}for(int k=0;k<c;k++)enc[e++]=ch[k];} }
                                          memcpy(valbuf, enc, e); *vlen = e; return 1; }
    if (oid_eq(sub, n, sysup, 9))      { *tag = 0x43; uint8_t t[5]; int c=0; uint32_t v=uptime100();
                                          if(v==0){t[0]=0;c=1;}else{while(v){t[c++]=(uint8_t)(v&0xff);v>>=8;}for(int i=0,j=c-1;i<j;i++,j--){uint8_t x=t[i];t[i]=t[j];t[j]=x;}}
                                          memcpy(valbuf,t,c);*vlen=c;return 1; }
    if (oid_eq(sub, n, syscontact, 9)) { *tag = 0x04; *vlen = 0; return 1; }
    if (oid_eq(sub, n, sysname, 9))    { *tag = 0x04; int l=(int)strlen(SYSNAME); memcpy(valbuf,SYSNAME,l); *vlen=l; return 1; }
    if (oid_eq(sub, n, sysloc, 9))     { *tag = 0x04; *vlen = 0; return 1; }

    // Host Resources：打印机状态 -> idle/就绪(3)；错误状态 -> 空（无错误）
    if (oid_prefix(sub, n, hrStatusPre, 11)) { *tag = 0x02; valbuf[0]=3; *vlen = 1; return 1; }
    if (oid_prefix(sub, n, hrErrPre, 11))    { *tag = 0x04; *vlen = 0; return 1; }
    // Printer-MIB 分支：通用就绪状态
    if (oid_prefix(sub, n, prtMibPre, 7))    { *tag = 0x02; valbuf[0]=3; *vlen = 1; return 1; }
    // 其它 sysOID -> 描述串
    if (oid_prefix(sub, n, sysPre, 7))       { *tag = 0x04; int l=(int)strlen(SYSDESCR); memcpy(valbuf,SYSDESCR,l); *vlen=l; return 1; }

    return 0; // 未知 -> 回 NULL
}

// ---------- 解析请求 ----------
// 读取一个 TLV：返回 tag；*content 指向内容首字节；*clen 为内容长度；
// 同时把 *p 推进到内容之后，*len 相应减少。返回 0 成功，-1 失败。
static int ber_read_tlv(const uint8_t **p, int *len, uint8_t *tag,
                        const uint8_t **content, int *clen) {
    if (*len < 2) return -1;
    *tag = **p; (*p)++; (*len)--;
    uint8_t first = **p; (*p)++; (*len)--;
    int L;
    if (first & 0x80) {
        int nbytes = first & 0x7f;
        if (*len < nbytes || nbytes > 4) return -1;
        L = 0;
        for (int i = 0; i < nbytes; i++) { L = (L << 8) | **p; (*p)++; (*len)--; }
    } else {
        L = first;
    }
    if (*len < L) return -1;
    *content = *p;
    *clen = L;
    *p += L; *len -= L;
    return 0;
}

typedef struct {
    const uint8_t *oid;
    int           oidlen;
} varbind_t;

#define MAX_VARBIND 16

static void snmp_task(void *arg) {
    (void)arg;
    // 大缓冲放静态区，避免占用任务栈（栈仅 4~6KB，3000 字节局部变量会溢出）
    static uint8_t rx[1500];
    static uint8_t rbuf[1500];
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(SNMP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0) { ESP_LOGE(TAG, "socket() 失败"); vTaskDelete(NULL); return; }
    if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "bind UDP 161 失败"); close(s); vTaskDelete(NULL); return;
    }
    ESP_LOGI(TAG, "SNMP 应答器已启动（UDP 161）");

    while (1) {
        struct sockaddr_in from;
        socklen_t flen = sizeof(from);
        int n = recvfrom(s, rx, sizeof(rx) - 1, 0, (struct sockaddr *)&from, &flen);
        if (n <= 0) continue;

        // ---- 解析 SNMP 报文 ----
        const uint8_t *p = rx;
        int len = n;
        uint8_t tag;
        const uint8_t *content;
        int clen;

        // 外层 SEQUENCE
        if (ber_read_tlv(&p, &len, &tag, &content, &clen) != 0 || tag != 0x30) continue;
        const uint8_t *m = content;
        int mlen = clen;

        // version INTEGER
        const uint8_t *ver_p = NULL; int ver_len = 0;
        if (ber_read_tlv(&m, &mlen, &tag, &content, &clen) != 0 || tag != 0x02) continue;
        ver_p = content; ver_len = clen;

        // community OCTET STRING
        const uint8_t *comm_p = NULL; int comm_len = 0;
        if (ber_read_tlv(&m, &mlen, &tag, &content, &clen) != 0 || tag != 0x04) continue;
        comm_p = content; comm_len = clen;

        // PDU (GET=0xA0 / GETNEXT=0xA1)
        const uint8_t *rid_p = NULL; int rid_len = 0;
        if (ber_read_tlv(&m, &mlen, &tag, &content, &clen) != 0) continue;
        if (tag != 0xA0 && tag != 0xA1) continue; // 仅处理 GET / GETNEXT
        const uint8_t *pdu = content;
        int plen = clen;

        // request-id INTEGER
        if (ber_read_tlv(&pdu, &plen, &tag, &content, &clen) != 0 || tag != 0x02) continue;
        rid_p = content; rid_len = clen;
        // error-status INTEGER（跳过）
        if (ber_read_tlv(&pdu, &plen, &tag, &content, &clen) != 0 || tag != 0x02) continue;
        // error-index INTEGER（跳过）
        if (ber_read_tlv(&pdu, &plen, &tag, &content, &clen) != 0 || tag != 0x02) continue;
        // varbind list SEQUENCE
        if (ber_read_tlv(&pdu, &plen, &tag, &content, &clen) != 0 || tag != 0x30) continue;
        const uint8_t *vbl = content;
        int vblen = clen;

        varbind_t vbs[MAX_VARBIND];
        int nvb = 0;
        while (vblen > 0 && nvb < MAX_VARBIND) {
            const uint8_t *vb = vbl;
            int vbl_rem = vblen;
            if (ber_read_tlv(&vb, &vbl_rem, &tag, &content, &clen) != 0 || tag != 0x30) break;
            // varbind 内容：OID + value
            const uint8_t *vbc = content;
            int vbc_len = clen;
            if (ber_read_tlv(&vbc, &vbc_len, &tag, &content, &clen) != 0 || tag != 0x06) break;
            vbs[nvb].oid = content;
            vbs[nvb].oidlen = clen;
            nvb++;
            // 推进到下一个 varbind
            vbl = vb; vblen = vbl_rem;
        }
        if (nvb == 0) continue;

        // ---- 拼装 GET-RESPONSE ----
        wbuf_t w; w.buf = rbuf; w.pos = 0; w.cap = sizeof(rbuf);
        int oseq = tlv_open(&w, 0x30);            // 外层 SEQUENCE
            w_tlv_raw(&w, 0x02, ver_p, ver_len);  // version（回显）
            w_tlv_raw(&w, 0x04, comm_p, comm_len); // community（回显）
            int pdu0 = tlv_open(&w, 0xA2);         // GET-RESPONSE
                w_tlv_raw(&w, 0x02, rid_p, rid_len); // request-id（回显）
                w_uint(&w, 0x02, 0);              // error-status = 0
                w_uint(&w, 0x02, 0);              // error-index = 0
                int vbl0 = tlv_open(&w, 0x30);    // varbind list
                for (int i = 0; i < nvb; i++) {
                    int vb0 = tlv_open(&w, 0x30);  // 单个 varbind
                        w_tlv_raw(&w, 0x06, vbs[i].oid, vbs[i].oidlen); // 回显 OID
                        uint8_t val[128];
                        int vlen = 0;
                        uint8_t vtag = 0x04;
                        if (snmp_value_for(vbs[i].oid, vbs[i].oidlen, val, &vlen, &vtag)) {
                            w_tlv_raw(&w, vtag, val, vlen);
                        } else {
                            w_u8(&w, 0x05); w_u8(&w, 0x00); // NULL
                        }
                    tlv_close(&w, vb0);
                }
                tlv_close(&w, vbl0);
            tlv_close(&w, pdu0);
        tlv_close(&w, oseq);

        if (w.pos > w.cap) w.pos = w.cap; // 防御
        sendto(s, rbuf, w.pos, 0, (struct sockaddr *)&from, flen);
    }
    close(s);
    vTaskDelete(NULL);
}

esp_err_t snmp_responder_start(void) {
    s_boot_us = esp_timer_get_time();
    BaseType_t r = xTaskCreate(snmp_task, "snmp_task", 8192, NULL, 5, NULL);
    if (r != pdPASS) {
        ESP_LOGE(TAG, "创建 SNMP 任务失败");
        return ESP_FAIL;
    }
    return ESP_OK;
}
