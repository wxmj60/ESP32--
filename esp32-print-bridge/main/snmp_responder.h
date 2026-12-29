#ifndef SNMP_RESPONDER_H
#define SNMP_RESPONDER_H

#include "esp_err.h"

// 启动 SNMPv1 应答器（UDP 161）。
// 作用：应答 Windows「标准 TCP/IP 端口(RAW)」默认开启的 SNMP 状态轮询
// （sysDescr / hrPrinterStatus / hrPrinterDetectedErrorState / Printer-MIB 等），
// 让 Windows 判定本设备“在线/就绪”，消除「打印机状态错误、无法打印测试页」的问题。
esp_err_t snmp_responder_start(void);

#endif // SNMP_RESPONDER_H
