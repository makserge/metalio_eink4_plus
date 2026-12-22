package com.einkproxy

import java.net.Inet4Address
import java.net.NetworkInterface

object NetUtil {
    private val preferred = listOf("wlan0", "ap0", "swlan0", "wlan1", "wlan2", "eth0")
    private val skipPrefixes = listOf("lo", "rmnet", "ccmni", "tun", "dummy", "v4-", "clat", "p2p")

    /** Best IPv4 address to reach this phone on Wi-Fi or on its own hotspot. */
    fun bestIp(): String? {
        val cands = ArrayList<Pair<Int, String>>()
        try {
            for (ni in NetworkInterface.getNetworkInterfaces()?.toList().orEmpty()) {
                if (!ni.isUp || ni.isLoopback) continue
                if (skipPrefixes.any { ni.name.startsWith(it) }) continue
                val rank = preferred.indexOf(ni.name).let { if (it < 0) 100 else it }
                for (a in ni.inetAddresses.toList()) {
                    if (a is Inet4Address && !a.isLoopbackAddress && !a.isLinkLocalAddress) {
                        cands += (rank + if (a.isSiteLocalAddress) 0 else 50) to a.hostAddress!!
                    }
                }
            }
        } catch (_: Exception) {
        }
        return cands.minByOrNull { it.first }?.second
    }
}
