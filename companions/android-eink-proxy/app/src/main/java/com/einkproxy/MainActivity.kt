package com.einkproxy

import android.Manifest
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.os.Build
import android.os.Bundle
import android.os.PersistableBundle
import android.widget.Toast
import androidx.appcompat.app.AlertDialog
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import com.einkproxy.databinding.ActivityMainBinding
import kotlinx.coroutines.launch

class MainActivity : AppCompatActivity() {
    private lateinit var b: ActivityMainBinding

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        Prefs.init(this)
        b = ActivityMainBinding.inflate(layoutInflater)
        setContentView(b.root)

        b.editPort.setText(Prefs.port.toString())
        b.editZoom.setText(Prefs.streamZoom.toString())
        b.switchRequireToken.isChecked = Prefs.requireToken
        b.switchRequireToken.setOnCheckedChangeListener { _, on -> Prefs.requireToken = on; render() }

        if (Build.VERSION.SDK_INT >= 33 &&
            checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED
        ) {
            requestPermissions(arrayOf(Manifest.permission.POST_NOTIFICATIONS), 1)
        }

        // The switch follows ProxyState only: a restored "on" would start a proxy the user has stopped.
        b.switchRun.isSaveEnabled = false
        b.switchRun.setOnCheckedChangeListener { _, on -> if (on) startProxy() else stopProxy() }
        b.btnRegen.setOnClickListener { Prefs.regenerateToken(); render(); restartIfRunning() }
        b.btnCopyToken.setOnClickListener { copy("token", Prefs.token) }
        b.btnCopyConfig.setOnClickListener { copy("config", configLine()) }
        b.btnClearData.setOnClickListener { confirmClear() }

        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                launch { ProxyState.running.collect { r -> setSwitch(r); render() } }
                launch {
                    ProxyState.error.collect { e ->
                        // A failed start does not change "running", so put the switch back here.
                        if (e != null) { setSwitch(ProxyState.running.value); render() }
                    }
                }
            }
        }
    }

    override fun onResume() { super.onResume(); render() }
    override fun onStop() { saveFields(); super.onStop() }

    private fun setSwitch(on: Boolean) {
        b.switchRun.setOnCheckedChangeListener(null)
        b.switchRun.isChecked = on
        b.switchRun.setOnCheckedChangeListener { _, c -> if (c) startProxy() else stopProxy() }
    }

    private fun saveFields(): Boolean {
        val p = b.editPort.text.toString().toIntOrNull()
        if (p == null || p !in 1024..65535) {
            b.editPort.error = "1024-65535"
            return false
        }
        val z = b.editZoom.text.toString().replace(',', '.').toFloatOrNull()
        if (z == null || z < 1.0f || z > 3.0f) {
            b.editZoom.error = "1.0-3.0"
            return false
        }
        Prefs.port = p
        Prefs.streamZoom = z
        return true
    }

    private fun startProxy() {
        if (!saveFields()) { setSwitch(false); return }
        ProxyState.error.value = null
        ContextCompat.startForegroundService(this, Intent(this, ProxyService::class.java))
        b.textStatus.text = "Starting..."
    }

    private fun stopProxy() {
        stopService(Intent(this, ProxyService::class.java))
    }

    private fun restartIfRunning() {
        if (ProxyState.running.value) { stopProxy(); startProxy() }
    }

    private fun confirmClear() {
        AlertDialog.Builder(this)
            .setTitle("Clear cookies and site data?")
            .setMessage("All logins on websites opened by this proxy are lost. Open Stream pages are closed.")
            .setNegativeButton(android.R.string.cancel, null)
            .setPositiveButton("Clear") { _, _ ->
                try {
                    SiteData.clear(this)
                    Toast.makeText(this, "Cleared", Toast.LENGTH_SHORT).show()
                } catch (e: Exception) {
                    Toast.makeText(this, "Cleared partly: restart the app to finish", Toast.LENGTH_LONG).show()
                }
            }
            .show()
    }

    private fun configLine(): String {
        val ip = NetUtil.bestIp() ?: "<no-network>"
        return "$ip:${Prefs.port} ${Prefs.token}"
    }

    private fun render() {
        val ip = NetUtil.bestIp()
        val running = ProxyState.running.value
        b.textAddress.text = if (ip != null) "$ip:${Prefs.port}" else "No network (turn on Wi-Fi or the hotspot)"
        b.textToken.text = Prefs.token
        val tv = if (Prefs.requireToken) android.view.View.VISIBLE else android.view.View.GONE
        b.textToken.visibility = tv
        b.textConfig.text = configLine()
        b.editPort.isEnabled = !running
        val error = ProxyState.error.value
        b.textStatus.text = when {
            !Browser.proxySupported() -> "Pages cannot be opened: update Android System WebView."
            running && ip != null -> "On: $ip:${Prefs.port}\nThe reader must use the same Wi-Fi or this phone's hotspot."
            running -> "On, but there is no network. Turn on Wi-Fi or the hotspot."
            error != null -> "Off. $error\nTap the switch to start."
            else -> "Off. Tap the switch to start."
        }
        if (Prefs.fallback) b.textStatus.append(
            "\nSecure storage failed: other settings and token are in use. Check them and the reader."
        )
    }

    private fun copy(label: String, text: String) {
        val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        val clip = ClipData.newPlainText(label, text)
        if (Build.VERSION.SDK_INT >= 33) {
            clip.description.extras = PersistableBundle().apply {
                putBoolean("android.content.extra.IS_SENSITIVE", true)
            }
        }
        cm.setPrimaryClip(clip)
        Toast.makeText(this, "Copied", Toast.LENGTH_SHORT).show()
    }
}
