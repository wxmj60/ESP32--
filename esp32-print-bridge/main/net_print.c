#include "net_print.h"
#include "print_bridge.h"
#include "usb_printer_host.h"
#include "wifi_manager.h"
#include "bt_spp.h"
#include "nvs_config.h"
#include "wsd_server.h"
#include "ipp_server.h"
#include "printer_discovery.h"
#include "fw_version.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "freertos/task.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <errno.h>

static const char *TAG = "net_print";
static httpd_handle_t s_server = NULL;

static void tcp_print_task(void *arg);

// ---- 未命中 HTTP 请求日志（诊断：捕获 HP Smart / HP Print Service 的 EWS 探测路径）----
// HP Smart 接入后会向 80 端口请求 HP 嵌入式网页服务器(EWS)路径（如 /DevMgmt/*.xml），
// 这些路径我们原本全部 404，导致 APP 内“无法设置、无法打印”。记录下来才能精准补齐。
#define REQLOG_N 8
#define REQLOG_CAP 96
static char s_reqlog[REQLOG_N][REQLOG_CAP];
static int  s_reqlog_head = 0, s_reqlog_n = 0;
static void reqlog_add(const char *method, const char *uri)
{
    char e[REQLOG_CAP];
    snprintf(e, sizeof(e), "%s %s", method ? method : "?", uri ? uri : "?");
    strncpy(s_reqlog[s_reqlog_head], e, REQLOG_CAP - 1);
    s_reqlog[s_reqlog_head][REQLOG_CAP - 1] = '\0';
    s_reqlog_head = (s_reqlog_head + 1) % REQLOG_N;
    if (s_reqlog_n < REQLOG_N) s_reqlog_n++;
}
int net_print_recent_404(char out[][96], int max)
{
    int n = 0;
    for (int i = s_reqlog_n; i > 0 && n < max; i--) {
        int idx = (s_reqlog_head + REQLOG_N - i) % REQLOG_N;
        strncpy(out[n], s_reqlog[idx], 95); out[n][95] = '\0'; n++;
    }
    return n;
}
static esp_err_t err404_handler(httpd_req_t *req, httpd_err_code_t error)
{
    const char *m = (req->method == HTTP_POST) ? "POST" :
                    (req->method == HTTP_GET)  ? "GET"  :
                    (req->method == HTTP_PUT)  ? "PUT"  :
                    (req->method == HTTP_DELETE) ? "DELETE" : "?";
    reqlog_add(m, req->uri);
    ESP_LOGW(TAG, "404 未命中请求: %s %s (err=%d)", m, req->uri, (int)error);
    httpd_resp_send_err(req, error, NULL);
    return ESP_OK;
}


// 判断请求方是否来自本机热点(AP)子网：用于配网页动态提示应使用哪个地址
static bool peer_on_ap_subnet(httpd_req_t *req, const char *ap_ip)
{
    if (!ap_ip || !ap_ip[0] || strcmp(ap_ip, "0.0.0.0") == 0) return false;
    int fd = httpd_req_to_sockfd(req);
    if (fd < 0) return false;
    struct sockaddr_in peer;
    socklen_t len = sizeof(peer);
    if (getpeername(fd, (struct sockaddr *)&peer, &len) != 0) return false;
    uint32_t p = peer.sin_addr.s_addr;
    uint32_t a = inet_addr(ap_ip);
    return ((p ^ a) & 0x00FFFFFFu) == 0;   // 同 /24 即视为来自热点侧
}

// ---------- 管理密码（可选 Basic Auth） ----------
// 参考 WARMW00D/ESP32-S3-PrintServer 的 portal 密码思路：默认空=开放；设置后
// 对 /print、/config、/test、/infopage 等控制类路由启用 HTTP Basic Auth（login=admin）。
static void b64_encode(const char *in, int n, char *out)
{
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int o = 0, i = 0;
    while (i < n) {
        uint32_t v = (uint32_t)(unsigned char)in[i++] << 16;
        int rem = 2;
        if (i < n) { v |= (uint32_t)(unsigned char)in[i++] << 8; rem = 1; }
        if (i < n) { v |= (uint32_t)(unsigned char)in[i++]; rem = 0; }
        out[o++] = t[(v >> 18) & 0x3F];
        out[o++] = t[(v >> 12) & 0x3F];
        out[o++] = (rem >= 2) ? '=' : t[(v >> 6) & 0x3F];
        out[o++] = (rem >= 1) ? '=' : t[v & 0x3F];
    }
    out[o] = 0;
}

static bool portal_auth_ok(httpd_req_t *req)
{
    char pass[64];
    if (nvs_config_get_portal_pass(pass, sizeof(pass)) != ESP_OK) pass[0] = 0;
    if (pass[0] == 0) return true;   // 未设密码：开放
    char cred[80];
    int cl = snprintf(cred, sizeof(cred), "admin:%s", pass);
    char expect[128];
    b64_encode(cred, cl, expect);
    char hdr[200];
    // 注意：httpd_req_get_hdr_value_str 成功时返回 ESP_OK(0)，失败返回负值。
    // 必须以 != ESP_OK 判定失败，不能用返回长度 > 0 的写法。
    if (httpd_req_get_hdr_value_str(req, "Authorization", hdr, sizeof(hdr)) != ESP_OK) return false;
    char *sp = strchr(hdr, ' ');
    if (!sp) return false;
    return strcmp(sp + 1, expect) == 0;
}

// 在受保护路由开头调用：未通过认证则返回 401 并提示 Basic Auth
static bool portal_auth_guard(httpd_req_t *req)
{
    if (portal_auth_ok(req)) return true;
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"ESP32-Printer\"");
    httpd_resp_send(req, "Unauthorized", 12);
    return false;
}

