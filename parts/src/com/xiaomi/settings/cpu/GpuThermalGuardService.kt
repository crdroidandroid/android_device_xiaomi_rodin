/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.cpu

import android.app.Service
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import android.os.IBinder
import com.xiaomi.settings.R
import com.xiaomi.settings.utils.PartsToast

/** Restores the GPU thermal ceiling when the battery gets too hot. */
class GpuThermalGuardService : Service() {

    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            val gpu = GpuControlManager(context)
            if (!gpu.thermalLimitIgnored) {
                stopSelf()
                return
            }
            // Tenths of a degree Celsius.
            val temperature = intent.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0)
            if (temperature >= MAX_TEMPERATURE && gpu.setThermalLimitIgnored(false)) {
                PartsToast.show(context, R.string.gpu_thermal_restored)
                stopSelf()
            }
        }
    }

    override fun onCreate() {
        super.onCreate()
        registerReceiver(receiver, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
    }

    // Sticky, so the guard comes back if the process is killed while the limit is off.
    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int = START_STICKY

    override fun onDestroy() {
        unregisterReceiver(receiver)
        super.onDestroy()
    }

    override fun onBind(intent: Intent?): IBinder? = null

    private companion object {
        const val MAX_TEMPERATURE = 450
    }
}
