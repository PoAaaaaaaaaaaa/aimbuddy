package com.aimbuddy

/** Internal feed locations. These are data sources, not user-facing navigation. */
object Project {
    const val OWNER = "1337Xcode"
    const val REPOSITORY = "AimBuddy"
    const val BRANCH = "master"

    /** The project's published releases, which the app reads to see whether there is a newer version. */
    const val RELEASES_URL = "https://api.github.com/repos/$OWNER/$REPOSITORY/releases?per_page=10"

    /** Where the model store's files are served from: the project's `model` folder. */
    const val STORE_URL = "https://raw.githubusercontent.com/$OWNER/$REPOSITORY/$BRANCH/model"
}
