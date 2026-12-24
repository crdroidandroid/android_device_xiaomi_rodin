/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.display

import android.app.ActivityTaskManager
import android.app.Service
import android.app.TaskStackListener
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.os.UserHandle
import android.provider.Settings
import android.util.Log

/** Applies the refresh rate chosen for the foreground app and restores it on leaving. */
class RefreshRateService : Service() {

    private val handler = Handler(Looper.getMainLooper())
    private val update = Runnable { applyForForegroundApp() }

    private val taskListener = object : TaskStackListener() {
        override fun onTaskStackChanged() {
            handler.removeCallbacks(update)
            handler.post(update)
        }
    }

    private val screenReceiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) = applyForForegroundApp()
    }

    override fun onCreate() {
        super.onCreate()
        registerReceiver(
            screenReceiver,
            IntentFilter().apply {
                addAction(Intent.ACTION_SCREEN_ON)
                addAction(Intent.ACTION_SCREEN_OFF)
            },
        )
        runCatching { ActivityTaskManager.getService().registerTaskStackListener(taskListener) }
            .onFailure { Log.e(TAG, "Failed to register task listener", it) }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        applyForForegroundApp()
        return START_STICKY
    }

    override fun onDestroy() {
        handler.removeCallbacks(update)
        runCatching { ActivityTaskManager.getService().unregisterTaskStackListener(taskListener) }
        unregisterReceiver(screenReceiver)
        restore()
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private fun applyForForegroundApp() {
        runCatching {
            val screenOn = getSystemService(PowerManager::class.java).isInteractive
            val app = ActivityTaskManager.getService().focusedRootTaskInfo?.topActivity?.packageName
            val rate = if (screenOn && app != null) getRate(this, app) else 0
            if (rate > 0) apply(rate) else restore()
        }.onFailure { Log.e(TAG, "Failed to update refresh rate", it) }
    }

    private fun apply(rate: Int) {
        val prefs = prefs(this)
        // Save the user's own values once, before the first override. Persisted so
        // they survive the process being restarted while an override is active.
        if (!prefs.getBoolean(KEY_ACTIVE, false)) {
            prefs.edit()
                .putString(KEY_MIN, Settings.System.getString(contentResolver, MIN))
                .putString(KEY_PEAK, Settings.System.getString(contentResolver, PEAK))
                .putBoolean(KEY_ACTIVE, true)
                .commit()
        }
        Settings.System.putFloat(contentResolver, MIN, rate.toFloat())
        Settings.System.putFloat(contentResolver, PEAK, rate.toFloat())
    }

    private fun restore() {
        val prefs = prefs(this)
        if (!prefs.getBoolean(KEY_ACTIVE, false)) return
        Settings.System.putString(contentResolver, MIN, prefs.getString(KEY_MIN, null))
        Settings.System.putString(contentResolver, PEAK, prefs.getString(KEY_PEAK, null))
        prefs.edit().putBoolean(KEY_ACTIVE, false).apply()
    }

    companion object {
        private const val TAG = "RefreshRateService"
        private const val MIN = "min_refresh_rate"
        private const val PEAK = "peak_refresh_rate"

        private const val PREFS_NAME = "refresh_rate_prefs"
        private const val PREFIX_APP = "app_"
        private const val KEY_ACTIVE = "override_active"
        private const val KEY_MIN = "saved_min"
        private const val KEY_PEAK = "saved_peak"

        private fun prefs(context: Context) =
            context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

        /** Returns 0 when the app follows the system setting. */
        fun getRate(context: Context, packageName: String): Int =
            prefs(context).getInt(PREFIX_APP + packageName, 0)

        fun setRate(context: Context, packageName: String, rate: Int) {
            prefs(context).edit().apply {
                if (rate > 0) putInt(PREFIX_APP + packageName, rate)
                else remove(PREFIX_APP + packageName)
            }.commit()
            sync(context)
        }

        /** Runs the service only while at least one app has its own refresh rate. */
        fun sync(context: Context) {
            val intent = Intent(context, RefreshRateService::class.java)
            val needed = prefs(context).all.keys.any { it.startsWith(PREFIX_APP) }
            // Also start after a reboot that happened during an override, to restore it.
            if (needed || prefs(context).getBoolean(KEY_ACTIVE, false)) {
                context.startServiceAsUser(intent, UserHandle.CURRENT)
            } else {
                context.stopServiceAsUser(intent, UserHandle.CURRENT)
            }
        }
    }
}
