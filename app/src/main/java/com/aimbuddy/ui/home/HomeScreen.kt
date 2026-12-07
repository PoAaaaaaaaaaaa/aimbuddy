package com.aimbuddy.ui.home

import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.animateColorAsState
import androidx.compose.animation.animateContentSize
import androidx.compose.animation.core.tween
import androidx.compose.animation.expandVertically
import androidx.compose.animation.fadeIn
import androidx.compose.animation.fadeOut
import androidx.compose.animation.shrinkVertically
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.interaction.MutableInteractionSource
import androidx.compose.foundation.interaction.collectIsPressedAsState
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.automirrored.rounded.ArrowForward
import androidx.compose.material.icons.rounded.ExpandMore
import androidx.compose.material.icons.rounded.Memory
import androidx.compose.material.icons.rounded.PlayArrow
import androidx.compose.material.icons.rounded.Settings
import androidx.compose.material.icons.rounded.Stop
import androidx.compose.material.icons.rounded.TouchApp
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Path
import androidx.compose.ui.graphics.drawscope.Stroke
import androidx.compose.ui.graphics.graphicsLayer
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.LiveRegionMode
import androidx.compose.ui.semantics.Role
import androidx.compose.ui.semantics.stateDescription
import androidx.compose.ui.semantics.heading
import androidx.compose.ui.semantics.liveRegion
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.aimbuddy.AssistState
import com.aimbuddy.BuildConfig
import com.aimbuddy.R
import com.aimbuddy.RootShell
import com.aimbuddy.ShizukuStatus
import com.aimbuddy.TouchHelper
import com.aimbuddy.ui.TouchAccess
import com.aimbuddy.ui.components.screenPadding
import com.aimbuddy.ui.theme.AppTheme
import kotlin.math.PI
import kotlin.math.sin

private val GiftRed = Color(0xFFFF493A)
private val ButtonRed = Color(0xFFD9382B)
private val HeroBlack = Color(0xFF181819)
private val HeroMuted = Color(0xFFBDB7B4)

private class Status(val title: String, val hint: String, val isError: Boolean = false)

@Composable
private fun statusFor(snapshot: AssistState.Snapshot): Status = when (snapshot.phase) {
    AssistState.Phase.IDLE -> if (snapshot.failure != null) {
        Status(stringResource(R.string.status_failed), snapshot.detail ?: stringResource(failureText(snapshot.failure)), true)
    } else {
        Status(stringResource(R.string.status_ready), stringResource(R.string.hint_ready))
    }
    AssistState.Phase.STARTING -> Status(stringResource(R.string.status_starting), stringResource(R.string.hint_starting))
    AssistState.Phase.STOPPING -> Status(stringResource(R.string.status_stopping), stringResource(R.string.hint_stopping))
    AssistState.Phase.RUNNING -> {
        val hint = when (val touch = snapshot.touch) {
            is AssistState.Touch.Connected -> if (touch.blocked) R.string.hint_touch_busy else R.string.hint_running_assist
            AssistState.Touch.Starting -> R.string.hint_connecting
            is AssistState.Touch.Unavailable -> unavailableHint(touch.reason)
            AssistState.Touch.Off -> R.string.hint_running_no_assist
        }
        Status(stringResource(R.string.status_running), stringResource(hint))
    }
}

internal fun unavailableHint(reason: Int): Int = when (reason) {
    TouchHelper.Reason.NO_PRIVILEGE -> R.string.hint_running_no_assist
    TouchHelper.Reason.NO_TOUCHSCREEN, TouchHelper.Reason.TOUCHSCREEN_DENIED,
    TouchHelper.Reason.VIRTUAL_DEVICE_DENIED -> R.string.hint_touch_denied
    TouchHelper.Reason.GRAB_FAILED -> R.string.hint_touch_busy
    else -> R.string.hint_touch_unreachable
}

private fun failureText(failure: AssistState.Failure): Int = when (failure) {
    AssistState.Failure.CAPTURE_DENIED -> R.string.capture_denied
    AssistState.Failure.OVERLAY_DENIED -> R.string.overlay_denied
    AssistState.Failure.MODEL_FAILED -> R.string.model_failed
    AssistState.Failure.START_FAILED -> R.string.start_failed
    AssistState.Failure.CAPTURE_ENDED -> R.string.capture_ended
    AssistState.Failure.ROOT_CAPTURE_FAILED -> R.string.root_capture_failed
}

