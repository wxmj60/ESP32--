#ifndef IPP_SERVER_H
#define IPP_SERVER_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// IPP（Internet Printing Protocol）服务器，端口 631。
// 让 Windows/macOS/Android/iOS 的打印框架通过 mDNS 发现本机后，能“添加打印机”
// 并把打印作业文档（由客户端驱动生成）转发给 USB 打印机。
// 注：ESP32 不做文档栅格化；客户端需安装 HP DJ2130 驱动，由驱动把文档转成
// 打印机可识别的 PCL/光栅数据后再经本服务下发。

esp_err_t ipp_server_start(void);

// 最近一次 IPP 作业的诊断信息（已格式化好的 JSON 对象字符串）。
// 含 document-format、文档前 16 字节 magic、末尾 8 字节、送入打印桥的字节数，
// 供 /status 暴露，用于定位「能连上但不出纸」时客户端到底提交了什么格式。
// 未收到过作业时返回 "{}"。
const char *ipp_server_last_job_json(void);

// 最近一次作业文档原文（仅文档体，不含 IPP 属性段），最多 64KB。
// 由 /lastjob 下载到 PC 侧分析 PDF / PWG Raster / URF 的真实结构。
// 无作业或作业尚未完成时返回 NULL，len 置 0。返回的指针由本模块持有，调用方不得释放。
const uint8_t *ipp_server_last_job_doc(int *len);

// ==== 输出字节流捕获（送往 USB 打印机的最终 PCL3GUI 流）====
// /lastjob = 进桥的输入文档（PWG Raster / URF / 原始字节）；
// /lastout = 出桥的输出命令流（桥转换出的 PCL3GUI，或 9100 透传的 HP 驱动输出）。
// 两者配对即可字节级验证「WPS/Mopria 文档是否在桥上正确转成 PCL3GUI」，
// 并与 PC 端 HP 官方驱动生成的测试页流逐命令对照。
// 供 9100 RAW 透传通道使用：连接建立时 begin、每次 recv 后 feed、断开时 end。
void ipp_server_out_begin(const char *src);
void ipp_server_out_feed(const uint8_t *data, int len);
void ipp_server_out_end(void);
// 返回指针由本模块持有，调用方不得释放；src 标明本轮流来源。
const uint8_t *ipp_server_last_out_doc(int *len, const char **src);

// ==== PCL3GUI 空白行推进模式（诊断开关）====
// DJ2130 对 ESC*b#Y 的参数范围尚未确认：HP 官方驱动单次最大 217，
// 而桥 600dpi 版会发出 18 个 *b300Y。用本开关在同一份固件上打三张对照纸定案：
//   0 = *bY 单次 <= 200（对齐 HP 驱动，默认）
//   1 = *bY 单次 <= 1024（会发 *b300Y，用于复现「纸中部无条纹」）
//   2 = 完全不用 *bY，空白行逐行发 *b#W
void ipp_server_set_y_mode(int mode);
int  ipp_server_get_y_mode(void);

// ==== PWG Raster 行解码语义开关 ====
// 0 = PWG 5102.4 §4.4 规范语义 + 每行 repetition count（默认）
// 1 = 旧 TIFF PackBits 语义（回退对照）
void ipp_server_set_pwg_mode(int mode);
int  ipp_server_get_pwg_mode(void);

// ==== ESP32Print V1.1：扩展纸型/分辨率能力声明 ====
// 0 = 仅 A4/300dpi（V1.0 能力应答，默认）；1 = 额外声明 Letter/Legal/A5 + 600dpi。
void ipp_server_set_media_ext(int on);
int  ipp_server_get_media_ext(void);

// ==== ESP32Print V1.2：A4 锁定 ====
// 1（默认）= 非 A4 输入也按 A4 几何输出 ESC&l26A，避免客户端缓存 Letter 时
// 把 A4 源页缩放适配成 Letter 光栅、再打在 A4 纸上造成比例失衡；
// 0 = 恢复 V1.1 的「按客户端页头规格自适应」，供换纸型或跑基准回归使用。
// 运行时 /paper?lock=0|1 切换；与 media_ext 互相独立。
void ipp_server_set_media_lock(int on);
int  ipp_server_get_media_lock(void);

// 最近收到的 IPP 操作码（诊断：观察 HP Print Service / HP Smart 实际发的握手请求）。
// 按从新到旧填充 out[0..max-1]，返回实际条数。
int ipp_server_recent_ops(char out[][64], int max);

// 最近 Get-Printer-Attributes 请求里客户端要求的 requested-attributes（诊断：缺哪些属性）。
// 按从新到旧填充 out[0..max-1]，返回实际条数。
int ipp_server_recent_req(char out[][40], int max);
// 抓到过 requested-attributes 的 Get-Printer-Attributes 次数（>0 表示客户端确实发了属性清单）。
int ipp_server_req_count(void);

// ==== ESP32Print V1.2.2：Print-Job 的 job template 属性清单（诊断）====
// 返回最近一次 Print-Job 请求里的属性名，media*/PageSize/resolution/document-format
// 等属性附可读值；若整个请求没有任何 media* 属性，字符串以 NO_MEDIA_ATTR 结尾。
// 用于区分「客户端声明了 A4 但渲染层改用 Letter」与「客户端根本没声明纸型」。
const char *ipp_server_job_attrs(void);

// 最近 IPP 连接的传输形态诊断（来源/方法/路径/CL/chunked/Expect/原始头16字节/重同步偏移/op）。
// 按从新到旧填充 out[0..max-1]，返回实际条数。
int ipp_server_recent_http(char out[][160], int max);

#ifdef __cplusplus
}
#endif

#endif // IPP_SERVER_H
