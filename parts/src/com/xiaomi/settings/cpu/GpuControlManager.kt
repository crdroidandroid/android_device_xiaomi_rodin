/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.cpu

import android.content.Context
import android.util.Log
import java.io.File

enum class GpuProfile { ECONOMY, STANDARD, GAME, CUSTOM }

/** GPU floor and ceiling through MediaTek GED. Values are OPP indexes, 0 = fastest. */
class GpuControlManager(context: Context) {

    private val preferences = context.createDeviceProtectedStorageContext()
        .getSharedPreferences("gpu_control", Context.MODE_PRIVATE)

    val supported: Boolean get() = FLOOR.exists() && CEILING.exists()

    // Falls back to the old automatic switch for settings saved before profiles existed.
    val profile: GpuProfile
        get() = preferences.getString("profile", null)
            ?.let { name -> GpuProfile.values().firstOrNull { it.name == name } }
            ?: if (preferences.getBoolean("automatic", true)) GpuProfile.STANDARD else GpuProfile.CUSTOM

    /** The user's own limits, shown in the Custom dialog. */
    fun state() = CpuPolicyState(
        id = -1,
        cpus = emptyList(),
        frequencies = FREQUENCIES,
        minimumFrequency = preferences.getLong("minimum", FREQUENCIES.first()),
        maximumFrequency = preferences.getLong("maximum", FREQUENCIES.last()),
    )

    fun range(profile: GpuProfile): Pair<Long, Long> = when (profile) {
        GpuProfile.ECONOMY -> FREQUENCIES.first() to 598_000L
        GpuProfile.STANDARD -> FREQUENCIES.first() to FREQUENCIES.last()
        GpuProfile.GAME -> 520_000L to FREQUENCIES.last()
        GpuProfile.CUSTOM -> state().let { it.minimumFrequency to it.maximumFrequency }
    }

    /** Columns: id, name, priority, ceiling, floor, c_enable, f_enable. */
    private fun thermalLimiter(): List<String>? = runCatching {
        LIMIT_TABLE.readLines()
            .map { it.trim().split(Regex("\\s+")) }
            .firstOrNull { it.size == 7 && it[1] == "THERMAL_AP" }
    }.getOrNull()

    val thermalLimitSupported: Boolean get() = thermalLimiter() != null

    val thermalLimitIgnored: Boolean get() = thermalLimiter()?.get(5) == "0"

    /** Only toggles the AP thermal ceiling. Not saved: a reboot restores it. */
    fun setThermalLimitIgnored(ignored: Boolean): Boolean {
        val limiter = thermalLimiter() ?: return false
        val command = "switch ${limiter[0]} ${if (ignored) 0 else 1} ${limiter[6]}"
        return runCatching { LIMIT_TABLE.writeText(command) }
            .onFailure { Log.e("GpuControlManager", "Unable to write $command", it) }
            .isSuccess && thermalLimitIgnored == ignored
    }

    fun currentFrequency(): Long? = runCatching {
        CURRENT.readText().trim().split(' ')[1].toLong()
    }.getOrNull()

    fun setProfile(profile: GpuProfile): Boolean {
        preferences.edit().putString("profile", profile.name).apply()
        return apply()
    }

    fun setRange(minimum: Long, maximum: Long): Boolean {
        preferences.edit()
            .putLong("minimum", minimum)
            .putLong("maximum", maximum)
            .apply()
        return setProfile(GpuProfile.CUSTOM)
    }

    fun apply(): Boolean {
        if (!supported) return true
        val (floor, ceiling) = range(profile)
        // Release the floor first so the new ceiling never crosses it.
        return write(FLOOR, index(FREQUENCIES.first())) &&
            write(CEILING, index(ceiling)) &&
            write(FLOOR, index(floor))
    }

    private fun index(kilohertz: Long): Int = FREQUENCIES.lastIndex - FREQUENCIES.indexOf(kilohertz)

    private fun write(file: File, value: Int): Boolean = runCatching {
        file.writeText(value.toString())
        true
    }.onFailure { Log.e("GpuControlManager", "Unable to write $value to ${file.path}", it) }
        .getOrDefault(false)

    private companion object {
        val LIMIT_TABLE = File("/proc/gpufreqv2/limit_table")
        val ROOT = File("/sys/kernel/ged/hal")
        val FLOOR = File(ROOT, "custom_boost_gpu_freq")
        val CEILING = File(ROOT, "custom_upbound_gpu_freq")
        val CURRENT = File(ROOT, "current_freqency") // typo is in the kernel
        val FREQUENCIES = (260_000L..1_300_000L step 26_000L).toList()
    }
}