/** The gift artwork is an actual local resource, not a network image. All actions use the existing activity flow. */
@Composable
fun HomeScreen(
    snapshot: AssistState.Snapshot,
    modelName: String?,
    detectsByColour: Boolean,
    touchAccess: TouchAccess,
    onStart: () -> Unit,
    onStop: () -> Unit,
    onOpenModels: () -> Unit,
    onOpenSettings: () -> Unit,
    onTouchAccess: () -> Unit,
) {
    val palette = AppTheme.palette
    val status = statusFor(snapshot)
    val motion = rememberHomeMotion()
    val modelValue = if (detectsByColour) stringResource(R.string.detect_by_colour)
        else modelName ?: stringResource(R.string.model_none)
    val touchValue = touchDescription(snapshot, touchAccess)
    val touchReady = when (val touch = snapshot.touch) {
        is AssistState.Touch.Connected -> !touch.blocked
        is AssistState.Touch.Unavailable, AssistState.Touch.Starting -> false
        AssistState.Touch.Off -> touchAccess.ready
    }
    var expanded by rememberSaveable { mutableStateOf(false) }

    BoxWithConstraints(Modifier.fillMaxSize().background(palette.background)) {
        RibbonBackdrop(motion)
        val wide = maxWidth >= 840.dp || (maxWidth > maxHeight && maxWidth >= 600.dp)
        val compact = maxHeight < 500.dp
        Column(
            modifier = Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(screenPadding()),
            horizontalAlignment = Alignment.CenterHorizontally,
        ) {
            Column(Modifier.widthIn(max = 1120.dp).fillMaxWidth()) {
                HomeHeader()
                Spacer(Modifier.height(24.dp))
                if (wide) {
                    Row(horizontalArrangement = Arrangement.spacedBy(24.dp), verticalAlignment = Alignment.Top) {
                        HeroCard(snapshot, status, motion, onStart, onStop, compact, Modifier.weight(1.15f))
                        Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(18.dp)) {
                            QuickActions(modelValue, detectsByColour, modelName != null, touchValue, touchReady,
                                onOpenModels, onOpenSettings, onTouchAccess, motion)
                            SessionDetails(status, modelValue, touchValue, expanded, { expanded = !expanded })
                        }
                    }
                } else {
                    HeroCard(snapshot, status, motion, onStart, onStop, compact, Modifier.fillMaxWidth())
                    Spacer(Modifier.height(28.dp))
                    QuickActions(modelValue, detectsByColour, modelName != null, touchValue, touchReady,
                        onOpenModels, onOpenSettings, onTouchAccess, motion)
                    Spacer(Modifier.height(18.dp))
                    SessionDetails(status, modelValue, touchValue, expanded, { expanded = !expanded })
                }
                Spacer(Modifier.height(22.dp))
                Text(stringResource(R.string.home_footer), style = MaterialTheme.typography.bodySmall,
                    color = palette.textDim, modifier = Modifier.padding(horizontal = 4.dp))
            }
        }
    }
}

@Composable
private fun HomeHeader() {
    val palette = AppTheme.palette
    Row(Modifier.fillMaxWidth().padding(top = 18.dp), verticalAlignment = Alignment.CenterVertically) {
        Column(Modifier.weight(1f)) {
            Text(stringResource(R.string.home_eyebrow), color = palette.accent,
                style = MaterialTheme.typography.labelSmall, letterSpacing = 2.sp)
            Spacer(Modifier.height(5.dp))
            Text(stringResource(R.string.app_name), color = palette.text, style = MaterialTheme.typography.headlineLarge,
                modifier = Modifier.semantics { heading() })
        }
        Surface(color = palette.surface, shape = CircleShape, border = BorderStroke(1.dp, palette.separator)) {
            Text("v${BuildConfig.AIMBUDDY_VERSION}", color = palette.textDim, style = MaterialTheme.typography.labelSmall,
                modifier = Modifier.padding(horizontal = 13.dp, vertical = 9.dp))
        }
    }
}

