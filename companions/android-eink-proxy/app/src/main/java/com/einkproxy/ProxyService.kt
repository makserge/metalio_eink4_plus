package com.einkproxy

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.net.wifi.WifiManager
import android.os.Build
import android.os.IBinder
import android.os.PowerManager
import fi.iki.elonen.NanoHTTPD
import kotlinx.coroutines.flow.MutableStateFlow
import java.util.concurrent.Executors
import java.util.concurrent.ScheduledExecutorService
import java.util.concurrent.TimeUnit

object ProxyState {
    val running = MutableStateFlow(false)
    val error = MutableStateFlow<String?>(null)
}

class ProxyService : Service() {
    private var server: ProxyServer? = null
    private var nsd: NsdManager? = null
    private var nsdListener: NsdManager.RegistrationListener? = null
    private var wake: PowerManager.WakeLock? = null
    private var wifi: WifiManager.WifiLock? = null
    private var reaper: ScheduledExecutorService? = null

    override fun onBind(i: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        Prefs.init(this)
        if (intent?.action == ACTION_STOP) {
            stopSelf()
            return START_NOT_STICKY
        }
        startForegroundCompat()
        if (server == null) startServer()
        return START_NOT_STICKY
    }

    private fun startForegroundCompat() {
        val nm = getSystemService(NotificationManager::class.java)
        nm.createNotificationChannel(
            NotificationChannel(CHANNEL, "E-ink proxy", NotificationManager.IMPORTANCE_LOW)
        )
        val stop = PendingIntent.getService(
            this, 0, Intent(this, ProxyService::class.java).setAction(ACTION_STOP),
            PendingIntent.FLAG_IMMUTABLE
        )
        val open = PendingIntent.getActivity(
            this, 1, Intent(this, MainActivity::class.java), PendingIntent.FLAG_IMMUTABLE
        )
        val ip = NetUtil.bestIp() ?: "no network"
        val n = Notification.Builder(this, CHANNEL)
            .setSmallIcon(android.R.drawable.stat_sys_upload_done)
            .setContentTitle("E-ink proxy running")
            .setContentText("$ip:${Prefs.port}")
            .setContentIntent(open)
            .setOngoing(true)
            .addAction(Notification.Action.Builder(null, "Stop", stop).build())
            .build()
        if (Build.VERSION.SDK_INT >= 29) {
            startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)
        } else {
            startForeground(1, n)
        }
    }

    @Suppress("DEPRECATION")
    private fun startServer() {
        try {
            val port = Prefs.port
            val s = ProxyServer(this, port)
            s.start(NanoHTTPD.SOCKET_READ_TIMEOUT, false)
            server = s
            wake = getSystemService(PowerManager::class.java)
                .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "einkproxy:serve").apply { acquire() }
            wifi = getSystemService(WifiManager::class.java)
                .createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "einkproxy").apply { acquire() }
            registerNsd(port)
            reaper = Executors.newSingleThreadScheduledExecutor().also {
                it.scheduleWithFixedDelay({ Sessions.reap() }, 60, 60, TimeUnit.SECONDS)
            }
            ProxyState.error.value = null
            ProxyState.running.value = true
        } catch (e: Exception) {
            ProxyState.error.value = "Cannot start: " + (e.message ?: e.javaClass.simpleName)
            ProxyState.running.value = false
            stopSelf()
        }
    }

    private fun registerNsd(port: Int) {
        try {
            val info = NsdServiceInfo().apply {
                serviceName = "EinkProxy"
                serviceType = "_einkproxy._tcp."
                setPort(port)
                setAttribute("type", "android")
                setAttribute("ha_ready", "0")
                setAttribute("v", PROTO_VERSION)
            }
            val l = object : NsdManager.RegistrationListener {
                override fun onServiceRegistered(i: NsdServiceInfo) {}
                override fun onRegistrationFailed(i: NsdServiceInfo, code: Int) {}
                override fun onServiceUnregistered(i: NsdServiceInfo) {}
                override fun onUnregistrationFailed(i: NsdServiceInfo, code: Int) {}
            }
            val m = getSystemService(Context.NSD_SERVICE) as NsdManager
            m.registerService(info, NsdManager.PROTOCOL_DNS_SD, l)
            nsd = m; nsdListener = l
        } catch (_: Exception) {
            // NSD is best effort; the config line works without it.
        }
    }

    override fun onDestroy() {
        try { nsdListener?.let { nsd?.unregisterService(it) } } catch (_: Exception) { }
        reaper?.shutdownNow()
        server?.stop(); server = null
        Sessions.closeAll()
        Lite.stop()
        Egress.closeConnections()
        try { if (wake?.isHeld == true) wake?.release() } catch (_: Exception) { }
        try { if (wifi?.isHeld == true) wifi?.release() } catch (_: Exception) { }
        ProxyState.running.value = false
        super.onDestroy()
    }

    companion object {
        const val ACTION_STOP = "com.einkproxy.STOP"
        private const val CHANNEL = "proxy"
    }
}
