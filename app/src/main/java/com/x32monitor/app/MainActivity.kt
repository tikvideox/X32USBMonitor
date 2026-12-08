package com.x32monitor.app

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbConstants
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.hardware.usb.UsbManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import androidx.appcompat.app.AppCompatActivity

class MainActivity : AppCompatActivity() {
    companion object {
        private const val ACTION_USB_PERMISSION = "com.x32monitor.app.USB_PERMISSION"
        private const val BEHRINGER_VID = 0x1397
        init { System.loadLibrary("x32uac2") }
    }

    private external fun nativeStart(fd: Int, chPairOffset: Int): String
    private external fun nativeStop()
    private external fun nativeGetPeakLevel(): Float
    private external fun nativeSetChannelPair(chPairOffset: Int)

    private lateinit var usbManager: UsbManager
    private var usbConnection: UsbDeviceConnection? = null
    private var isRunning = false
    private var currentChPair = 0

    private lateinit var statusText: TextView
    private lateinit var meterBar: ProgressBar
    private lateinit var startBtn: Button
    private lateinit var chBtn: Button

    private val uiHandler = Handler(Looper.getMainLooper())
    private val meterRunnable = object : Runnable {
        override fun run() {
            if (isRunning) {
                meterBar.progress = (nativeGetPeakLevel() * 100f).toInt().coerceIn(0, 100)
                uiHandler.postDelayed(this, 40)
            } else { meterBar.progress = 0 }
        }
    }

    private val usbReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            if (intent.action == ACTION_USB_PERMISSION) {
                val device: UsbDevice? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    intent.getParcelableExtra(UsbManager.EXTRA_DEVICE, UsbDevice::class.java)
                } else {
                    @Suppress("DEPRECATION")
                    intent.getParcelableExtra(UsbManager.EXTRA_DEVICE)
                }
                if (intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false) && device != null) {
                    openAndStartUsb(device)
                } else { statusText.text = "สถานะ: ไม่ได้รับสิทธิ์เข้าถึง USB" }
            }
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        usbManager = getSystemService(Context.USB_SERVICE) as UsbManager
        val layout = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL; setPadding(48, 48, 48, 48) }
        statusText = TextView(this).apply { text = "สถานะ: เสียบสาย OTG เข้า X32 แล้วกดปุ่มเริ่ม"; textSize = 16f; setPadding(0, 0, 0, 32) }
        meterBar = ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal).apply { max = 100; progress = 0; setPadding(0, 0, 0, 32) }
        startBtn = Button(this).apply {
            text = "เชื่อมต่อ & ฟังเสียง X32"
            setOnClickListener { if (!isRunning) findAndRequestUsb() else stopAudio() }
        }
        chBtn = Button(this).apply {
            text = "ช่องเสียงที่รับ: Ch 1-2"
            setOnClickListener {
                currentChPair = if (currentChPair == 0) 1 else 0
                nativeSetChannelPair(currentChPair)
                text = "ช่องเสียงที่รับ: Ch ${currentChPair * 2 + 1}-${currentChPair * 2 + 2}"
            }
        }
        layout.addView(statusText); layout.addView(meterBar); layout.addView(startBtn); layout.addView(chBtn)
        setContentView(layout)
        val filter = IntentFilter(ACTION_USB_PERMISSION)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            registerReceiver(usbReceiver, filter, Context.RECEIVER_NOT_EXPORTED)
        } else { registerReceiver(usbReceiver, filter) }
    }

    private fun findAndRequestUsb() {
        val devices = usbManager.deviceList.values
        val target = devices.firstOrNull { it.vendorId == BEHRINGER_VID }
            ?: devices.firstOrNull { dev -> (0 until dev.interfaceCount).any { dev.getInterface(it).interfaceClass == UsbConstants.USB_CLASS_AUDIO } }
        if (target == null) { statusText.text = "ไม่พบ X32 / USB Audio (เช็กสาย OTG)"; return }
        if (usbManager.hasPermission(target)) { openAndStartUsb(target) } else {
            val intent = Intent(ACTION_USB_PERMISSION).apply { setPackage(packageName) }
            val flags = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) PendingIntent.FLAG_MUTABLE else 0
            usbManager.requestPermission(target, PendingIntent.getBroadcast(this, 0, intent, flags))
        }
    }

    private fun openAndStartUsb(device: UsbDevice) {
        val conn = usbManager.openDevice(device) ?: run { statusText.text = "เปิดพอร์ต USB ไม่สำเร็จ"; return }
        usbConnection = conn
        val result = nativeStart(conn.fileDescriptor, currentChPair)
        if (result.startsWith("OK")) {
            isRunning = true; startBtn.text = "หยุดฟังเสียง"; statusText.text = "กำลังเล่นเสียง: $result"; uiHandler.post(meterRunnable)
        } else { statusText.text = "ผิดพลาด: $result"; conn.close(); usbConnection = null }
    }

    private fun stopAudio() {
        isRunning = false; uiHandler.removeCallbacks(meterRunnable); nativeStop()
        usbConnection?.close(); usbConnection = null
        startBtn.text = "เชื่อมต่อ & ฟังเสียง X32"; statusText.text = "สถานะ: หยุดการทำงานแล้ว"
    }

    override fun onDestroy() { super.onDestroy(); stopAudio(); unregisterReceiver(usbReceiver) }
}
