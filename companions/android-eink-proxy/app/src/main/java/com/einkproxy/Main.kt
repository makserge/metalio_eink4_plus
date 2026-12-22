package com.einkproxy

import android.os.Handler
import android.os.Looper
import java.util.concurrent.CompletableFuture
import java.util.concurrent.ExecutionException
import java.util.concurrent.TimeUnit
import java.util.concurrent.TimeoutException

/** Run code on the main thread and wait for the result (call from worker threads). */
object Main {
    private val h = Handler(Looper.getMainLooper())

    /**
     * After the timeout f is skipped if it has not started. If it is already running, its result goes to [late],
     * so that nothing it created is lost.
     */
    fun <T> call(timeoutMs: Long = 20_000, late: ((T) -> Unit)? = null, f: () -> T): T {
        if (Looper.myLooper() == Looper.getMainLooper()) return f()
        val fut = CompletableFuture<T>()
        h.post {
            if (!fut.isDone) try {
                val v = f()
                if (!fut.complete(v)) late?.invoke(v)
            } catch (t: Throwable) { fut.completeExceptionally(t) }
        }
        try {
            return try {
                fut.get(maxOf(1L, timeoutMs), TimeUnit.MILLISECONDS)
            } catch (e: TimeoutException) {
                if (fut.cancel(false)) throw e
                fut.get()  // finished at the last moment
            }
        } catch (e: ExecutionException) {
            throw e.cause ?: e
        }
    }

    fun post(f: () -> Unit) { h.post { try { f() } catch (_: Throwable) { } } }
}