@Composable
private fun RibbonBackdrop(motion: HomeMotion) {
    Canvas(Modifier.fillMaxSize()) {
        val drift = sin(motion.seconds.value / 6f) * 16.dp.toPx()
        val ribbon = Path().apply {
            moveTo(size.width * .66f, -40f)
            cubicTo(size.width * 1.25f, size.height * .28f + drift,
                -size.width * .18f, size.height * .57f, size.width * .48f, size.height * 1.1f)
        }
        drawPath(ribbon, GiftRed.copy(alpha = .045f), style = Stroke(32.dp.toPx()))
        drawCircle(GiftRed.copy(alpha = .045f), 100.dp.toPx(),
            center = androidx.compose.ui.geometry.Offset(size.width + 12.dp.toPx(), size.height * .24f + drift))
    }
}

@Composable
private fun HeroCard(snapshot: AssistState.Snapshot, status: Status, motion: HomeMotion,
                     onStart: () -> Unit, onStop: () -> Unit, compact: Boolean, modifier: Modifier) {
    val phase = snapshot.phase
    val running = phase == AssistState.Phase.RUNNING
    val dotColor by animateColorAsState(
        if (status.isError) Color(0xFFFF9A83) else if (running) Color(0xFF90DFBB) else GiftRed,
        tween(320), label = "service status color")
    Surface(
        modifier = modifier.graphicsLayer {
            alpha = motion.entered.value
            translationY = (1f - motion.entered.value) * 20.dp.toPx()
        },
        color = HeroBlack, shape = RoundedCornerShape(30.dp),
    ) {
        Column(Modifier.padding(24.dp), horizontalAlignment = Alignment.CenterHorizontally) {
            Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween,
                verticalAlignment = Alignment.CenterVertically) {
                Text(stringResource(R.string.home_hero_label), color = HeroMuted,
                    style = MaterialTheme.typography.labelSmall, letterSpacing = 1.sp, modifier = Modifier.weight(1f))
                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(7.dp)) {
                    Canvas(Modifier.size(8.dp)) {
                        val pulse = if (running) .65f + .35f * ((sin(motion.seconds.value * PI.toFloat()) + 1f) / 2f) else 1f
                        drawCircle(dotColor.copy(alpha = pulse))
                    }
                    Text(status.title, color = dotColor, style = MaterialTheme.typography.labelMedium)
                }
            }
            // Keep the source image's aspect ratio and its full white ribbon. Float without cropping or blurring it.
            Image(
                painterResource(R.drawable.home_gift), contentDescription = null,
                contentScale = ContentScale.Fit,
                modifier = Modifier.padding(top = 12.dp).widthIn(max = 290.dp).fillMaxWidth().height(if (compact) 152.dp else 224.dp)
                    .graphicsLayer {
                        translationY = sin(motion.seconds.value * .85f) * 5.dp.toPx()
                        rotationZ = sin(motion.seconds.value * .55f) * 1.2f
                    },
            )
            Column(Modifier.fillMaxWidth().semantics { liveRegion = LiveRegionMode.Polite }) {
                Text(stringResource(when {
                    status.isError -> R.string.home_title_failed
                    running -> R.string.home_title_running
                    phase == AssistState.Phase.STARTING -> R.string.home_title_starting
                    phase == AssistState.Phase.STOPPING -> R.string.home_title_stopping
                    else -> R.string.home_title_ready
                }), color = Color.White, style = MaterialTheme.typography.headlineMedium,
                    modifier = Modifier.semantics { heading() })
                Spacer(Modifier.height(8.dp))
                Text(status.hint, color = HeroMuted, style = MaterialTheme.typography.bodyMedium,
                    modifier = Modifier.animateContentSize(tween(240)))
            }
            Spacer(Modifier.height(24.dp))
            StartControl(phase, onStart, onStop)
            Spacer(Modifier.height(12.dp))
            Text(stringResource(if (snapshot.isActive) R.string.home_running_note else R.string.home_start_note),
                color = HeroMuted, style = MaterialTheme.typography.bodySmall)
        }
    }
}

