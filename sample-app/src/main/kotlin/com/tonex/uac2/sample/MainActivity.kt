package com.tonex.uac2.sample

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.os.Bundle
import android.util.Log
import android.widget.Toast
import androidx.activity.enableEdgeToEdge
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.FileProvider
import androidx.core.content.IntentCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.lifecycle.lifecycleScope
import com.tonex.uac2.NativeUac2Bridge
import com.tonex.uac2.Uac2DeviceInfo
import com.tonex.uac2.Uac2ProbeReport
import com.tonex.uac2.Uac2UsbManager
import com.tonex.uac2.sample.databinding.ActivityMainBinding
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

class MainActivity : AppCompatActivity(), Uac2UsbManager.Listener {

    private lateinit var binding: ActivityMainBinding
    private lateinit var usbManager: Uac2UsbManager

    private var selectedDevice: Uac2DeviceInfo? = null
    private var lastReport: Uac2ProbeReport? = null
    private var pendingProbeAfterPermission = false

    override fun onCreate(savedInstanceState: Bundle?) {
        enableEdgeToEdge()
        super.onCreate(savedInstanceState)
        binding = ActivityMainBinding.inflate(layoutInflater)
        setContentView(binding.root)

        ViewCompat.setOnApplyWindowInsetsListener(binding.rootScrollView) { view, insets ->
            val bars = insets.getInsets(
                WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout()
            )
            view.setPadding(bars.left, bars.top, bars.right, bars.bottom)
            insets
        }

        usbManager = Uac2UsbManager(this)
        usbManager.register(this)

        val libusbVersion = runCatching { NativeUac2Bridge.getLibusbVersion() }
            .getOrElse { "LOAD ERROR: ${it.message}" }
        binding.tvLibusbVersion.text = "Native libusb: $libusbVersion (Milestone 0 Probe)"

        binding.btnScan.setOnClickListener { refreshDevices() }
        binding.btnProbe.setOnClickListener { startProbeFlow() }
        binding.btnCopyJson.setOnClickListener { copyJsonToClipboard() }
        binding.btnShareReport.setOnClickListener { shareJsonReport() }

        refreshDevices(preferredDeviceFromIntent(intent))
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        refreshDevices(preferredDeviceFromIntent(intent))
    }

    override fun onDestroy() {
        usbManager.unregister()
        super.onDestroy()
    }

    override fun onDeviceAttached(device: Uac2DeviceInfo) {
        runOnUiThread {
            Toast.makeText(this, "Attached: ${device.displayName}", Toast.LENGTH_SHORT).show()
            refreshDevices(device.usbDevice)
        }
    }

    override fun onDeviceDetached(device: UsbDevice) {
        runOnUiThread {
            Toast.makeText(this, "Detached: ${device.deviceName}", Toast.LENGTH_SHORT).show()
            pendingProbeAfterPermission = false
            refreshDevices()
        }
    }

    override fun onPermissionResult(device: Uac2DeviceInfo?, granted: Boolean) {
        runOnUiThread {
            val shouldProbe = pendingProbeAfterPermission
            pendingProbeAfterPermission = false
            refreshDevices(device?.usbDevice)

            if (granted && device != null) {
                Toast.makeText(this, "USB permission granted", Toast.LENGTH_SHORT).show()
                if (shouldProbe) {
                    runNativeProbe(device)
                }
            } else {
                if (shouldProbe) {
                    binding.tvSummary.text = "USB permission was denied or cancelled."
                }
                Toast.makeText(this, "USB permission denied", Toast.LENGTH_LONG).show()
            }
        }
    }

    private fun preferredDeviceFromIntent(intent: Intent?): UsbDevice? {
        if (intent == null) return null
        return IntentCompat.getParcelableExtra(
            intent,
            UsbManager.EXTRA_DEVICE,
            UsbDevice::class.java,
        )
    }

    private fun refreshDevices(preferred: UsbDevice? = null) {
        val devices = usbManager.listDevices(includeNonAudio = false)
        selectedDevice = preferred?.let { pref ->
            devices.firstOrNull { it.deviceId == pref.deviceId }
        } ?: devices.firstOrNull()

        if (devices.isEmpty()) {
            binding.tvDeviceStatus.text = getString(R.string.no_device)
            binding.btnProbe.isEnabled = false
        } else {
            binding.tvDeviceStatus.text = devices.joinToString("\n\n") { d ->
                val marker = if (d.deviceId == selectedDevice?.deviceId) "> " else "  "
                buildString {
                    append(marker).append(d.displayName)
                    append("\n  path=${d.deviceName} ifaces=${d.uniqueInterfaceCount} (${d.altInterfaceCount} alts) uac2=${d.hasUac2Interface}")
                    append("\n  permission=${if (d.hasPermission) "GRANTED" else "NOT GRANTED"}")
                }
            }
            binding.btnProbe.isEnabled = true
        }
    }

