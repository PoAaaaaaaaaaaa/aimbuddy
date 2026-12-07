package com.aimbuddy

/** Navigation contract shared by the native floating menu, service and Compose activity. */
object OverlayNavigation {
    const val EXTRA_PAGE = "com.aimbuddy.extra.OVERLAY_PAGE"
    fun pageForAction(action: Int): String? = when (action) {
        0 -> "home"
        1 -> "models"
        2 -> "touch"
        3 -> "settings"
        else -> null
    }
    fun validPage(page: String?): String? = page?.takeIf { it in setOf("home", "models", "touch", "settings") }
}