// ---------- 内置网页（单引号属性，便于直接嵌入 C 字符串）----------
static const char INDEX_HTML[] =
"<html lang='zh'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>" ESP32PRINT_FW_VER " · 打印机配置</title>"
"<style>"
"body{font-family:sans-serif;max-width:480px;margin:24px auto;padding:0 16px;color:#222}"
"h1{font-size:20px}.card{border:1px solid #ddd;border-radius:10px;padding:14px;margin:14px 0}"
".ok{color:#0a0}.warn{color:#c60}label{display:block;margin:8px 0 4px;font-size:13px}"
"input,select{width:100%;padding:8px;box-sizing:border-box;border:1px solid #ccc;border-radius:6px}"
"button{margin-top:10px;padding:10px 16px;border:0;border-radius:8px;background:#06f;color:#fff}"
".row{display:flex;gap:8px} .row>*{flex:1}"
"a{color:#06f}</style></head><body>"
"<h1>" ESP32PRINT_FW_VER " · 无线打印桥</h1>"
"<div class='card' id='netguide' style='background:#fff7e6;border-color:#f0c36d;color:#7a5b00'>网络判断中…</div>"
"<div class='card' id='status'>状态加载中…</div>"
"<div class='card'><h3>① 连接家用 WiFi（让打印机加入局域网）</h3>"
"<label>选择 WiFi（搜索后可见）</label>"
"<div class='row'><select id='ssid'><option>点击“搜索”获取附近 WiFi</option></select>"
"<button style='flex:0 0 auto' onclick='scan()'>搜索</button></div>"
"<label>密码</label><input id='pass' type='password' placeholder='WiFi 密码'>"
"<button onclick='save()'>保存并连接</button><div id='msg'></div></div>"
"<div class='card'><a href='/print'>前往打印/发现页 →</a></div>"
"<div class='card'><h3>② 管理密码（可选）</h3>"
"<label>设置网页管理密码（留空=开放；设置后 /config、/setpass 需 Basic Auth，login=admin；打印页 /print 保持开放，便于直接打印）</label>"
"<div class='row'><input id='adminpass' type='password' placeholder='留空则开放'>"
"<button onclick='setPass()'>保存密码</button></div>"
"<div id='passmsg'></div></div>"
"<script>"
"async function load(){try{const r=await fetch('/status');if(!r.ok)throw new Error('HTTP '+r.status);const s=await r.json();let h='';"
"h+='<b>打印机(USB)：</b>'+(s.printer_connected?'<span class=ok>已连接 VID:'+s.vid+' PID:'+s.pid+'</span>':'<span class=warn>未连接（请检查 USB/Hub）</span>')+'<br>';"
"h+='<b>打印机型号：</b>'+(s.model||'-')+(s.make?(' (厂商:'+s.make+')'):'')+'<br>';"
"h+='<b>序列号：</b>'+(s.serial||'-')+'<br>';"
"if(s.printer_connected){h+='<b>打印机状态(PJL)：</b>'+(s.pjl_code==-2?'<span class=warn>未知/不支持</span>':(s.pjl_code==-1?'<span class=warn>未解析</span>':(s.pjl_issue?'<span class=warn>异常 CODE='+s.pjl_code+'</span>':'<span class=ok>正常 CODE=0</span>')))+(s.pjl_busy?' <span class=warn>(打印中)</span>':'')+'<br>';}"
"if(s.pjl_raw){h+='<b>PJL原始：</b><code>'+s.pjl_raw+'</code><br>';}"
"h+='<b>USB 总线设备：</b>'+s.usb_devices+' 个'+(s.usb_dev_list?'（'+s.usb_dev_list+'，P=打印机类 N=其他）':'')+'<br>';"
"if(!s.printer_connected){h+='<button onclick=\"wakeTry()\">尝试唤醒打印机</button><br>';}"
"h+='<b>蓝牙：</b>'+(s.bt_connected?'<span class=ok>已连接</span>':'<span class=warn>未连接</span>')+'<br>';"
"h+='<b>本机热点：</b>'+s.ap_ip+' (SSID: '+s.ap_ssid+')<br>';"
"h+='<b>局域网(LAN)：</b>'+(s.sta_connected?'<span class=ok>已联网 '+s.sta_ip+'</span>':'<span class=warn>未联网（用上方搜索连接）</span>')+'<br>';"
"h+='<b>mDNS 发现名：</b>'+s.mdns+(s.airprint?' <span class=ok>(AirPrint 支持)</span>':'')+'<br>';"
"h+='<b>发现服务(mDNS/WSD/IPP/LPD/RAW)：</b>'+(s.discovery?'<span class=ok>已开启</span>':'<span class=warn>未开启</span>')+'<br>';"
"h+='<b>打印端口：</b>RAW 9100 / IPP 631 / LPD 515 / WSD 3702<br>';"
"h+='<b>固件：</b>'+s.fw_ver+'　<b>A4 锁定：</b>'+(s.a4_lock?'<span class=ok>开（非 A4 输入也按 A4 输出）</span>':'<span class=warn>关（按输入纸型自适应）</span>')+'<br>';"
"h+='<b>能力扩展：</b>'+(s.media_ext?'<span class=ok>开（Letter/Legal/A5 + 600dpi）</span>':'纯 A4 / 300dpi')+'<br>';"
"h+='<b>待打印：</b>'+s.pending+' 字节 / 累计 '+s.printed_total+' 字节';"
"document.getElementById('status').innerHTML=h;"
"var g='';"
"if(s.client_on_ap){"
"g='<b>📶 你已连接 ESP32-Printer 热点</b><br>直连模式已开启DHCP，手机/电脑会自动获取IP。直接用本页打印即可（地址 <b>'+s.ap_ip+'</b>）。';"
"if(s.sta_connected) g+='<br>若改用连家里WiFi的设备打印，请用局域网地址 <b>'+s.sta_ip+'</b>。';"
"}else{"
"g='<b>🏠 你在家用/其他 WiFi</b><br>打印或添加打印机请用<b>局域网地址</b>：<span class=ok>'+s.sta_ip+'</span>（RAW 端口 9100）。<br><b>不要</b>用 '+s.ap_ip+'（它只对连本机热点的设备有效）。<br>'"
" +'<b>Windows 添加（推荐·最稳）：</b>设置→蓝牙和其他设备→打印机和扫描仪→添加打印机→“我需要的打印机不在列表中”→“使用 TCP/IP 地址或主机名添加”→填 '+s.sta_ip+'→端口类型选“标准 TCP/IP 端口”→协议 RAW 端口 9100→厂商 HP、驱动选 DeskJet 2130（或先用“通用/纯文本”）。<br><b>注意：</b>若直接在“添加设备”里点 WSD 自动发现的 ESP32 Print Bridge，可能提示“输入码无效”——本机 WSD 为实验性、未实现配对码握手；遇此请改用上方 TCP/IP 法即可正常添加并打印。';"
"}"
"document.getElementById('netguide').innerHTML=g;}catch(e){document.getElementById('status').innerHTML='<span class=warn>状态获取失败：'+((e&&e.message)?e.message:e)+'，正在重试…</span>';}}"
"async function scan(){const r=await fetch('/scan');const list=await r.json();"
"const sel=document.getElementById('ssid');sel.innerHTML='';"
"list.forEach(w=>{const o=document.createElement('option');o.value=w.ssid;o.text=w.ssid+' ('+w.rssi+'dBm,'+w.auth+')';sel.appendChild(o);});}"
"async function save(){const ssid=document.getElementById('ssid').value;const pass=document.getElementById('pass').value;"
"if(!ssid||ssid.indexOf('点击')===0){alert('请先搜索并选择 WiFi');return;}"
"const r=await fetch('/config',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'ssid='+encodeURIComponent(ssid)+'&pass='+encodeURIComponent(pass)});"
"const t=await r.text();document.getElementById('msg').innerText=t;}"
"async function wakeTry(){try{const r=await fetch('/wake',{method:'POST'});const j=await r.json();"
"if(j.ok){alert('已向打印机发送唤醒/复位序列（UEL+ESC E）');}"
"else{alert('无法唤醒：'+(j.reason||'未知')+'\\n'+(j.hint||''));}}catch(e){alert('请求失败：'+e);}load();}"
"async function setPass(){const p=document.getElementById('adminpass').value;"
"const r=await fetch('/setpass',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'pass='+encodeURIComponent(p)});"
"const t=await r.text();document.getElementById('passmsg').innerText=t;}"
"load();setInterval(load,3000);"
"</script></body></html>";

