/*
 * SPDX-FileCopyrightText: The XPerience Project
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.battery

import com.xiaomi.settings.utils.fileExists
import com.xiaomi.settings.utils.readOneLine
import com.xiaomi.settings.utils.writeLine

/**
 * Bypass charging (battery idle mode) for Xiaomi / MediaTek devices.
 *
 * The kernel exposes it through `smart_chg`. Writes use the format
 * `(function_type << 1) | enable`, so `3` turns bypass on and `2` turns it off.
 * Reads return the active-function bitmask, where bit 1 is set while bypass is on.
 */
object BypassCharge {
    private const val NODE = "/sys/class/power_supply/battery/smart_chg"

    private const val VALUE_ON = "3"
    private const val VALUE_OFF = "2"

    val isSupported: Boolean
        get() = fileExists(NODE)

    val isEnabled: Boolean
        get() {
            val raw = readOneLine(NODE)?.trim()
            if (raw.isNullOrEmpty()) return false
            val value = raw.toIntOrNull() ?: raw.removePrefix("0x").toIntOrNull(16)
            return value != null && ((value and 2) != 0 || value == 3)
        }

    /** Returns true if the kernel accepted the write. */
    fun setEnabled(enabled: Boolean): Boolean =
        writeLine(NODE, if (enabled) VALUE_ON else VALUE_OFF)
}