@Composable
private fun StartControl(phase: AssistState.Phase, onStart: () -> Unit, onStop: () -> Unit) {
    val idle = phase == AssistState.Phase.IDLE
    val starting = phase == AssistState.Phase.STARTING
    val stopping = phase == AssistState.Phase.STOPPING
    val interaction = remember { MutableInteractionSource() }
    val pressed by interaction.collectIsPressedAsState()
    val scale by androidx.compose.animation.core.animateFloatAsState(if (pressed) .975f else 1f, tween(120), label = "press")
    val label = stringResource(when {
        stopping -> R.string.status_stopping
        starting -> R.string.home_cancel_start
        idle -> R.string.home_start
        else -> R.string.home_stop
    })
    Surface(
        modifier = Modifier.fillMaxWidth().graphicsLayer { scaleX = scale; scaleY = scale }
            .clip(RoundedCornerShape(18.dp))
            .clickable(enabled = !stopping, role = Role.Button, interactionSource = interaction, indication = null) {
                if (idle) onStart() else onStop()
            },
        color = if (idle || starting) ButtonRed else Color.White,
        contentColor = if (idle || starting) Color.White else HeroBlack,
        shape = RoundedCornerShape(18.dp),
    ) {
        Row(Modifier.heightIn(min = 60.dp).padding(horizontal = 20.dp, vertical = 14.dp),
            verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
            if (starting || stopping) {
                CircularProgressIndicator(Modifier.size(22.dp), color = if (starting) Color.White else HeroBlack,
                    strokeWidth = 2.dp)
            } else {
                Icon(if (idle) Icons.Rounded.PlayArrow else Icons.Rounded.Stop, null, Modifier.size(24.dp))
            }
            Text(label, style = MaterialTheme.typography.labelLarge, modifier = Modifier.weight(1f))
            if (!stopping) Icon(Icons.AutoMirrored.Rounded.ArrowForward, null, Modifier.size(20.dp))
        }
    }
}

@Composable
private fun QuickActions(model: String, byColour: Boolean, hasModel: Boolean, touch: String, touchReady: Boolean,
                         onModels: () -> Unit, onSettings: () -> Unit, onTouch: () -> Unit, motion: HomeMotion) {
    val palette = AppTheme.palette
    Column(verticalArrangement = Arrangement.spacedBy(12.dp)) {
        Text(stringResource(R.string.home_quick_actions), color = palette.text,
            style = MaterialTheme.typography.titleLarge, modifier = Modifier.padding(start = 4.dp).semantics { heading() })
        FeatureCard("01", stringResource(if (byColour) R.string.row_detection else R.string.row_model), model,
            stringResource(if (hasModel || byColour) R.string.home_configured else R.string.home_needs_setup),
            Icons.Rounded.Memory, if (hasModel || byColour) palette.accent else palette.warning,
            if (byColour) onSettings else onModels, motion, .06f)
        FeatureCard("02", stringResource(R.string.row_touch_access), touch,
            stringResource(if (touchReady) R.string.home_configured else R.string.home_needs_setup),
            Icons.Rounded.TouchApp, if (touchReady) palette.success else palette.warning, onTouch, motion, .14f)
        FeatureCard("03", stringResource(R.string.row_settings), stringResource(R.string.home_settings_hint),
            null, Icons.Rounded.Settings, palette.textDim, onSettings, motion, .22f)
    }
}

@Composable
private fun FeatureCard(number: String, title: String, subtitle: String, badge: String?, icon: ImageVector,
                        tint: Color, onClick: () -> Unit, motion: HomeMotion, delay: Float) {
    val palette = AppTheme.palette
    val interaction = remember { MutableInteractionSource() }
    val pressed by interaction.collectIsPressedAsState()
    val scale by androidx.compose.animation.core.animateFloatAsState(if (pressed) .985f else 1f, tween(110), label = "card press")
    Surface(
        modifier = Modifier.fillMaxWidth().graphicsLayer {
            val progress = ((motion.entered.value - delay) / (1f - delay)).coerceIn(0f, 1f)
            alpha = progress
            translationY = (1f - progress) * 26.dp.toPx()
            scaleX = scale; scaleY = scale
        }.clip(RoundedCornerShape(23.dp))
            .clickable(role = Role.Button, interactionSource = interaction, indication = null, onClick = onClick),
        shape = RoundedCornerShape(23.dp), color = palette.surface,
        border = BorderStroke(1.dp, palette.separator.copy(alpha = .55f)),
    ) {
        Row(Modifier.padding(18.dp), verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(14.dp)) {
            Box(Modifier.size(46.dp).background(tint.copy(alpha = .11f), RoundedCornerShape(15.dp)),
                contentAlignment = Alignment.Center) {
                Icon(icon, null, Modifier.size(23.dp), tint = tint)
            }
            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(5.dp)) {
                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(title, color = palette.text, style = MaterialTheme.typography.titleMedium,
                        modifier = Modifier.weight(1f, fill = false))
                    if (badge != null) Text(badge, color = tint, style = MaterialTheme.typography.labelSmall,
                        modifier = Modifier.background(tint.copy(alpha = .08f), CircleShape).padding(horizontal = 7.dp, vertical = 3.dp))
                }
                Text(subtitle, color = palette.textDim, style = MaterialTheme.typography.bodySmall,
                    maxLines = 2, overflow = TextOverflow.Ellipsis)
            }
            Column(horizontalAlignment = Alignment.End, verticalArrangement = Arrangement.spacedBy(9.dp)) {
                Text(number, style = MaterialTheme.typography.labelSmall, color = palette.textDim.copy(alpha = .6f))
                Icon(Icons.AutoMirrored.Rounded.ArrowForward, null, Modifier.size(18.dp), tint = palette.textDim)
            }
        }
    }
}

