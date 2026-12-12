/*
 * SPDX-FileCopyrightText: The XPerience Project
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.battery

import android.service.quicksettings.Tile
import android.service.quicksettings.TileService
import com.xiaomi.settings.R

/** Quick Settings tile that toggles bypass charging. Stateless: reads sysfs on demand. */
class BypassTileService : TileService() {

    override fun onStartListening() {
        super.onStartListening()
        updateTile()
    }

    override fun onClick() {
        super.onClick()
        if (!BypassCharge.isSupported) return

        val target = !BypassCharge.isEnabled
        if (BypassCharge.setEnabled(target)) updateTile(target) else updateTile()
    }

    private fun updateTile(forced: Boolean? = null) {
        val tile = qsTile ?: return

        if (!BypassCharge.isSupported) {
            tile.state = Tile.STATE_UNAVAILABLE
            tile.subtitle = getString(R.string.bypass_tile_not_supported)
        } else {
            val on = forced ?: BypassCharge.isEnabled
            tile.state = if (on) Tile.STATE_ACTIVE else Tile.STATE_INACTIVE
            tile.subtitle = getString(
                if (on) R.string.bypass_charge_status_on_short
                else R.string.bypass_charge_status_off_short,
            )
        }
        tile.updateTile()
    }
}
