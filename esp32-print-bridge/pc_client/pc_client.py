#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
ESP32-S3 无线打印桥 —— PC 客户端
通过 WiFi(TCP/9100) 或 蓝牙 BLE GATT 把文本/文件发给打印机。

固件蓝牙侧为 BLE GATT 串口服务（ESP32-S3 不支持经典蓝牙 SPP）：
  - 广播名:  ESP32-Printer（可在设备端 NVS 修改）
  - 服务 UUID: 0000FF10-0000-1000-8000-00805F9B34FB
  - RX 特征:   0000FF11-...（客户端写入打印数据）

依赖：
  pip install bleak

示例：
  # WiFi 发送文本
  python pc_client.py --host 192.168.4.1 --text "你好，打印机"

  # WiFi 发送文件（ESC/POS 字节流 / .prn / 图片点阵等）
  python pc_client.py --host 192.168.4.1 --file receipt.prn

  # 蓝牙 BLE 发送（按名字自动扫描，也可给 MAC 地址）
  python pc_client.py --bt --file receipt.prn
  python pc_client.py --bt AA:BB:CC:DD:EE:FF --text "test"
"""
import argparse
import asyncio
import os
import socket
import sys

DEFAULT_PORT = 9100
BLE_NAME_PREFIX = "ESP32-Printer"
BLE_SVC_UUID = "0000ff10-0000-1000-8000-00805f9b34fb"
BLE_RX_UUID = "0000ff11-0000-1000-8000-00805f9b34fb"


def send_tcp(host: str, port: int, data: bytes):
    with socket.create_connection((host, port), timeout=10) as s:
        s.sendall(data)
    print(f"[TCP] 已发送 {len(data)} 字节 -> {host}:{port}")


def _is_mac(addr: str) -> bool:
    return len(addr) == 17 and addr.count(":") == 5


async def _ble_send(addr: str, data: bytes, chunk: int, delay: float):
    from bleak import BleakClient, BleakScanner

    device = None
    if addr and _is_mac(addr):
        # 直接按地址连接（Windows 需先扫描到该设备）
        print(f"[BLE] 按地址连接 {addr} ...")
        device = await BleakScanner.find_device_by_address(addr, timeout=10.0)
    else:
        name = addr or BLE_NAME_PREFIX
        print(f"[BLE] 扫描设备（名字前缀: {name}）...")
        device = await BleakScanner.find_device_by_filter(
            lambda d, ad: (d.name or "").startswith(name)
            or BLE_SVC_UUID in (ad.service_uuids or []),
            timeout=10.0,
        )
    if device is None:
        print("[BLE] 未找到打印桥设备。请确认设备已上电并处于广播状态。")
        sys.exit(1)
    print(f"[BLE] 找到设备: {device.name} ({device.address})，连接中...")

    async with BleakClient(device) as client:
        print(f"[BLE] 已连接，MTU={client.mtu_size}")
        # 分块写入 RX 特征（BLE 单次写入受 MTU 限制）
        eff = max(20, min(chunk, client.mtu_size - 3))
        total = 0
        for i in range(0, len(data), eff):
            await client.write_gatt_char(BLE_RX_UUID, data[i:i + eff], response=False)
            total += len(data[i:i + eff])
            if delay:
                await asyncio.sleep(delay)
        print(f"[BLE] 已发送 {total}/{len(data)} 字节 -> {device.name}")


def send_bt(addr: str, data: bytes, chunk: int = 20, delay: float = 0.01):
    try:
        asyncio.run(_ble_send(addr, data, chunk, delay))
    except ImportError:
        print("[BLE] 缺少 bleak 库，请先安装: pip install bleak")
        sys.exit(1)


def main():
    ap = argparse.ArgumentParser(description="ESP32 打印桥 PC 客户端")
    ap.add_argument("--host", help="打印机 IP（WiFi/TCP 模式）")
    ap.add_argument("--port", type=int, default=DEFAULT_PORT, help="TCP 端口，默认 9100")
    ap.add_argument("--bt", nargs="?", const="", metavar="ADDR",
                    help="蓝牙 BLE 模式：可选设备名或 MAC；缺省自动扫描 'ESP32-Printer'")
    ap.add_argument("--chunk", type=int, default=20,
                    help="BLE 每包字节数，默认 20（受 MTU 限制，可调大到 244）")
    ap.add_argument("--text", help="要打印的文本（UTF-8）")
    ap.add_argument("--file", help="要打印的文件路径（按字节原样发送）")
    args = ap.parse_args()

    if args.file:
        if not os.path.exists(args.file):
            print(f"文件不存在: {args.file}")
            sys.exit(1)
        with open(args.file, "rb") as f:
            data = f.read()
    elif args.text is not None:
        data = args.text.encode("utf-8", errors="replace")
    else:
        ap.print_help()
        sys.exit(1)

    if args.bt is not None:
        send_bt(args.bt, data, chunk=args.chunk)
    elif args.host:
        send_tcp(args.host, args.port, data)
    else:
        print("必须通过 --host(WiFi) 或 --bt(蓝牙BLE) 指定目标")
        sys.exit(1)


if __name__ == "__main__":
    main()
