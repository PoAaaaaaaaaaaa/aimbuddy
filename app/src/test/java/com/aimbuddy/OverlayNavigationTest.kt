package com.aimbuddy

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test

class OverlayNavigationTest {
    @Test fun everyNativeActionHasAnApplicationPage() {
        assertEquals("home", OverlayNavigation.pageForAction(0))
        assertEquals("models", OverlayNavigation.pageForAction(1))
        assertEquals("touch", OverlayNavigation.pageForAction(2))
        assertEquals("settings", OverlayNavigation.pageForAction(3))
    }
    @Test fun unknownActionsAndPagesAreRejected() {
        assertNull(OverlayNavigation.pageForAction(-1))
        assertNull(OverlayNavigation.pageForAction(4))
        assertNull(OverlayNavigation.validPage("https://example.org"))
        assertNull(OverlayNavigation.validPage(null))
        assertEquals("models", OverlayNavigation.validPage("models"))
    }
}