static const char PRINT_HTML[] =
"<html lang='zh'><head><meta charset='utf-8'>"
"<meta name='viewport' content='width=device-width,initial-scale=1'>"
"<title>打印</title><style>"
"body{font-family:sans-serif;max-width:480px;margin:24px auto;padding:0 16px;color:#222}"
"h2{font-size:18px}"
".note{background:#eef4ff;padding:10px;border-radius:8px;font-size:13px;line-height:1.6;margin:10px 0}"
"textarea{width:100%;height:140px}button{margin:6px 4px 0 0;padding:10px 12px;border-radius:8px;background:#06f;color:#fff;border:0}"
".sec{margin-top:16px}.sec b{font-size:14px}.msg{margin-top:10px;color:#06f}</style></head><body>"
"<h2>ESP32 无线打印（WiFi 直连）</h2>"
"<div class='note'>手机已连 <b>ESP32-Printer</b> 热点即可直接用本页打印，<b>无需安装 App</b>。<br>"
"本桥把收到的内容原样转发给 USB 打印机：纯文本直接打；也可发 ESC/POS 指令做排版/切纸。</div>"
"<div class='sec'><b>1) 直接打印文本</b><br>"
"<textarea id='txt'>Hello ESP32 Print Bridge!\n\n</textarea><br>"
"<button onclick='printText()'>打印文本</button></div>"
"<div class='sec'><b>2) 快速小票模板（含 ESC/POS 排版）</b><br>"
"<button onclick='tplReceipt()'>小票模板</button>"
"<button onclick='tplCenter()'>居中标题</button>"
"<button onclick='tplCut()'>切纸</button>"
"<button onclick='tplInit()'>初始化</button></div>"
"<div class='sec'><b>3) 上传文件（.prn / ESC-POS 字节流）</b><br>"
"<input type='file' id='file'><button onclick='printFile()'>打印文件</button></div>"
"<div class='sec'><b>4) 图片打印（手机/电脑浏览器直连，无需安装 App）</b><br>"
"<span class='note'>选一张图片，本页在浏览器里把它转成打印机可识别的黑白光栅(PCL)再发送，"
"适合 HP DeskJet 2130 这类“主机型”打印机。建议先点“打印测试方格图”验证能否出图。</span><br>"
"<label>图片</label><input type='file' id='imgfile' accept='image/*'><br>"
"<label>纸张</label><select id='paper'><option value='letter'>Letter (8.5x11)</option><option value='a4'>A4</option></select>"
"<label>分辨率</label><select id='dpi'><option value='150'>150 DPI（快/省）</option><option value='300' selected>300 DPI（清晰）</option></select><br>"
"<button onclick='printImage()'>打印图片</button>"
"<button onclick='printTestGrid()'>打印测试方格图</button></div>"
"<div class='msg' id='msg'></div><a href='/'>← 返回配置</a>"
"<script>"
"const api=async(b)=>{try{const r=await fetch('/print',{method:'POST',body:b});"
"const t=await r.text();document.getElementById('msg').innerText=(r.ok?'已发送：':'失败('+r.status+')：')+t;}catch(e){document.getElementById('msg').innerText='请求失败：'+e;}};"
"function printText(){api(\"\\x1BE\"+document.getElementById('txt').value+\"\\f\");}"
"function sendBytes(a){api(new Uint8Array(a));}"
"function tplInit(){sendBytes([0x1B,0x40]);}"
"function tplCut(){sendBytes([0x1B,0x40,0x1D,0x56,0x00]);}"
"function tplCenter(){const u=[0x1B,0x40,0x1B,0x61,0x01,0x1B,0x45,0x01];"
"const t=Array.from(new TextEncoder().encode('居中标题\\n'));"
"const e=[0x1B,0x45,0x00,0x1B,0x61,0x00,0x1D,0x56,0x00];"
"sendBytes(u.concat(t,e));}"
"function tplReceipt(){let p=[0x1B,0x40,0x1B,0x61,0x01,0x1B,0x45,0x01];"
"p=p.concat(Array.from(new TextEncoder().encode('*** 测试小票 ***\\n')));"
"p=p.concat([0x1B,0x45,0x00,0x1B,0x61,0x00]);"
"p=p.concat(Array.from(new TextEncoder().encode('名称      数量   金额\\n----------------\\n可乐      1    3.00\\n雪碧      2    6.00\\n----------------\\n合计     9.00\\n\\n谢谢惠顾!\\n\\n')));"
"p=p.concat([0x1D,0x56,0x00]);sendBytes(p);}"
"async function printFile(){const f=document.getElementById('file').files[0];if(!f){alert('请选择文件');return;}"
"const buf=await f.arrayBuffer();api(buf);}"
"async function printImage(){const f=document.getElementById('imgfile').files[0];if(!f){alert('请先选择图片');return;}"
"const dpi=parseInt(document.getElementById('dpi').value,10);const paper=document.getElementById('paper').value;"
"const im=await loadImg(f);const u8=imgToPcl(im,dpi,paper);api(u8);}"
"function printTestGrid(){const dpi=parseInt(document.getElementById('dpi').value,10);const paper=document.getElementById('paper').value;"
"const inch=paper==='a4'?[8.27,11.69]:[8.5,11];const W=Math.round(inch[0]*dpi);const im=makeGrid(W);const u8=imgToPcl(im,dpi,paper);api(u8);}"
"function loadImg(f){return new Promise((res,rej)=>{const r=new FileReader();r.onload=e=>{const im=new Image();im.onload=()=>res(im);im.onerror=rej;im.src=e.target.result;};r.onerror=rej;r.readAsDataURL(f);});}"
"function makeGrid(W){const c=document.createElement('canvas');c.width=W;c.height=Math.round(W*11/8.5);const x=c.getContext('2d');x.fillStyle='#fff';x.fillRect(0,0,c.width,c.height);x.fillStyle='#000';const step=Math.round(W/16);const lw=Math.max(1,Math.round(W/850));for(let i=0;i<=c.width;i+=step){x.fillRect(i,0,lw,c.height);}for(let i=0;i<=c.height;i+=step){x.fillRect(0,i,c.width,lw);}x.beginPath();x.arc(c.width/2,c.height/2,Math.round(W/8),0,7);x.lineWidth=Math.max(2,Math.round(W/400));x.stroke();return c;}"
"function imgToPcl(img,dpi,paper){"
"const inch=paper==='a4'?[8.27,11.69]:[8.5,11];"
"const W=Math.round(inch[0]*dpi);const H=Math.round((img.height/img.width)*W);"
"const c=document.createElement('canvas');c.width=W;c.height=H;const x=c.getContext('2d');x.fillStyle='#fff';x.fillRect(0,0,W,H);x.drawImage(img,0,0,W,H);"
"const d=x.getImageData(0,0,W,H).data;"
"const gray=new Float32Array(W*H);for(let i=0,p=0;i<W*H;i++,p+=4)gray[i]=0.299*d[p]+0.587*d[p+1]+0.114*d[p+2];"
"const rowBytes=Math.ceil(W/8);const bits=new Uint8Array(rowBytes*H);let bi=0;"
"for(let y=0;y<H;y++){for(let xx=0;xx<W;xx++){let v=gray[y*W+xx];const bit=v<128?1:0;if(bit)bits[(bi>>3)]|=(0x80>>(bi&7));bi++;const err=v-(bit?0:255);if(xx+1<W)gray[y*W+xx+1]+=err*7/16;if(y+1<H){if(xx>0)gray[(y+1)*W+xx-1]+=err*3/16;gray[(y+1)*W+xx]+=err*5/16;if(xx+1<W)gray[(y+1)*W+xx+1]+=err*1/16;}}}"
"const out=[];const C=(...a)=>{for(const e of a){if(typeof e==='number')out.push(e&0xFF);else for(let i=0;i<e.length;i++)out.push(e.charCodeAt(i)&0xFF);}};"
// PCL3GUI 头部序列逐字节复刻 HP hpcups 驱动（Pcl3Gui::StartPage），已在 DJ2130 实机验证出纸
"C('\\x1B','E');C('\\x1B&l1H');C('\\x1B&l0M');C('\\x1B&l'+(paper==='a4'?'26':'2')+'A');C('\\x1B*o1M');"
"C('\\x1B*o5W',13,3,0,0,0);C('\\x1B*g8W',[2,1,(dpi>>8)&255,dpi&255,(dpi>>8)&255,dpi&255,0,2]);"
"C('\\x1B&u'+dpi+'D');C('\\x1B*t'+dpi+'R');C('\\x1B*r'+W+'S');C('\\x1B*r1A');C('\\x1B*b2M');C('\\x1B*b0S');C('\\x1B*p0Y');C('\\x1B&l-2H');"
"for(let y=0;y<H;y++){const row=[];for(let b=0;b<rowBytes;b++)row.push(bits[y*rowBytes+b]&0xFF);const rle=pclRle(row);C('\\x1B*b'+rle.length+'W');for(const bb of rle)out.push(bb&0xFF);}"
"C('\\x1B*rC');C('\\x0C');C('\\x1B','E');C('\\x1B%-12345X');return new Uint8Array(out);}"
"function pclRle(src){const out=[];let i=0;const n=src.length;while(i<n){if(i+1<n&&src[i]===src[i+1]){let run=2;while(i+run<n&&src[i+run]===src[i]&&run<128)run++;out.push(257-run);out.push(src[i]&0xFF);i+=run;}else{const lit=[];while(i<n&&lit.length<128){if(i+1<n&&src[i]===src[i+1])break;lit.push(src[i]&0xFF);i++;}out.push((lit.length-1)&0xFF);for(const b of lit)out.push(b);}}return out;}"
"</script></body></html>";