    private fun startProbeFlow() {
        val target = selectedDevice ?: run {
            refreshDevices()
            selectedDevice
        } ?: return

        if (!usbManager.hasPermission(target.usbDevice)) {
            pendingProbeAfterPermission = true
            binding.tvSummary.text = "Requesting Android USB permission for ${target.displayName}..."
            usbManager.requestPermission(target.usbDevice)
            return
        }
        runNativeProbe(target)
    }

    private fun runNativeProbe(target: Uac2DeviceInfo) {
        val allowTempDetach = binding.swTempDetachClock.isChecked
        binding.btnProbe.isEnabled = false
        binding.tvSummary.text = "Probing ${target.displayName} via libusb_wrap_sys_device()..."

        lifecycleScope.launch {
            val result = usbManager.probeDevice(
                device = target.usbDevice,
                allowTemporaryDetachForClockQuery = allowTempDetach,
            )
            binding.btnProbe.isEnabled = selectedDevice != null

            result.onSuccess { report ->
                lastReport = report
                binding.tvSummary.text = report.toHumanReadableSummary()
                binding.tvRawJson.text = report.prettyJson
                binding.btnCopyJson.isEnabled = true
                binding.btnShareReport.isEnabled = true
                Log.i(TAG, "UAC2 probe succeeded:\n${report.toHumanReadableSummary()}")
            }.onFailure { err ->
                lastReport = null
                binding.tvSummary.text = "Probe failed: ${err::class.java.simpleName}: ${err.message}"
                binding.tvRawJson.text = "{}"
                binding.btnCopyJson.isEnabled = false
                binding.btnShareReport.isEnabled = false
                Log.e(TAG, "UAC2 probe failed", err)
            }
        }
    }

    private fun copyJsonToClipboard() {
        val report = lastReport ?: return
        val clipboard = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        clipboard.setPrimaryClip(ClipData.newPlainText("uac2-probe-report.json", report.prettyJson))
        Toast.makeText(this, "Copied UAC2 JSON report to clipboard", Toast.LENGTH_SHORT).show()
    }

    private fun shareJsonReport() {
        val report = lastReport ?: return
        lifecycleScope.launch {
            val writeResult = withContext(Dispatchers.IO) {
                runCatching {
                    val dir = File(cacheDir, "reports").apply { mkdirs() }
                    pruneOldReports(dir, keepCount = 5)
                    val stamp = SimpleDateFormat("yyyyMMdd-HHmmss", Locale.US).format(Date())
                    val safeVidPid = report.vidPid.replace(':', '_')
                    val outFile = File(dir, "uac2-probe-${safeVidPid}-$stamp.json")
                    outFile.writeText(report.prettyJson)
                    outFile
                }
            }

            writeResult.onSuccess { outFile ->
                runCatching {
                    val uri = FileProvider.getUriForFile(
                        this@MainActivity,
                        "${packageName}.fileprovider",
                        outFile,
                    )
                    val shareIntent = Intent(Intent.ACTION_SEND).apply {
                        type = "application/json"
                        putExtra(Intent.EXTRA_SUBJECT, "UAC2 Probe Report (${report.vidPid})")
                        putExtra(Intent.EXTRA_TEXT, report.toHumanReadableSummary())
                        putExtra(Intent.EXTRA_STREAM, uri)
                        clipData = ClipData.newRawUri("uac2-probe-report.json", uri)
                        addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                    }
                    startActivity(Intent.createChooser(shareIntent, "Share UAC2 Probe Report"))
                }.onFailure { err ->
                    Toast.makeText(this@MainActivity, "Share failed: ${err.message}", Toast.LENGTH_LONG).show()
                }
            }.onFailure { err ->
                Toast.makeText(this@MainActivity, "Failed to write report: ${err.message}", Toast.LENGTH_LONG).show()
            }
        }
    }

    private fun pruneOldReports(dir: File, keepCount: Int) {
        val existing = dir.listFiles()?.sortedByDescending { it.lastModified() } ?: return
        existing.drop(keepCount).forEach { runCatching { it.delete() } }
    }

    companion object {
        private const val TAG = "ToneXUac2Sample"
    }
}
