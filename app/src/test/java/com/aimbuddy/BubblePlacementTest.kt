package com.aimbuddy

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * The floating button's placement, which is what makes it stay out of the holding hand's way.
 *
 * The arithmetic is in `core/overlay_lean.h` and is tested there; [BubblePlacement] mirrors it for the window, because
 * a JNI call per display frame to compute eight lines of trigonometry would be the more expensive half of the work. A
 * mirror can drift, so what matters here is that it agrees with the C++ side and that the two properties the player
 * actually sees hold: the button turns towards the eye, and it slides away from the lowered side.
 */
class BubblePlacementTest {

    private fun placement(roll: Float, pitch: Float = 0f) = BubblePlacement.placementFor(
        rollDegrees = roll,
        pitchDegrees = pitch,
        areaWidthPx = 2400f,
        areaHeightPx = 1080f,
        bubbleSizePx = 180f,
        restX = 1200f,
        restY = 540f,
    )

    @Test
    fun leavesALevelDeviceExactlyWhereItWasPut() {
        val pose = placement(0f)
        assertEquals(1200f, pose.centreX, 1e-3f)
        assertEquals(540f, pose.centreY, 1e-3f)
        assertEquals(0f, pose.rotationDegrees, 1e-3f)
    }

    @Test
    fun ignoresAHandHeldALittleAskew() {
        // Five degrees is how differently two people hold the same phone; correcting it would be a twitch, not a help.
        val pose = placement(5f)
        assertEquals(1200f, pose.centreX, 1e-3f)
        assertEquals(0f, pose.rotationDegrees, 1e-3f)
    }

    @Test
    fun turnsTowardsTheEyeAndSlidesFromTheLoweredSide() {
        // The right side is lower, so the right hand is holding the phone: the button turns back and moves left.
        val pose = placement(30f)
        assertTrue("turned back towards the player", pose.rotationDegrees < 0f)
        assertTrue("never past the cap", pose.rotationDegrees > -BubblePlacement.LEAN_MAX_TURN_DEGREES - 1e-3f)
        assertTrue("slid away from the holding hand", pose.centreX < 1200f)
        assertTrue("kept whole on the screen", pose.centreX >= 90f)
    }

    @Test
    fun mirrorsForTheOtherHand() {
        val right = placement(30f)
        val left = placement(-30f)
        assertEquals(-(right.centreX - 1200f), left.centreX - 1200f, 1e-3f)
        assertEquals(-right.rotationDegrees, left.rotationDegrees, 1e-3f)
    }

    @Test
    fun fadesInBetweenTheTwoAnglesAndIsCapped() {
        val small = placement(10f)
        val large = placement(22f)
        assertTrue(kotlin.math.abs(small.rotationDegrees) > 0f)
        assertTrue(kotlin.math.abs(large.rotationDegrees) > kotlin.math.abs(small.rotationDegrees))
        assertTrue(kotlin.math.abs(large.centreX - 1200f) > kotlin.math.abs(small.centreX - 1200f))
        // A phone held almost sideways does not turn the button through the window.
        assertTrue(kotlin.math.abs(placement(85f).rotationDegrees) <= BubblePlacement.LEAN_MAX_TURN_DEGREES + 1e-3f)
    }

    @Test
    fun keepsTheButtonWholeInsideASmallScreen() {
        val pose = BubblePlacement.placementFor(
            rollDegrees = 60f,
            pitchDegrees = 0f,
            areaWidthPx = 480f,
            areaHeightPx = 320f,
            bubbleSizePx = 150f,
            restX = 60f,
            restY = 160f,
        )
        assertTrue(pose.centreX - 75f >= -1e-3f)
        assertTrue(pose.centreX + 75f <= 480f + 1e-3f)
        assertTrue(pose.centreY - 75f >= -1e-3f)
        assertTrue(pose.centreY + 75f <= 320f + 1e-3f)
    }

    @Test
    fun saysNothingAboutAWindowWithNoSize() {
        val pose = BubblePlacement.placementFor(40f, 20f, 0f, 0f, 180f, 100f, 200f)
        assertEquals(100f, pose.centreX, 1e-3f)
        assertEquals(200f, pose.centreY, 1e-3f)
        assertEquals(0f, pose.rotationDegrees, 1e-3f)
    }

    @Test
    fun answersATipOnlyOnceItIsAlsoRolled() {
        val level = placement(0f, 30f)
        assertEquals(540f, level.centreY, 1e-3f)
        val rolledUp = placement(30f, 30f)
        val rolledDown = placement(30f, -30f)
        assertNotEquals(rolledUp.centreY, rolledDown.centreY)
    }

    @Test
    fun agreesWithTheNativeConstants() {
        // The two sides must not drift apart quietly: the C++ file is the one with the reasoning and the tests, and this
        // mirror only exists to save a JNI call per frame.
        assertEquals(6f, BubblePlacement.LEAN_START_DEGREES, 1e-6f)
        assertEquals(26f, BubblePlacement.LEAN_FULL_DEGREES, 1e-6f)
        assertEquals(0.55f, BubblePlacement.LEAN_TURN_SHARE, 1e-6f)
        assertEquals(32f, BubblePlacement.LEAN_MAX_TURN_DEGREES, 1e-6f)
        assertEquals(0.16f, BubblePlacement.LEAN_TRAVEL_SHARE, 1e-6f)
        assertEquals(0.35f, BubblePlacement.LEAN_PITCH_SHARE, 1e-6f)
        assertEquals(0.15f, BubblePlacement.LEAN_EDGE_MARGIN_SHARE, 1e-6f)
    }
}