// ---------- 处理器 ----------
static esp_err_t index_handler(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Connection", "close");
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, INDEX_HTML, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t print_page_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_send(req, PRINT_HTML, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t status_handler(httpd_req_t *req)
{
    // 关闭 HTTP 持久连接：浏览器每 3s 轮询 /status，若不关闭会长期占用 httpd 槽位，
    // 在 Windows WSD/IPP 发现并发时挤占 socket，诱发 accept(23) 风暴。
    httpd_resp_set_hdr(req, "Connection", "close");
    uint16_t vid = 0, pid = 0;
    usb_printer_get_vid_pid(&vid, &pid);
    bool on_ap = peer_on_ap_subnet(req, wifi_manager_get_ap_ip());

    // 注意：httpd worker 默认栈仅 4096，本 handler 的 JSON 缓冲较大，
    // 全部放到堆上，避免 httpd worker 爆栈导致连接被直接关闭（RemoteDisconnected）。
    // V1.2.1：新增 3 个 USB 诊断字段；V1.2.2：再增 ipp_job_attrs（最长 768B）
    // 留足余量避免长 mdns_q/ipp_http/ipp_job_attrs 把 JSON 截断成非法串。
    char *buf = malloc(6144);
    if (!buf) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    // USB 总线快照：区分“总线上根本没设备”和“有设备但不是打印机”
    usb_dev_info_t devs[USB_PRINTER_MAX_DEVS];
    int devs_n = usb_printer_list_devices(devs, USB_PRINTER_MAX_DEVS);
    char dev_list[224];
    int dn = 0;
    dev_list[0] = '\0';
    for (int i = 0; i < devs_n && dn < (int)sizeof(dev_list) - 32; i++) {
        dn += snprintf(dev_list + dn, sizeof(dev_list) - dn, "%s%04X:%04X%s",
                       i ? "," : "", devs[i].vid, devs[i].pid,
                       devs[i].is_printer ? "P" : "N");
    }
    int64_t last_scan = usb_printer_last_scan_ms();
    long long scan_age_s = 0;
    if (last_scan > 0) {
        int64_t now_ms = (int64_t)xTaskGetTickCount() * portTICK_PERIOD_MS;
        scan_age_s = (long long)((now_ms - last_scan) / 1000);
        if (scan_age_s < 0) scan_age_s = 0;
    }

    // 真实 USB 身份 + PJL 状态
    char mfr[64] = {0}, model[64] = {0}, ser[64] = {0};
    usb_printer_get_identity(mfr, sizeof(mfr), model, sizeof(model), ser, sizeof(ser));
    char pjl_raw[256] = {0};
    usb_printer_get_pjl_raw(pjl_raw, sizeof(pjl_raw));
    long pjl_code = usb_printer_get_pjl_code();
    int out_len = 0;
    const char *out_src = "none";
    ipp_server_last_out_doc(&out_len, &out_src);

    // 最近 mDNS 查询（诊断：观察 HP Print Service/Mopria 发现阶段到底在查什么）
    char mdns_q[384] = {0};
    {
        char qn[5][64];
        int nq = printer_discovery_recent_queries(qn, 5);
        int o = 0;
        for (int i = 0; i < nq; i++) {
            int w = snprintf(mdns_q + o, sizeof(mdns_q) - o, "%s%s",
                             i ? " | " : "", qn[i]);
            if (w < 0 || o + w >= (int)sizeof(mdns_q) - 1) break;
            o += w;
        }
    }

    // 最近收到的 IPP 操作（诊断：HP Print Service / HP Smart 握手请求）
    char ippops[512] = {0};
    {
        char on[8][64];
        int nq = ipp_server_recent_ops(on, 8);
        int o = 0;
        for (int i = 0; i < nq; i++) {
            int w = snprintf(ippops + o, sizeof(ippops) - o, "%s%s",
                             i ? " | " : "", on[i]);
            if (w < 0 || o + w >= (int)sizeof(ippops) - 1) break;
            o += w;
        }
    }
    // 最近 HTTP 404 路径（诊断：HP Smart 的 EWS 探测路径）
    char http404[512] = {0};
    {
        char rn[8][96];
        int nq = net_print_recent_404(rn, 8);
        int o = 0;
        for (int i = 0; i < nq; i++) {
            int w = snprintf(http404 + o, sizeof(http404) - o, "%s%s",
                             i ? " | " : "", rn[i]);
            if (w < 0 || o + w >= (int)sizeof(http404) - 1) break;
            o += w;
        }
    }
    // 最近 Get-Printer-Attributes 请求的 requested-attributes（诊断：HP 客户端缺哪些属性）
    char ippreq[512] = {0};
    {
        char rn[8][40];
        int nq = ipp_server_recent_req(rn, 8);
        int o = 0;
        for (int i = 0; i < nq; i++) {
            int w = snprintf(ippreq + o, sizeof(ippreq) - o, "%s%s",
                             i ? " | " : "", rn[i]);
            if (w < 0 || o + w >= (int)sizeof(ippreq) - 1) break;
            o += w;
        }
    }

    // 最近 IPP 连接传输形态（诊断：Mopria/系统打印服务「能发现但加不进去」）
    char ipphttp[768] = {0};
    {
        char rn[6][160];
        int nq = ipp_server_recent_http(rn, 6);
        int o = 0;
        for (int i = 0; i < nq; i++) {
            int w = snprintf(ipphttp + o, sizeof(ipphttp) - o, "%s%s",
                             i ? " | " : "", rn[i]);
            if (w < 0 || o + w >= (int)sizeof(ipphttp) - 1) break;
            o += w;
        }
    }

    int n = snprintf(buf, 6144,
        "{\"fw_ver\":\"%s\",\"media_ext\":%d,\"a4_lock\":%d,\"printer_connected\":%s,\"sim\":%s,\"usb_host_alive\":%s,\"vid\":\"0x%04X\",\"pid\":\"0x%04X\","
        "\"make\":\"%s\",\"model\":\"%s\",\"serial\":\"%s\","
        "\"pjl_code\":%ld,\"pjl_issue\":%s,\"pjl_busy\":%s,\"pjl_raw\":\"%s\",\"pjl_count\":%u,"
        "\"usb_devices\":%d,\"usb_dev_list\":\"%s\",\"usb_scan_count\":%u,\"usb_last_scan_s\":%lld,\"bus_reset\":%u,\"bus_pwr_fail\":%u,\"bus_pwr_err\":%d,\"offline_resets\":%u,\"y_mode\":%d,"
        "\"bt_connected\":%s,\"sta_connected\":%s,\"sta_ip\":\"%s\",\"ap_ip\":\"%s\","
        "\"ap_ssid\":\"%s\",\"ap_channel\":%d,\"ap_dhcp\":%d,\"ap_sta\":%d,\"ap_start\":%d,"
        "\"sta_ch\":%d,\"sta_rssi\":%d,\"sta_dis\":%u,\"sta_lock\":%s,"
        "\"discovery\":true,\"mdns\":\"esp32-printer.local\",\"airprint\":true,"
        "\"wsd\":true,\"wsd_port\":3702,"
        "\"ipp_port\":631,\"lpd_port\":515,\"raw_port\":9100,\"ipp_last_job\":%s,"
        "\"out_bytes\":%d,\"out_src\":\"%s\","
        "\"ringbuf\":%u,\"pending\":%u,\"printed_total\":%llu,"
        "\"free_heap\":%u,\"free_internal\":%u,\"min_free_heap\":%u,\"free_psram\":%u,"
        "\"prnid\":%d,\"mdns_q\":\"%s\",\"mdns_u\":%u,\"ippops\":\"%s\",\"http404\":\"%s\",\"ipp_req\":\"%s\",\"ipp_http\":\"%s\",\"ipp_job_attrs\":\"%s\",\"client_on_ap\":%s}",
        ESP32PRINT_FW_VER,
        ipp_server_get_media_ext(),
        ipp_server_get_media_lock(),
        usb_printer_is_connected() ? "true" : "false",
        usb_printer_is_sim() ? "true" : "false",
        usb_printer_host_alive() ? "true" : "false",
        vid, pid,
        mfr, model, ser,
        pjl_code,
        usb_printer_has_issue() ? "true" : "false",
        usb_printer_is_busy_printing() ? "true" : "false",
        pjl_raw, (unsigned)usb_printer_pjl_count(),
        devs_n, dev_list, (unsigned)usb_printer_scan_count(), scan_age_s,
        (unsigned)usb_printer_bus_reset_count(),
        (unsigned)usb_printer_bus_reset_power_fail(),
        (int)usb_printer_bus_reset_last_err(),
        (unsigned)usb_printer_offline_reset_count(),
        ipp_server_get_y_mode(),
        bt_spp_is_connected() ? "true" : "false",
        wifi_manager_is_sta_connected() ? "true" : "false",
        wifi_manager_get_sta_ip() ? wifi_manager_get_sta_ip() : "",
        wifi_manager_get_ap_ip(),
        WIFI_AP_SSID,
        wifi_manager_get_ap_channel(),
        wifi_manager_get_ap_dhcp_result(),
        wifi_manager_get_ap_sta_count(),
        wifi_manager_get_ap_start_count(),
        wifi_manager_get_sta_channel(),
        wifi_manager_get_sta_rssi(),
        wifi_manager_get_sta_disconnects(),
        wifi_manager_is_bssid_locked() ? "true" : "false",
        ipp_server_last_job_json(),
        out_len, out_src,
        (unsigned)print_bridge_capacity(),
        (unsigned)print_bridge_pending(),
        (unsigned long long)print_bridge_printed_total(),
        (unsigned)esp_get_free_heap_size(),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)esp_get_minimum_free_heap_size(),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
        printer_discovery_get_identity_mode(),
        mdns_q,
        (unsigned)printer_discovery_unicast_responses(),
        ippops,
        http404,
        ippreq,
        ipphttp,
        ipp_server_job_attrs(),
        on_ap ? "true" : "false");
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_send(req, buf, n);
    free(buf);
    return ESP_OK;
}

// ---------- 诊断端点：分页下载 ----------
// 【2026-11-06 修复】/lastout 38KB、/lastjob 142KB，原先用 2048B 的
// httpd_resp_send_chunk() 发，实测在约 5.5KB 处永久卡住：curl 超时、连接不关、
// worker 被占死，终止 chunk 发不出去，客户端拿不到完整文件。
// 试过两种改法都无效：① 固定 Content-Length + MSG_DONTWAIT 小分块 + 有限重试；
// ② 绕过 httpd 直接写 socket（httpd 会认为「响应未终结」而不关连接）。
// 根因是 sdkconfig 里 CONFIG_LWIP_TCP_SND_BUF_DEFAULT / TCP_WND_DEFAULT
// 都只有 5760 字节，单个 38KB~142KB 响应必然撑爆发送队列。
// 根治办法：每次请求只回一个小分片，用标准 httpd_resp_send() 发，由 httpd
// 自行管理 Content-Length 与连接关闭；客户端按 X-Doc-Total 循环拼接。
// 分片上限实测：256/512/1024B 全部一次成功；1536/2048/3072/4096B 都是
// 「收到响应头、正文 0B、连接不关」。故取 1024B，与 631 端口 IPP 的
// IPP_SND_CHUNK=1024 一致。
#define NP_SLICE_MAX  1024

static void np_query_int(httpd_req_t *req, const char *key, int *out, int dflt)
{
    *out = dflt;
    int qlen = httpd_req_get_url_query_len(req);
    if (qlen <= 0 || qlen >= 128) return;
    char q[128], v[24];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) return;
    if (httpd_query_key_value(q, key, v, sizeof(v)) == ESP_OK) *out = atoi(v);
}