@Composable
private fun SessionDetails(status: Status, model: String, touch: String, expanded: Boolean, onToggle: () -> Unit) {
    val palette = AppTheme.palette
    val rotation by androidx.compose.animation.core.animateFloatAsState(if (expanded) 180f else 0f,
        tween(240), label = "details arrow")
    val expansionState = stringResource(if (expanded) R.string.home_collapse else R.string.home_expand)
    Surface(shape = RoundedCornerShape(23.dp), color = palette.surface,
        border = BorderStroke(1.dp, palette.separator.copy(alpha = .55f))) {
        Column(Modifier.fillMaxWidth()) {
            Row(Modifier.fillMaxWidth().semantics { stateDescription = expansionState }.clickable(role = Role.Button,
                onClickLabel = stringResource(if (expanded) R.string.home_collapse else R.string.home_expand), onClick = onToggle)
                .padding(18.dp), verticalAlignment = Alignment.CenterVertically) {
                Column(Modifier.weight(1f)) {
                    Text(stringResource(R.string.home_session), color = palette.text, style = MaterialTheme.typography.titleSmall)
                    Spacer(Modifier.height(4.dp))
                    Text(status.title, color = if (status.isError) palette.danger else palette.textDim,
                        style = MaterialTheme.typography.bodySmall)
                }
                Icon(Icons.Rounded.ExpandMore, null, Modifier.size(24.dp).graphicsLayer { rotationZ = rotation }, tint = palette.textDim)
            }
            AnimatedVisibility(expanded, enter = expandVertically(tween(240)) + fadeIn(tween(200)),
                exit = shrinkVertically(tween(200)) + fadeOut(tween(140))) {
                Column(Modifier.padding(start = 18.dp, end = 18.dp, bottom = 18.dp), verticalArrangement = Arrangement.spacedBy(13.dp)) {
                    Box(Modifier.fillMaxWidth().height(1.dp).background(palette.separator.copy(alpha = .5f)))
                    DetailLine(stringResource(R.string.row_model), model)
                    DetailLine(stringResource(R.string.row_touch_access), touch)
                    Text(status.hint, color = palette.textDim, style = MaterialTheme.typography.bodySmall)
                }
            }
        }
    }
}

@Composable
private fun DetailLine(label: String, value: String) {
    val palette = AppTheme.palette
    Row(horizontalArrangement = Arrangement.spacedBy(14.dp)) {
        Text(label, color = palette.textDim, style = MaterialTheme.typography.bodySmall, modifier = Modifier.width(72.dp))
        Text(value, color = palette.text, style = MaterialTheme.typography.bodySmall, modifier = Modifier.weight(1f))
    }
}

@Composable
private fun touchDescription(snapshot: AssistState.Snapshot, access: TouchAccess): String = when (val touch = snapshot.touch) {
    is AssistState.Touch.Connected -> if (touch.blocked) stringResource(R.string.home_touch_blocked) else when (touch.route) {
        TouchHelper.Route.ROOT -> stringResource(R.string.touch_root)
        TouchHelper.Route.SHIZUKU -> stringResource(R.string.touch_shizuku)
    }
    AssistState.Touch.Starting -> stringResource(R.string.hint_connecting)
    is AssistState.Touch.Unavailable -> stringResource(unavailableHint(touch.reason))
    AssistState.Touch.Off -> when {
        access.shizuku == ShizukuStatus.READY -> stringResource(R.string.touch_shizuku)
        access.root == RootShell.Status.ALLOWED -> stringResource(R.string.touch_root)
        else -> stringResource(R.string.touch_not_set_up)
    }
}
