package com.aimbuddy.ui.home

import androidx.compose.animation.core.Animatable
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.tween
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.Stable
import androidx.compose.runtime.State
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.snapshotFlow
import androidx.compose.runtime.withFrameNanos
import androidx.compose.ui.MotionDurationScale
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.compose.LocalLifecycleOwner
import androidx.lifecycle.repeatOnLifecycle
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.isActive

/** Read these states in drawing/layer lambdas: a motion frame must not recompose the whole home screen. */
@Stable
internal class HomeMotion(val entered: State<Float>, val seconds: State<Float>)

@Composable
internal fun rememberHomeMotion(): HomeMotion {
    val owner = LocalLifecycleOwner.current
    val entrance = remember { Animatable(0f) }
    val seconds = remember { mutableFloatStateOf(0f) }
    val motion = remember(entrance, seconds) { HomeMotion(entrance.asState(), seconds) }
    LaunchedEffect(owner) {
        owner.lifecycle.repeatOnLifecycle(Lifecycle.State.RESUMED) {
            val durationScale = currentCoroutineContext()[MotionDurationScale]
            // React when the system animation scale changes while the screen is already visible.
            snapshotFlow { durationScale?.scaleFactor ?: 1f }.collectLatest { scale ->
                if (scale <= 0f) {
                    entrance.snapTo(1f)
                    seconds.floatValue = 0f
                    return@collectLatest
                }
                if (entrance.value < 1f) entrance.animateTo(1f, tween(650, easing = LinearEasing))
                var previous = 0L
                while (currentCoroutineContext().isActive) {
                    withFrameNanos { frame ->
                        if (previous != 0L) {
                            seconds.floatValue += ((frame - previous) * 1e-9f).coerceIn(0f, 0.05f) / scale
                        }
                        previous = frame
                    }
                }
            }
        }
    }
    return motion
}