// /lastout?off=N&len=M、/lastjob?off=N&len=M
// 无参数时默认返回第一片（off=0, len=1024），不会再产生大响应。
static esp_err_t np_send_slice(httpd_req_t *req, const char *tag, const char *src,
                               const uint8_t *doc, int total)
{
    int off = 0, len = NP_SLICE_MAX;
    np_query_int(req, "off", &off, 0);
    np_query_int(req, "len", &len, NP_SLICE_MAX);
    if (off < 0) off = 0;
    if (off > total) off = total;
    if (len <= 0 || len > NP_SLICE_MAX) len = NP_SLICE_MAX;
    if (off + len > total) len = total - off;

    char st[24], so[24], sl[24], disp[112];
    snprintf(st, sizeof(st), "%d", total);
    snprintf(so, sizeof(so), "%d", off);
    snprintf(sl, sizeof(sl), "%d", len);
    snprintf(disp, sizeof(disp), "attachment; filename=\"%s_%s_%d.bin\"", tag, src, total);
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Content-Disposition", disp);
    httpd_resp_set_hdr(req, "X-Doc-Total", st);
    httpd_resp_set_hdr(req, "X-Doc-Offset", so);
    httpd_resp_set_hdr(req, "X-Doc-Len", sl);
    httpd_resp_set_hdr(req, "X-Doc-Source", src);
    // 兼容旧脚本按这两个头判断来源/长度
    httpd_resp_set_hdr(req, "X-Out-Source", src);
    httpd_resp_set_hdr(req, "X-Out-Bytes", st);
    httpd_resp_set_hdr(req, "X-Job-Bytes", st);
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, len > 0 ? (const char *)doc + off : "", len);
}

