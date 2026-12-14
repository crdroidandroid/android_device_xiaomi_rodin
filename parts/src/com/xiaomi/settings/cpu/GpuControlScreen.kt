/*
 * SPDX-FileCopyrightText: The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.cpu

import android.content.Intent
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.BatterySaver
import androidx.compose.material.icons.filled.SportsEsports
import androidx.compose.material.icons.filled.Speed
import androidx.compose.material.icons.filled.Tune
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.xiaomi.settings.R
import com.xiaomi.settings.ui.PartsPreference
import com.xiaomi.settings.ui.PartsPreferenceGroup
import com.xiaomi.settings.ui.PartsScaffold
import com.xiaomi.settings.ui.PartsSelectionPreference
import com.xiaomi.settings.ui.PartsSwitchPreference
import com.xiaomi.settings.utils.PartsToast
import kotlinx.coroutines.delay

@Composable
fun GpuControlScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    val gpu = remember(context) { GpuControlManager(context.applicationContext) }
    var profile by remember { mutableStateOf(gpu.profile) }
    var current by remember { mutableStateOf(gpu.currentFrequency()) }
    var custom by remember { mutableStateOf(gpu.state()) }
    var ignoreThermal by remember { mutableStateOf(gpu.thermalLimitIgnored) }
    var editing by remember { mutableStateOf(false) }

    LaunchedEffect(gpu) {
        while (true) {
            current = gpu.currentFrequency()
            ignoreThermal = gpu.thermalLimitIgnored
            delay(1_000L)
        }
    }

    fun refresh(success: Boolean) {
        profile = gpu.profile
        custom = gpu.state()
        if (!success) PartsToast.show(context, R.string.cpu_apply_failed)
    }

    PartsScaffold(
        title = stringResource(R.string.gpu_control_title),
        onBack = onBack,
    ) { innerPadding ->
        LazyColumn(
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(
                top = innerPadding.calculateTopPadding() + 6.dp,
                bottom = innerPadding.calculateBottomPadding() + 24.dp,
            ),
        ) {
            item(key = "gpu_frequency") {
                PartsPreferenceGroup(title = stringResource(R.string.gpu_category)) {
                    PartsPreference(
                        icon = Icons.Filled.Speed,
                        title = stringResource(R.string.monitor_gpu_freq),
                        summary = current?.let { formatFrequency(it) } ?: "—",
                    )
                }
            }
            if (gpu.thermalLimitSupported) {
                item(key = "gpu_thermal") {
                    PartsPreferenceGroup {
                        PartsSwitchPreference(
                            title = stringResource(R.string.gpu_thermal_title),
                            summary = stringResource(R.string.gpu_thermal_summary),
                            checked = ignoreThermal,
                            onCheckedChange = { enabled ->
                                val success = gpu.setThermalLimitIgnored(enabled)
                                if (success && enabled) {
                                    context.startService(
                                        Intent(context, GpuThermalGuardService::class.java),
                                    )
                                }
                                ignoreThermal = gpu.thermalLimitIgnored
                                if (!success) PartsToast.show(context, R.string.cpu_apply_failed)
                            },
                            icon = Icons.Filled.Speed,
                        )
                    }
                }
            }
            item(key = "gpu_profiles") {
                PartsPreferenceGroup(title = stringResource(R.string.gpu_profiles_category)) {
                    GpuProfile.values().forEach { option ->
                        val (minimum, maximum) = if (option == GpuProfile.CUSTOM) {
                            custom.minimumFrequency to custom.maximumFrequency
                        } else {
                            gpu.range(option)
                        }
                        PartsSelectionPreference(
                            icon = when (option) {
                                GpuProfile.ECONOMY -> Icons.Filled.BatterySaver
                                GpuProfile.STANDARD -> Icons.Filled.Speed
                                GpuProfile.GAME -> Icons.Filled.SportsEsports
                                GpuProfile.CUSTOM -> Icons.Filled.Tune
                            },
                            title = stringResource(
                                when (option) {
                                    GpuProfile.ECONOMY -> R.string.cpu_profile_economy
                                    GpuProfile.STANDARD -> R.string.gpu_profile_standard
                                    GpuProfile.GAME -> R.string.gpu_profile_game
                                    GpuProfile.CUSTOM -> R.string.cpu_profile_custom
                                },
                            ),
                            summary = stringResource(
                                R.string.cpu_frequency_range,
                                formatFrequency(minimum),
                                formatFrequency(maximum),
                            ),
                            selected = profile == option,
                            onClick = {
                                if (!gpu.supported) return@PartsSelectionPreference
                                if (option == GpuProfile.CUSTOM) {
                                    editing = true
                                } else {
                                    refresh(gpu.setProfile(option))
                                }
                            },
                        )
                    }
                }
            }
        }
    }

    if (editing) {
        FrequencyRangeDialog(
            policy = custom,
            clusterName = stringResource(R.string.gpu_category),
            onDismiss = { editing = false },
            onApply = { minimum, maximum ->
                editing = false
                refresh(gpu.setRange(minimum, maximum))
            },
        )
    }
}
