/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.battery

import android.content.ComponentName
import android.service.quicksettings.TileService
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.BatterySaver
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.xiaomi.settings.R
import com.xiaomi.settings.ui.PartsInfoCard
import com.xiaomi.settings.ui.PartsPreferenceGroup
import com.xiaomi.settings.ui.PartsScaffold
import com.xiaomi.settings.ui.PartsSwitchPreference
import com.xiaomi.settings.utils.PartsToast

@Composable
fun BypassChargeScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    val supported = remember { BypassCharge.isSupported }
    var enabled by remember { mutableStateOf(supported && BypassCharge.isEnabled) }

    fun toggle(newValue: Boolean) {
        if (BypassCharge.setEnabled(newValue)) {
            // The node can take a moment to reflect the change, so trust the write.
            enabled = newValue
            runCatching {
                TileService.requestListeningState(
                    context,
                    ComponentName(context, BypassTileService::class.java),
                )
            }
        } else {
            PartsToast.show(context, R.string.bypass_charge_failed)
        }
    }

    PartsScaffold(
        title = stringResource(R.string.bypass_charge_title),
        onBack = onBack,
    ) { innerPadding ->
        Column(
            modifier = Modifier
                .fillMaxSize()
                .verticalScroll(rememberScrollState())
                .padding(
                    top = innerPadding.calculateTopPadding() + 6.dp,
                    bottom = innerPadding.calculateBottomPadding() + 24.dp,
                ),
        ) {
            PartsPreferenceGroup {
                PartsSwitchPreference(
                    icon = Icons.Filled.BatterySaver,
                    title = stringResource(R.string.bypass_charge_title),
                    summary = stringResource(
                        if (enabled) R.string.bypass_charge_status_on
                        else R.string.bypass_charge_status_off,
                    ),
                    checked = enabled,
                    enabled = supported,
                    onCheckedChange = ::toggle,
                )
            }
            PartsInfoCard(
                body = stringResource(
                    if (supported) R.string.bypass_charge_description
                    else R.string.bypass_charge_not_supported,
                ),
            )
        }
    }
}
