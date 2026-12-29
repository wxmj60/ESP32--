package com.example.printbridge

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.os.ParcelUuid
import android.widget.Button
import android.widget.EditText
import android.widget.GridLayout
import android.widget.TextView
import java.net.Socket
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.UUID
import org.json.JSONArray

class MainActivity : Activity() {

    // 固件 BLE GATT 串口服务（ESP32-S3 不支持经典蓝牙 SPP）
    private val SVC_UUID: UUID = UUID.fromString("0000ff10-0000-1000-8000-00805f9b34fb")
    private val RX_UUID: UUID = UUID.fromString("0000ff11-0000-1000-8000-00805f9b34fb")
    private val NAME_PREFIX = "ESP32-Printer"

    private val REQ_BT_PERM = 1
    private val SCAN_TIMEOUT_MS = 10_000L
    private val HISTORY_MAX = 20

    private var gatt: BluetoothGatt? = null
    private val history = StringBuilder()
    private val timeFmt = SimpleDateFormat("MM-dd HH:mm:ss", Locale.getDefault())

    // ESC/POS 快捷模板：(按钮文字, 十六进制 payload, 是否文本 payload)
    private val templates = listOf(
        Triple("初始化", "1B40", false),
        Triple("测试页", "===== 测试页 =====\nESP32 无线打印桥 OK\n时间: %s\n\n\n", true),
        Triple("加粗开", "1B4501", false),
        Triple("加粗关", "1B4500", false),
        Triple("居中", "1B6101", false),
        Triple("左对齐", "1B6100", false),
        Triple("走纸3行", "0A0A0A", false),
        Triple("切纸", "1D564200", false)
    )

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)

        val etIp = findViewById<EditText>(R.id.etIp)
        val etMac = findViewById<EditText>(R.id.etMac)
        val etText = findViewById<EditText>(R.id.etText)
        val etEsc = findViewById<EditText>(R.id.etEsc)
        val btnWifi = findViewById<Button>(R.id.btnWifi)
        val btnBt = findViewById<Button>(R.id.btnBt)
        val log = findViewById<TextView>(R.id.tvLog)
        val tvHistory = findViewById<TextView>(R.id.tvHistory)
        val grid = findViewById<GridLayout>(R.id.gridTemplates)

        fun appendLog(msg: String) {
            runOnUiThread { log.append("\n$msg") }
        }

        fun saveHistory(entry: String) {
            history.insert(0, entry + "\n")
            while (history.length > 4000) {
                val idx = history.lastIndexOf("\n", history.length - 2)
                if (idx < 0) break
                history.setLength(idx + 1)
            }
            try {
                val sp = getSharedPreferences("print_bridge", Context.MODE_PRIVATE)
                sp.edit().putString("history", history.toString()).apply()
            } catch (_: Exception) {}
            runOnUiThread { tvHistory.text = "打印历史：\n$history" }
        }

        fun channelLabel(useBt: Boolean, target: String): String =
            if (useBt) "BLE@${if (target.isEmpty()) NAME_PREFIX else target}"
            else "WiFi@${etIp.text.toString().ifBlank { "192.168.4.1" }}"

        fun makeData(escHex: String, text: String): ByteArray =
            if (escHex.isNotEmpty()) hexToBytes(escHex) else text.toByteArray(Charsets.UTF_8)

        // 恢复历史记录
        try {
            val sp = getSharedPreferences("print_bridge", Context.MODE_PRIVATE)
            sp.getString("history", null)?.let {
                history.append(it)
                tvHistory.text = "打印历史：\n$history"
            }
        } catch (_: Exception) {}

        btnWifi.setOnClickListener {
            val ip = etIp.text.toString().ifBlank { "192.168.4.1" }
            val data = makeData(etEsc.text.toString().replace(" ", ""), etText.text.toString())
            if (data.isEmpty()) { appendLog("打印内容为空"); return@setOnClickListener }
            Thread {
                val ok = sendViaWifi(ip, 9100, data, ::appendLog)
                if (ok) saveHistory("${timeFmt.format(Date())}  WiFi  ${data.size}B  ${preview(data)}")
            }.start()
        }

        btnBt.setOnClickListener {
            if (!ensureBtPermission()) {
                appendLog("蓝牙权限未授予，请在弹窗中允许后重试")
                return@setOnClickListener
            }
            val target = etMac.text.toString().trim()
            val data = makeData(etEsc.text.toString().replace(" ", ""), etText.text.toString())
            if (data.isEmpty()) { appendLog("打印内容为空"); return@setOnClickListener }
            Thread {
                sendViaBle(target, data) { msg ->
                    appendLog(msg)
                    if (msg.contains("完成")) {
                        saveHistory("${timeFmt.format(Date())}  BLE   ${data.size}B  ${preview(data)}")
                    }
                }
            }.start()
        }

        // 生成 ESC/POS 模板按钮
        templates.forEach { (label, payload, isText) ->
            val b = Button(this).apply { text = label }
            val lp = GridLayout.LayoutParams().apply {
                width = 0
                columnSpec = GridLayout.spec(GridLayout.UNDEFINED, 1f)
                setMargins(2, 2, 2, 2)
            }
            b.layoutParams = lp
            b.setOnClickListener {
                val data = if (isText) {
                    payload.replace("%s", timeFmt.format(Date())).toByteArray(Charsets.UTF_8)
                } else {
                    hexToBytes(payload)
                }
                // 模板默认走 BLE（也支持 WiFi：填了 IP 且蓝牙权限未给时自动回退）
                Thread {
                    val useBt = ensureBtPermissionSilent()
                    if (useBt) {
                        sendViaBle("", data) { msg ->
                            appendLog("[$label] $msg")
                            if (msg.contains("完成")) {
                                saveHistory("${timeFmt.format(Date())}  BLE   ${data.size}B  [$label]")
                            }
                        }
                    } else {
                        val ok = sendViaWifi(etIp.text.toString().ifBlank { "192.168.4.1" }, 9100, data) { m ->
                            appendLog("[$label] $m")
                        }
                        if (ok) saveHistory("${timeFmt.format(Date())}  WiFi  ${data.size}B  [$label]")
                    }
                }.start()
            }
            grid.addView(b)
        }
    }

    private fun ensureBtPermissionSilent(): Boolean {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED &&
            checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED
        } else {
            checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED
        }
    }

    private fun preview(data: ByteArray): String {
        val s = String(data, Charsets.UTF_8).replace("\n", "\\n")
        return if (s.length > 24) s.take(24) + "…" else s
    }

    private fun sendViaWifi(host: String, port: Int, data: ByteArray, log: (String) -> Unit): Boolean {
        return try {
            Socket(host, port).use { s ->
                s.getOutputStream().let { os ->
                    os.write(data)
                    os.flush()
                }
            }
            log("WiFi 打印已发送 ${data.size} 字节 -> $host:$port")
            true
        } catch (e: Exception) {
            log("WiFi 打印失败: ${e.message}")
            false
        }
    }

    // ---------------- 蓝牙 BLE GATT 路径 ----------------

    @SuppressLint("MissingPermission")
    private fun sendViaBle(target: String, data: ByteArray, log: (String) -> Unit) {
        val adapter = (getSystemService(Context.BLUETOOTH_SERVICE) as? BluetoothManager)?.adapter
        if (adapter == null || !adapter.isEnabled) {
            log("请先开启手机蓝牙")
            return
        }
        val scanner = adapter.bluetoothLeScanner
        if (scanner == null) {
            log("当前设备不支持 BLE 扫描")
            return
        }

        // 目标支持设备名或 MAC；留空按名字前缀自动扫描
        val isMac = Regex("^[0-9A-Fa-f]{2}(:[0-9A-Fa-f]{2}){5}$").matches(target)
        val filters = ArrayList<ScanFilter>()
        if (isMac) {
            filters.add(ScanFilter.Builder().setDeviceAddress(target.uppercase()).build())
        } else if (target.isNotEmpty()) {
            filters.add(ScanFilter.Builder().setDeviceName(target).build())
        } else {
            filters.add(ScanFilter.Builder().setDeviceName(NAME_PREFIX).build())
            filters.add(ScanFilter.Builder().setServiceUuid(ParcelUuid(SVC_UUID)).build())
        }

        log("BLE 扫描中（${if (target.isEmpty()) NAME_PREFIX else target}）...")
        val settings = ScanSettings.Builder()
            .setScanMode(ScanSettings.SCAN_MODE_BALANCED)
            .build()
        val found = java.util.concurrent.atomic.AtomicReference<ScanResult>()
        val callback = object : ScanCallback() {
            override fun onScanResult(callbackType: Int, result: ScanResult) {
                if (found.compareAndSet(null, result)) {
                    scanner.stopScan(this)
                }
            }
            override fun onScanFailed(errorCode: Int) {
                log("BLE 扫描失败: $errorCode")
            }
        }
        scanner.startScan(filters, settings, callback)
        val deadline = System.currentTimeMillis() + SCAN_TIMEOUT_MS
        var hit: ScanResult?
        while (System.currentTimeMillis() < deadline) {
            hit = found.get()
            if (hit != null) break
            Thread.sleep(200)
        }
        hit = found.get()
        try { scanner.stopScan(callback) } catch (_: Exception) {}
        if (hit == null) {
            log("未找到打印桥设备，请确认已上电并在广播")
            return
        }
        log("找到设备: ${hit.device.address}，连接 GATT ...")
        connectAndWrite(hit.device, data, log)
    }

    @SuppressLint("MissingPermission")
    private fun connectAndWrite(device: BluetoothDevice, data: ByteArray, log: (String) -> Unit) {
        var payload = data
        var offset = 0
        val state = object {
            var chunk = 20
        }

        val cb = object : BluetoothGattCallback() {
            override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
                when (newState) {
                    BluetoothProfile.STATE_CONNECTED -> {
                        log("GATT 已连接，请求 MTU 247 ...")
                        g.requestMtu(247)
                    }
                    BluetoothProfile.STATE_DISCONNECTED -> {
                        log("GATT 已断开（status=$status）")
                        g.close()
                    }
                }
            }

            override fun onMtuChanged(g: BluetoothGatt, mtu: Int, status: Int) {
                state.chunk = maxOf(20, mtu - 3)
                log("MTU=$mtu，每包 ${state.chunk} 字节，发现服务 ...")
                g.discoverServices()
            }

            override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    log("服务发现失败: $status")
                    g.disconnect()
                    return
                }
                val svc = g.getService(SVC_UUID)
                val rx = svc?.getCharacteristic(RX_UUID)
                if (rx == null) {
                    log("未找到串口服务(FF10)/RX特征(FF11)")
                    g.disconnect()
                    return
                }
                log("服务就绪，开始发送 ${payload.size} 字节 ...")
                writeNext(g, rx, payload, offset, state.chunk, log)
            }

            override fun onCharacteristicWrite(
                g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int
            ) {
                if (status != BluetoothGatt.GATT_SUCCESS) {
                    log("写入失败: $status")
                    g.disconnect()
                    return
                }
                offset += state.chunk
                if (offset < payload.size) {
                    writeNext(g, c, payload, offset, state.chunk, log)
                } else {
                    log("蓝牙打印已发送 ${payload.size} 字节完成 ✔")
                    g.disconnect()
                }
            }

            @Deprecated("Deprecated in Java")
            override fun onDescriptorWrite(g: BluetoothGatt, d: BluetoothGattDescriptor, status: Int) {}
        }

        gatt = device.connectGatt(this, false, cb)
    }

    @SuppressLint("MissingPermission")
    private fun writeNext(
        g: BluetoothGatt,
        rx: BluetoothGattCharacteristic,
        payload: ByteArray,
        offset: Int,
        chunk: Int,
        log: (String) -> Unit
    ) {
        val end = minOf(offset + chunk, payload.size)
        val slice = payload.copyOfRange(offset, end)
        rx.value = slice
        rx.writeType = BluetoothGattCharacteristic.WRITE_TYPE_NO_RESPONSE
        val ok = try {
            g.writeCharacteristic(rx)
        } catch (e: Exception) {
            log("writeCharacteristic 异常: ${e.message}")
            false
        }
        if (!ok) log("writeCharacteristic 返回 false @ offset=$offset")
    }

    private fun hexToBytes(hex: String): ByteArray {
        val clean = hex.filter { it.isDigit() || it in 'a'..'f' || it in 'A'..'F' }
        return clean.chunked(2).map { it.toInt(16).toByte() }.toByteArray()
    }

    private fun ensureBtPermission(): Boolean {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            val perms = arrayOf(
                Manifest.permission.BLUETOOTH_CONNECT,
                Manifest.permission.BLUETOOTH_SCAN
            )
            val missing = perms.filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
            if (missing.isNotEmpty()) {
                requestPermissions(missing.toTypedArray(), REQ_BT_PERM)
                return false
            }
            return true
        }
        // Android 11 及以下：扫描需要定位权限
        if (checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)
            != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(arrayOf(Manifest.permission.ACCESS_FINE_LOCATION), REQ_BT_PERM)
            return false
        }
        return true
    }

    override fun onDestroy() {
        super.onDestroy()
        gatt?.close()
        gatt = null
    }
}