// 下载最近一次 IPP 作业原文（诊断端点）。
// 手机提交的 PWG/Raster 内容决定后续能否在 ESP32 上做格式转换；
// 仅凭 /status 的 head/tail magic 无法判断，需取回全文分析。
static esp_err_t lastjob_handler(httpd_req_t *req)
{
    int len = 0;
    const uint8_t *doc = ipp_server_last_job_doc(&len);
    if (!doc || len <= 0) {
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_send(req, "no job captured yet", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    return np_send_slice(req, "lastjob", "ipp-job", doc, len);
}

// /lastout：下载「桥实际送往 USB 打印机的最终字节流」。
// 来源由 X-Out-Source 标明：
//   ipp-convert-pcl3gui  = WPS/Mopria 提交 PWG Raster，桥转换出的 PCL3GUI
//   ipp-raw-passthrough  = IPP 客户端直发已渲染好的字节（桥未转换）
//   raw9100-passthrough  = PC 端 HP 官方驱动经 9100 发来的原始 PCL3GUI（黄金参考）
static esp_err_t lastout_handler(httpd_req_t *req)
{
    int len = 0;
    const char *src = "none";
    const uint8_t *doc = ipp_server_last_out_doc(&len, &src);
    if (!doc || len <= 0) {
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        httpd_resp_send(req, "no output captured yet", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    return np_send_slice(req, "lastout", src, doc, len);
}

// 尝试唤醒打印机：仅当它仍在 USB 总线上且被认领时才有意义
static esp_err_t wake_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    if (!usb_printer_is_connected()) {
        usb_dev_info_t devs[USB_PRINTER_MAX_DEVS];
        int n = usb_printer_list_devices(devs, USB_PRINTER_MAX_DEVS);
        // 打印机不在总线上时，PJL/PCL 唤醒无意义。若总线上还有别的设备
        // （通常是一直带电的 HUB），说明是「ESP32 复位后下游未重新枚举」，
        // 这里顺带触发一次软件重插，让用户点「尝试唤醒」就能自动恢复。
        esp_err_t br = usb_printer_request_bus_reset();
        char m[400];
        int len = snprintf(m, sizeof(m),
            "{\"ok\":false,\"reason\":\"printer_not_on_bus\",\"usb_devices\":%d,"
            "\"bus_reset\":%s,\"bus_reset_count\":%u,"
            "\"hint\":\"打印机不在 USB 总线上，已触发 root port 软件重枚举；若数秒后仍离线，请按机身电源键并检查连接\"}",
            n, br == ESP_OK ? "true" : "false", (unsigned)usb_printer_bus_reset_count());
        httpd_resp_set_status(req, "409 Conflict");
        httpd_resp_send(req, m, len);
        return ESP_OK;
    }
    esp_err_t r = usb_printer_wake();
    char m[96];
    int len = snprintf(m, sizeof(m), "{\"ok\":%s,\"err\":%d}",
                       r == ESP_OK ? "true" : "false", (int)r);
    if (r != ESP_OK) httpd_resp_set_status(req, "500 Internal Server Error");
    httpd_resp_send(req, m, len);
    return ESP_OK;
}

// 软件重插 USB：让 root port 断电再上电，强制 HUB 及下游设备重新枚举。
// 用于「ESP32 复位后打印机一直开机却不在线」的场景，避免人工拔插线缆。
static esp_err_t busreset_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    esp_err_t r = usb_printer_request_bus_reset();
    char m[192];
    int len = snprintf(m, sizeof(m),
        "{\"ok\":%s,\"err\":%d,\"bus_reset_count\":%u,"
        "\"hint\":\"root port 已请求断电重上电，2~5 秒内查看 /status 的 printer_connected\"}",
        r == ESP_OK ? "true" : "false", (int)r,
        (unsigned)usb_printer_bus_reset_count());
    if (r != ESP_OK) httpd_resp_set_status(req, "409 Conflict");
    httpd_resp_send(req, m, len);
    return ESP_OK;
}

// 从表单(application/x-www-form-urlencoded)或 JSON 体中提取 ssid/pass
static void parse_cred(const char *body, char *ssid, char *pass)
{
    ssid[0] = '\0';
    pass[0] = '\0';
    if (body[0] == '{') {
        // 极简 JSON 解析：匹配 "ssid":"..." / "pass":"..."
        const char *p = strstr(body, "\"ssid\"");
        if (p) {
            p = strchr(p, ':');
            if (p) {
                p++;
                while (*p && (*p == ' ' || *p == '"')) p++;
                const char *e = strchr(p, '"');
                if (e) {
                    int l = (int)(e - p);
                    if (l > 0 && l < 33) { memcpy(ssid, p, l); ssid[l] = 0; }
                }
            }
        }
        p = strstr(body, "\"pass\"");
        if (p) {
            p = strchr(p, ':');
            if (p) {
                p++;
                while (*p && (*p == ' ' || *p == '"')) p++;
                const char *e = strchr(p, '"');
                if (e) {
                    int l = (int)(e - p);
                    if (l >= 0 && l < 65) { if (l) memcpy(pass, p, l); pass[l] = 0; }
                }
            }
        }
    } else {
        httpd_query_key_value(body, "ssid", ssid, 33);
        httpd_query_key_value(body, "pass", pass, 65);
    }
}

static esp_err_t config_handler(httpd_req_t *req)
{
    if (!portal_auth_guard(req)) return ESP_OK;
    char body[1024];
    int total = 0, r;
    while (total < (int)sizeof(body) - 1) {
        r = httpd_req_recv(req, body + total, sizeof(body) - 1 - total);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            break;
        }
        total += r;
        if (req->content_len && total >= req->content_len) break;
    }
    body[total] = '\0';

    char ssid[33] = {0}, pass[65] = {0};
    parse_cred(body, ssid, pass);
    if (ssid[0] == '\0') {
        httpd_resp_send(req, "缺少 ssid", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    nvs_config_set_wifi(ssid, pass);
    wifi_manager_try_connect(ssid, pass);
    char msg[128];
    snprintf(msg, sizeof(msg), "已保存并正在连接: %s", ssid);
    httpd_resp_send(req, msg, HTTPD_RESP_USE_STRLEN);
    return ESP_OK;
}

static esp_err_t print_post_handler(httpd_req_t *req)
{
    // 打印页不强制 Basic Auth：浏览器在原生 Basic Auth 登录后，fetch() 的 POST 往往不会
    // 自动携带凭据，会导致所有打印按钮返回 401 而“集体失效”。打印是核心功能，保持开放；
    // 敏感的配置类路由（/config、/setpass）仍受 Basic Auth 保护。
    httpd_resp_set_hdr(req, "Connection", "close");
    // 流式转发：逐块读取并阻塞入队，不缓冲整篇文件，因此支持任意大小（数 MB）的文档。
    // 环形缓冲满时入队阻塞，TCP 接收窗口收缩，发送方被自然限速，不会丢数据。
    uint8_t buf[1024];
    int total = 0, r;
    while (1) {
        r = httpd_req_recv(req, (char *)buf, sizeof(buf));
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            break;
        }
        esp_err_t ret = print_bridge_enqueue(buf, (size_t)r, pdMS_TO_TICKS(30000));
        if (ret != ESP_OK) {
            httpd_resp_send_500(req);
            return ESP_OK;
        }
        total += r;
        if (req->content_len && total >= req->content_len) break;
    }

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_send(req, "OK", 2);
    return ESP_OK;
}

// 扫描附近 WiFi，返回 JSON 列表（供配网页下拉）
static esp_err_t scan_handler(httpd_req_t *req)
{
    char json[2048];
    esp_err_t r = wifi_manager_scan(json, sizeof(json));
    if (r != ESP_OK) {
        httpd_resp_send(req, "[]", 2);
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_send(req, json, strlen(json));
    return ESP_OK;
}

// 打印测试页（PCL 序列），验证 USB→打印机通道是否通
static esp_err_t test_handler(httpd_req_t *req)
{
    if (!portal_auth_guard(req)) return ESP_OK;
    if (!usb_printer_is_connected()) {
        httpd_resp_send(req, "打印机未连接（USB），无法打印测试页。请检查 USB 线/Hub 与打印机电源，"
                             "或把打印机/Hub 从 OTG 口拔插一次以触发重新枚举。",
                        HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    // ESC E 复位/强调（清除打印机先前状态），随后 ASCII 文本，最后 FF 出纸
    static const uint8_t tpl[] = {
        0x1B, 0x45,                                                       // ESC E
        'H','P',' ','D','e','s','k','j','e','t',' ','2','1','3','0',' ',
        'U','S','B',' ','T','e','s','t','\n',
        'E','S','P','3','2',' ','P','r','i','n','t',' ','B','r','i','d','g','e','\n',
        '2','0','2','6','-','1','1','-','0','2','\n','\n',
        0x0C                                                              // FF 出纸
    };
    // 走统一打印队列（与 /print、9100、IPP 同一路径），避免并发写竞争且可观测
    esp_err_t r = print_bridge_enqueue(tpl, sizeof(tpl), pdMS_TO_TICKS(2000));
    if (r == ESP_OK) {
        httpd_resp_send(req, "测试页已加入打印队列，请检查打印机是否出纸（若出空白/乱码，说明通道正常，需用 HP 驱动发 PCL 数据）。",
                        HTTPD_RESP_USE_STRLEN);
    } else if (r == ESP_ERR_NO_MEM) {
        httpd_resp_send(req, "打印缓冲已满，请稍后重试。", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send_500(req);
    }
    return ESP_OK;
}

// 设置配置页管理口令。空口令 = 关闭认证（恢复开放）。
// 语义与参考项目一致：口令存 NVS，掉电保持。
static esp_err_t setpass_handler(httpd_req_t *req)
{
    char body[256];
    int total = 0, r;
    while (total < (int)sizeof(body) - 1) {
        r = httpd_req_recv(req, body + total, sizeof(body) - 1 - total);
        if (r <= 0) {
            if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
            break;
        }
        total += r;
        if (req->content_len && total >= req->content_len) break;
    }
    body[total] = '\0';

    char pass[64] = {0};
    httpd_query_key_value(body, "pass", pass, sizeof(pass));

    // 若已设置了口令，则修改/清除口令必须先通过认证，避免他人绕过口令关闭保护。
    char cur[64] = {0};
    if (nvs_config_get_portal_pass(cur, sizeof(cur)) == ESP_OK && cur[0] != '\0') {
        if (!portal_auth_guard(req)) return ESP_OK;
    }

    esp_err_t ret = nvs_config_set_portal_pass(pass);
    if (ret != ESP_OK) {
        httpd_resp_send(req, "保存失败，请重试", HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    if (pass[0] == '\0') {
        httpd_resp_send(req, "已清除管理密码，配置页恢复开放访问。", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send(req, "已保存管理密码。此后访问 /print、/config、/test 需输入用户名 admin 与该密码。",
                        HTTPD_RESP_USE_STRLEN);
    }
    return ESP_OK;
}

// 打印网络信息页：把 AP / LAN 两个地址与 Windows 添加步骤直接印在纸上，避免地址混淆
static esp_err_t infopage_handler(httpd_req_t *req)
{
    if (!usb_printer_is_connected()) {
        httpd_resp_send(req, "打印机未连接（USB），无法打印信息页。请检查 USB/Hub 与打印机电源。",
                        HTTPD_RESP_USE_STRLEN);
        return ESP_OK;
    }
    const char *sta = wifi_manager_get_sta_ip() ? wifi_manager_get_sta_ip() : "(STA 未联网)";
    const char *ap  = wifi_manager_get_ap_ip();
    char buf[640];
    int n = snprintf(buf, sizeof(buf),
        "\x1B\x45"   // ESC E 复位/强调
        "==== ESP32 Print Bridge ====\r\n"
        "AP (热点) 地址:  %s\r\n"
        "  手机/电脑连 ESP32-Printer 热点时用\r\n"
        "LAN(局域网)地址: %s\r\n"
        "  手机/电脑连家里WiFi时用\r\n"
        "规则: 用与你设备【同一网络】的地址!\r\n"
        "-- Windows 添加(最可靠)--\r\n"
        " 设置->蓝牙和设备->打印机和扫描仪\r\n"
        " ->添加手动->TCP/IP地址->填 %s\r\n"
        " ->标准端口 类型RAW 端口9100\r\n"
        " ->驱动选 HP DeskJet 2130\r\n"
        "-- 或 WSD自动发现 --\r\n"
        " Windows添加设备里点 'ESP32 Print\r\n"
        " Bridge' 即可(实验性)\r\n"
        "\r\n\x0C",   // FF 出纸
        ap, sta, sta);
    esp_err_t r = print_bridge_enqueue((uint8_t *)buf, (size_t)n, pdMS_TO_TICKS(2000));
    if (r == ESP_OK) {
        httpd_resp_send(req, "网络信息页已加入队列，请检查打印机出纸（纸上印有两个地址与Windows添加步骤）。",
                        HTTPD_RESP_USE_STRLEN);
    } else if (r == ESP_ERR_NO_MEM) {
        httpd_resp_send(req, "打印缓冲已满，请稍后重试。", HTTPD_RESP_USE_STRLEN);
    } else {
        httpd_resp_send_500(req);
    }
    return ESP_OK;
}

// 模拟打印机开关：无实体 USB 打印机时打开，用于端到端测试 发现→服务→打印桥
static esp_err_t sim_handler(httpd_req_t *req)
{
    char q[32] = {0};
    int qlen = httpd_req_get_url_query_len(req);
    bool on = true; // 默认开
    if (qlen > 0 && qlen < (int)sizeof(q)) {
        httpd_req_get_url_query_str(req, q, sizeof(q));
        char v[8] = {0};
        if (httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK) {
            on = (v[0] == '1' || v[0] == 't' || v[0] == 'T' || v[0] == 'y' || v[0] == 'Y');
        }
    }
    usb_printer_set_sim(on);
    char msg[64];
    snprintf(msg, sizeof(msg), "模拟打印机已%s", on ? "开启" : "关闭");
    httpd_resp_send(req, msg, strlen(msg));
    return ESP_OK;
}

// 对外身份模式（诊断/兼容开关）：/prnid?mode=0|1
// 0=通用 IPP Everywhere（默认，WPS/Mopria/系统打印服务已验证）
// 1=HP DeskJet 2130 series（HP Print Service 按型号库过滤，需 HP 身份才显示）
// 切换立即生效：mDNS TXT/实例名与 IPP printer-name/make-and-model/device-id
// 全部动态生成，无需重启任何服务。
static esp_err_t prnid_handler(httpd_req_t *req)
{
    char q[32] = {0};
    int qlen = httpd_req_get_url_query_len(req);
    int mode = printer_discovery_get_identity_mode();
    if (qlen > 0 && qlen < (int)sizeof(q)) {
        httpd_req_get_url_query_str(req, q, sizeof(q));
        char v[8] = {0};
        if (httpd_query_key_value(q, "mode", v, sizeof(v)) == ESP_OK) {
            mode = (v[0] == '1') ? 1 : 0;
            printer_discovery_set_identity_mode(mode);
        }
    }
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    char msg[96];
    snprintf(msg, sizeof(msg), "身份模式=%d (%s)", mode,
             mode ? "HP DeskJet 2130 series" : "IPP Everywhere");
    httpd_resp_send(req, msg, strlen(msg));
    return ESP_OK;
}

// PWG 行解码语义开关：/pwgmode?mode=0|1
// 0 = PWG 5102.4 §4.4 规范语义 + 行重复计数（默认，已实证正确）
// 1 = 旧 TIFF PackBits 语义（回退对照，用于验证/兼容非标准客户端）
// ESP32Print V1.1 / V1.2：能力声明与 A4 锁定开关
//   /paper?mode=0|1  扩展纸型/分辨率能力声明（默认 0 = 纯 A4/300dpi）
//   /paper?lock=0|1  A4 锁定（默认 1 = 非 A4 输入也按 A4 打印范围输出）
// 两个键都可选且互相独立：只传其中一个时，另一个保持当前值不变。
// 不带任何参数时等价于查询当前状态，不会重置任何开关。
static esp_err_t paper_handler(httpd_req_t *req)
{
    char q[64] = {0};
    int qlen = httpd_req_get_url_query_len(req);
    if (qlen > 0 && qlen < (int)sizeof(q)) {
        httpd_req_get_url_query_str(req, q, sizeof(q));
        char v[8] = {0};
        if (httpd_query_key_value(q, "mode", v, sizeof(v)) == ESP_OK &&
            (v[0] == '0' || v[0] == '1'))
            ipp_server_set_media_ext(v[0] - '0');
        memset(v, 0, sizeof(v));
        if (httpd_query_key_value(q, "lock", v, sizeof(v)) == ESP_OK &&
            (v[0] == '0' || v[0] == '1'))
            ipp_server_set_media_lock(v[0] - '0');
    }
    char msg[192];
    snprintf(msg, sizeof(msg),
             "{\"ok\":true,\"media_ext\":%d,\"a4_lock\":%d,\"note\":\"client must re-query capabilities\"}",
             ipp_server_get_media_ext(), ipp_server_get_media_lock());
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_send(req, msg, strlen(msg));
    return ESP_OK;
}

static esp_err_t pwgmode_handler(httpd_req_t *req)
{
    char q[32] = {0};
    int mode = 0;
    int qlen = httpd_req_get_url_query_len(req);
    if (qlen > 0 && qlen < (int)sizeof(q)) {
        httpd_req_get_url_query_str(req, q, sizeof(q));
        char v[8] = {0};
        if (httpd_query_key_value(q, "mode", v, sizeof(v)) == ESP_OK &&
            (v[0] == '0' || v[0] == '1')) mode = v[0] - '0';
    }
    ipp_server_set_pwg_mode(mode);
    char msg[128];
    snprintf(msg, sizeof(msg), "{\"ok\":true,\"pwg_mode\":%d}",
             ipp_server_get_pwg_mode());
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_send(req, msg, strlen(msg));
    return ESP_OK;
}

// PCL3GUI 空白行推进模式（诊断开关）：/pcly?mode=0|1|2
// 0=*bY<=200（默认，对齐 HP 驱动）；1=*bY<=1024（发 *b300Y 复现问题）；
// 2=不用 *bY、空白行逐行发送。用于同一份固件上打三张对照纸定案。
static esp_err_t pcly_handler(httpd_req_t *req)
{
    char q[32] = {0};
    int mode = 0;
    int qlen = httpd_req_get_url_query_len(req);
    if (qlen > 0 && qlen < (int)sizeof(q)) {
        httpd_req_get_url_query_str(req, q, sizeof(q));
        char v[8] = {0};
        if (httpd_query_key_value(q, "mode", v, sizeof(v)) == ESP_OK &&
            v[0] >= '0' && v[0] <= '2') mode = v[0] - '0';
    }
    ipp_server_set_y_mode(mode);
    const char *desc = mode == 0 ? "*bY<=200 (HP同构)" :
                       mode == 1 ? "*bY<=1024 (大Y复现)" : "无*bY逐行发送";
    char msg[128];
    snprintf(msg, sizeof(msg), "{\"ok\":true,\"y_mode\":%d,\"desc\":\"%s\"}",
             ipp_server_get_y_mode(), desc);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_send(req, msg, strlen(msg));
    return ESP_OK;
}

// ---------- 端口 80 IPP 反向代理 ----------
// 把端口 80 收到的 IPP 请求（/ipp/print）转发到本机 631 的 IPP 服务，再把响应原样回给
// 客户端。原因：部分系统打印服务/客户端在 DNS-SD 协商后会用 rp 路径落到“默认 80 端口”
// 发送 IPP（而非 SRV 声明的 631），若 80 直接 404 则握手失败（IPP_NOT_FOUND）。反向代理
// 让 80 与 631 的 IPP 行为一致。
// 转发时注入 X-Esp32-Local-Ip:<本机接口IP>，让 631 端 IPP 服务据此构造可达的
// printer-uri / job-uri（见 ipp_server.c conn_local_ip 对 loopback 的处理）。
static esp_err_t ipp_proxy_handler(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Connection", "close");

    // 1) 真实客户端落在本机哪张网卡（AP / LAN），作为接口 IP 透传给 631
    char local_ip[16];
    {
        // 预填合法默认（STA/LAN 优先，回退 AP/固定值），避免 fd/getpeername
        // 异常时把未初始化栈字节(0xA5)当成本机 IP，污染 631 端的 printer-uri。
        const char *st0 = wifi_manager_get_sta_ip();
        const char *ap0 = wifi_manager_get_ap_ip();
        snprintf(local_ip, sizeof(local_ip), "%s",
                 st0 ? st0 : (ap0 && ap0[0] ? ap0 : "192.168.4.1"));
    }
    const char *ap = wifi_manager_get_ap_ip();
    int fd = httpd_req_to_sockfd(req);
    if (fd >= 0) {
        struct sockaddr_in peer; socklen_t pl = sizeof(peer);
        if (getpeername(fd, (struct sockaddr *)&peer, &pl) == 0 && peer.sin_family == AF_INET) {
            uint32_t p = peer.sin_addr.s_addr;
            uint32_t a = inet_addr((ap && ap[0]) ? ap : "192.168.4.1");
            if (((p ^ a) & 0x00FFFFFFu) == 0)
                snprintf(local_ip, sizeof(local_ip), "%s", (ap && ap[0]) ? ap : "192.168.4.1");
            else {
                const char *st = wifi_manager_get_sta_ip();
                snprintf(local_ip, sizeof(local_ip), "%s", (st && st[0]) ? st : ((ap && ap[0]) ? ap : "192.168.4.1"));
            }
        }
    }
    if (!local_ip[0]) snprintf(local_ip, sizeof(local_ip), "%s", (ap && ap[0]) ? ap : "192.168.4.1");

    // 2) 连接本机 631
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) { httpd_resp_send_500(req); return ESP_OK; }
    struct timeval tv = { .tv_sec = 30, .tv_usec = 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    struct sockaddr_in daddr = {0};
    daddr.sin_family = AF_INET; daddr.sin_addr.s_addr = inet_addr("127.0.0.1"); daddr.sin_port = htons(631);
    if (connect(s, (struct sockaddr*)&daddr, sizeof(daddr)) != 0) { close(s); httpd_resp_send_500(req); return ESP_OK; }

    const char *method = (req->method == HTTP_POST) ? "POST" :
                         (req->method == HTTP_GET)  ? "GET"  :
                         (req->method == HTTP_OPTIONS) ? "OPTIONS" :
                         (req->method == HTTP_HEAD) ? "HEAD" : "POST";

    // 3) 构造转发请求：请求行 + 必要头，注入接口 IP；body 用 chunked 重发
    //    （httpd 已把进来的 chunked 解码，这里统一以 chunked 发给 631，631 两种都支持）
    char fwd[512];
    int fl = snprintf(fwd, sizeof(fwd),
        "%s %s HTTP/1.1\r\nHost: 127.0.0.1:631\r\nConnection: close\r\n"
        "Content-Type: application/ipp\r\n"
        "X-Esp32-Local-Ip: %s\r\nTransfer-Encoding: chunked\r\n\r\n",
        method, req->uri, local_ip);
    if (send(s, fwd, fl, 0) != fl) { close(s); httpd_resp_send_500(req); return ESP_OK; }

    // 4) 流式转发 body
    uint8_t buf[1024];
    int r;
    while ((r = httpd_req_recv(req, (char*)buf, sizeof(buf))) > 0) {
        char chdr[16]; int cl = snprintf(chdr, sizeof(chdr), "%x\r\n", r);
        if (send(s, chdr, cl, 0) != cl) { close(s); httpd_resp_send_500(req); return ESP_OK; }
        if (send(s, buf, r, 0) != r)     { close(s); httpd_resp_send_500(req); return ESP_OK; }
        if (send(s, "\r\n", 2, 0) != 2)  { close(s); httpd_resp_send_500(req); return ESP_OK; }
    }
    if (send(s, "0\r\n\r\n", 5, 0) != 5) { close(s); return ESP_OK; }

    // 5) 读回 631 的完整响应，缓冲后一次性以 Content-Length 发回客户端。
    //    旧实现用 chunked 回传；部分 Mopria / Java HTTP 栈对 IPP 应答的
    //    chunked 编码兼容不佳，会判「打印机信息无法获取」。631 侧应答恒带
    //    Content-Length 且体积很小（属性应答约 2.7KB），缓冲后一次发出最稳。
    const int cap = 16384;
    uint8_t *rb = malloc(cap);
    if (!rb) { close(s); httpd_resp_send_500(req); return ESP_OK; }
    int got = 0, hl = -1;
    while (got < cap - 1) {
        int n = recv(s, (char*)rb + got, cap - got, 0);
        if (n <= 0) break;
        got += n;
        for (int i = 0; i + 3 < got; i++)
            if (rb[i]=='\r' && rb[i+1]=='\n' && rb[i+2]=='\r' && rb[i+3]=='\n') { hl = i + 4; break; }
        if (hl >= 0) break;
    }
    if (hl < 0) { free(rb); close(s); httpd_resp_send_500(req); return ESP_OK; }

    int clen = -1;
    {
        char hh[512];
        int hn = (hl < (int)sizeof(hh) - 1) ? hl : (int)sizeof(hh) - 1;
        memcpy(hh, rb, hn); hh[hn] = 0;
        char *cl = strstr(hh, "Content-Length:");
        if (cl) clen = atoi(cl + 15);
    }
    int want = (clen > 0) ? hl + clen : -1;
    while (want > got && got < cap) {
        int n = recv(s, (char*)rb + got, cap - got, 0);
        if (n <= 0) break;
        got += n;
    }
    int body = got - hl;
    if (clen > 0 && body > clen) body = clen;
    if (body < 0) body = 0;
    httpd_resp_set_status(req, "200 OK");
    httpd_resp_set_type(req, "application/ipp");
    httpd_resp_send(req, (const char*)rb + hl, body);   // 自动带 Content-Length
    free(rb);
    close(s);
    return ESP_OK;
}

// ---------- 启动 HTTP 服务器 ----------
esp_err_t net_print_start(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    // 【2026-11-06 修复 Mopria 80 端口 404】下方 uris[] 共 26 项，而旧值 20 会让
    // 第 21 项起静默注册失败（httpd_register_uri_handler 返回 ESP_ERR_HTTPD_HANDLERS_FULL
    // 但旧循环未检查返回值）。排在末尾的 /ipp/print、/ipp、/wsd/* 全部失效，
    // 于是按 mDNS rp=ipp/print 落到默认 80 端口的 Mopria Print Service 收到 404，
    // 表现为「打印机信息无法获取 / 无法打印」；直连 631 的 WPS 则完全正常。
    config.max_uri_handlers = 40;
    // 全局 LWIP_MAX_SOCKETS 已抬到 24，为 IPP(631)/LPD(515)/TCP9100/SNMP/WSD/mDNS
    // 等其它服务预留 socket；httpd 自身限制为 12 个客户端槽位（另含 3 个内部），
    // 既给网页轮询+WSD 发现留足余量，又不抢占其它服务所需的 fd。
    config.max_open_sockets = 12;
    // 收紧收发超时：空闲持久连接（即便客户端请求 keep-alive）最长 5s 即被回收，
    // 远低于默认 10s，避免半开连接长期占用槽位。配合 handler 内显式
    // "Connection: close" 头，绝大多数请求在响应后立即释放 socket。
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;
    // 默认 4096 偏小：/status 等 handler 需组装较大 JSON，栈不足会直接关闭连接
    config.stack_size = 8192;
    // 应对连接风暴：开启 LRU 回收。当并发连接达到 max_open_sockets 时，自动关闭
    // 最久未活动的连接以接纳新连接，避免 httpd_accept_conn: error in accept (23)
    // 刷屏、并导致 /status 与 IPP/LPD 等 HTTP 类打印路径全部不可用。
    config.lru_purge_enable = true;

    esp_err_t ret = httpd_start(&s_server, &config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "HTTP 服务器启动失败: %d", ret);
        return ret;
    }

    httpd_uri_t uris[] = {
        { .uri = "/",            .method = HTTP_GET,  .handler = index_handler,     .user_ctx = NULL },
        { .uri = "/print",       .method = HTTP_GET,  .handler = print_page_handler, .user_ctx = NULL },
        { .uri = "/status",      .method = HTTP_GET,  .handler = status_handler,     .user_ctx = NULL },
        { .uri = "/lastjob",     .method = HTTP_GET,  .handler = lastjob_handler,    .user_ctx = NULL },
        { .uri = "/lastout",     .method = HTTP_GET,  .handler = lastout_handler,    .user_ctx = NULL },
        { .uri = "/config",      .method = HTTP_POST, .handler = config_handler,     .user_ctx = NULL },
        { .uri = "/scan",        .method = HTTP_GET,  .handler = scan_handler,       .user_ctx = NULL },
        { .uri = "/test",        .method = HTTP_POST, .handler = test_handler,       .user_ctx = NULL },
        { .uri = "/infopage",    .method = HTTP_POST, .handler = infopage_handler,   .user_ctx = NULL },
        { .uri = "/infopage",    .method = HTTP_GET,  .handler = infopage_handler,   .user_ctx = NULL },
        { .uri = "/sim",         .method = HTTP_GET,  .handler = sim_handler,        .user_ctx = NULL },
        { .uri = "/pcly",        .method = HTTP_GET,  .handler = pcly_handler,       .user_ctx = NULL },
        { .uri = "/pwgmode",     .method = HTTP_GET,  .handler = pwgmode_handler,    .user_ctx = NULL },
        { .uri = "/paper",       .method = HTTP_GET,  .handler = paper_handler,      .user_ctx = NULL },
        { .uri = "/prnid",       .method = HTTP_GET,  .handler = prnid_handler,      .user_ctx = NULL },
        { .uri = "/prnid",       .method = HTTP_POST, .handler = prnid_handler,      .user_ctx = NULL },
        { .uri = "/wake",        .method = HTTP_GET,  .handler = wake_handler,       .user_ctx = NULL },
        { .uri = "/wake",        .method = HTTP_POST, .handler = wake_handler,       .user_ctx = NULL },
        { .uri = "/busreset",    .method = HTTP_GET,  .handler = busreset_handler,   .user_ctx = NULL },
        { .uri = "/busreset",    .method = HTTP_POST, .handler = busreset_handler,   .user_ctx = NULL },
        { .uri = "/print",       .method = HTTP_POST, .handler = print_post_handler, .user_ctx = NULL },
        { .uri = "/wsd/metadata",.method = HTTP_GET,  .handler = wsd_metadata_handler, .user_ctx = NULL },
        // WSD Discovery Proxy 稳定端点：Adobe/Mopria/Windows 会 POST SOAP Probe 到这里，
        // 旧实现 404 会让客户端判「打印机目前无法使用」。
        { .uri = "/StableWSDiscoveryEndpoint/schemas-xmlsoap-org_ws_2005_04_discovery",
          .method = HTTP_POST, .handler = wsd_probe_http_handler, .user_ctx = NULL },
        { .uri = "/wsd/print",   .method = HTTP_POST, .handler = wsd_print_handler,  .user_ctx = NULL },
        { .uri = "/wsd/print",   .method = HTTP_GET,  .handler = wsd_print_handler,  .user_ctx = NULL },
        { .uri = "/setpass",     .method = HTTP_POST, .handler = setpass_handler,     .user_ctx = NULL },
        // 端口 80 的 IPP 反向代理：让误把 IPP 发到 80 的系统打印服务也能握手成功
        { .uri = "/ipp/print",   .method = HTTP_ANY,  .handler = ipp_proxy_handler,   .user_ctx = NULL },
        { .uri = "/ipp",         .method = HTTP_ANY,  .handler = ipp_proxy_handler,   .user_ctx = NULL },
    };
    for (int i = 0; i < (int)(sizeof(uris) / sizeof(uris[0])); i++) {
        esp_err_t ur = httpd_register_uri_handler(s_server, &uris[i]);
        if (ur != ESP_OK) {
            ESP_LOGE(TAG, "URI 注册失败[%d]: %s method=%d err=%d（检查 max_uri_handlers）",
                     i, uris[i].uri, (int)uris[i].method, (int)ur);
        }
    }
    // 未命中 URI 一律走 404 错误处理器，记录 APP 实际请求的 EWS 路径用于诊断
    httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, err404_handler);

    // 启动原始 TCP/9100 打印服务
    BaseType_t ok = xTaskCreate(tcp_print_task, "tcp_print", 4096, NULL, 4, NULL);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "创建 TCP 打印任务失败");
    }

    ESP_LOGI(TAG, "HTTP 服务已启动(端口80)，TCP 打印端口 9100");
    return ESP_OK;
}

// ---------- 原始 TCP/9100 打印服务（JetDirect 风格）----------
static void tcp_print_task(void *arg)
{
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        ESP_LOGE(TAG, "socket 创建失败");
        vTaskDelete(NULL);
        return;
    }
    int opt = 1;
    setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(9100);

    if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "绑定 9100 失败");
        close(listen_fd);
        vTaskDelete(NULL);
        return;
    }
    listen(listen_fd, 4);
    ESP_LOGI(TAG, "TCP/9100 打印服务监听中");

    while (1) {
        int cli = accept(listen_fd, NULL, NULL);
        if (cli < 0) continue;
        ESP_LOGI(TAG, "TCP 打印客户端接入");
        // 抓取 PC 端 HP 官方驱动生成的 PCL3GUI 测试页流，作为 /lastout 的黄金参考。
        ipp_server_out_begin("raw9100-passthrough");
        uint8_t buf[512];
        int n;
        while ((n = recv(cli, buf, sizeof(buf), 0)) > 0) {
            ipp_server_out_feed(buf, n);
            // 阻塞式入队：缓冲满时由 TCP 流控限速，避免数 MB 大文档在 USB 写入速度
            // 慢于网络接收时丢数据（容量仅作平滑用，与文件大小无关）。
            print_bridge_enqueue(buf, n, pdMS_TO_TICKS(30000));
        }
        close(cli);
        ipp_server_out_end();
        ESP_LOGI(TAG, "TCP 打印客户端断开");
    }
}
