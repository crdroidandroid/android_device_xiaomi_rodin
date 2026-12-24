/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package com.xiaomi.settings.display

import android.content.Context
import android.content.Intent
import androidx.compose.foundation.Image
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.ListItem
import androidx.compose.material3.ListItemDefaults
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.ImageBitmap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.unit.dp
import androidx.core.graphics.drawable.toBitmap
import com.xiaomi.settings.R
import com.xiaomi.settings.ui.PartsPageGutter
import com.xiaomi.settings.ui.PartsScaffold
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

private val RATES = listOf(0, 60, 90, 120)

private data class RateApp(val packageName: String, val label: String)

private fun loadApps(context: Context): List<RateApp> {
    val pm = context.packageManager
    val launcher = Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER)
    return pm.queryIntentActivities(launcher, 0)
        .map { it.activityInfo.applicationInfo }
        .distinctBy { it.packageName }
        .map { RateApp(it.packageName, pm.getApplicationLabel(it).toString()) }
        // Apps with their own rate are listed first.
        .sortedWith(
            compareBy<RateApp> { RefreshRateService.getRate(context, it.packageName) == 0 }
                .thenBy { it.label.lowercase() },
        )
}

@Composable
private fun rateLabel(rate: Int): String =
    if (rate == 0) stringResource(R.string.refresh_rate_default) else "$rate Hz"

@Composable
fun RefreshRateScreen(onBack: () -> Unit) {
    val context = LocalContext.current
    var apps by remember { mutableStateOf<List<RateApp>>(emptyList()) }
    val rates = remember { mutableStateMapOf<String, Int>() }
    var query by remember { mutableStateOf("") }
    var selected by remember { mutableStateOf<RateApp?>(null) }

    LaunchedEffect(Unit) {
        apps = withContext(Dispatchers.IO) { loadApps(context) }
    }

    val filtered = apps.filter { it.label.contains(query, ignoreCase = true) }

    PartsScaffold(title = stringResource(R.string.refresh_rate_title), onBack = onBack) { insets ->
        LazyColumn(
            modifier = Modifier.fillMaxSize(),
            contentPadding = PaddingValues(
                top = insets.calculateTopPadding() + 8.dp,
                bottom = insets.calculateBottomPadding() + 24.dp,
            ),
        ) {
            item(key = "search") {
                OutlinedTextField(
                    value = query,
                    onValueChange = { query = it },
                    placeholder = { Text(stringResource(R.string.refresh_rate_search)) },
                    singleLine = true,
                    shape = MaterialTheme.shapes.extraLarge,
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = PartsPageGutter, vertical = 4.dp),
                )
            }
            items(filtered, key = { it.packageName }) { app ->
                val rate = rates[app.packageName]
                    ?: RefreshRateService.getRate(context, app.packageName)
                var icon by remember { mutableStateOf<ImageBitmap?>(null) }
                LaunchedEffect(app.packageName) {
                    icon = withContext(Dispatchers.IO) {
                        runCatching {
                            context.packageManager.getApplicationIcon(app.packageName)
                                .toBitmap().asImageBitmap()
                        }.getOrNull()
                    }
                }
                ListItem(
                    modifier = Modifier.clickable { selected = app },
                    leadingContent = {
                        icon?.let { Image(it, null, Modifier.size(40.dp)) }
                            ?: Spacer(Modifier.size(40.dp))
                    },
                    headlineContent = { Text(app.label) },
                    trailingContent = {
                        Text(
                            text = rateLabel(rate),
                            style = MaterialTheme.typography.labelLarge,
                            color = if (rate == 0) MaterialTheme.colorScheme.onSurfaceVariant
                                    else MaterialTheme.colorScheme.primary,
                        )
                    },
                    colors = ListItemDefaults.colors(containerColor = Color.Transparent),
                )
            }
        }
    }

    selected?.let { app ->
        val current = rates[app.packageName] ?: RefreshRateService.getRate(context, app.packageName)
        AlertDialog(
            onDismissRequest = { selected = null },
            title = { Text(app.label) },
            text = {
                Column {
                    RATES.forEach { rate ->
                        Row(
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable(role = Role.RadioButton) {
                                    RefreshRateService.setRate(context, app.packageName, rate)
                                    rates[app.packageName] = rate
                                    selected = null
                                }
                                .padding(vertical = 12.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            RadioButton(selected = rate == current, onClick = null)
                            Spacer(Modifier.width(16.dp))
                            Text(rateLabel(rate))
                        }
                    }
                }
            },
            confirmButton = {
                TextButton(onClick = { selected = null }) {
                    Text(stringResource(android.R.string.cancel))
                }
            },
        )
    }
}
