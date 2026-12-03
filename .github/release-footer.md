### Downloads

- `AimBuddy-v{{VERSION}}.apk` is the app. Install this one.
- `AimBuddy-v{{VERSION}}-debug.apk` is a debuggable build for testing and bug reports. It installs beside the app as a separate app (`com.aimbuddy.debug`) and does not replace it.

Both files carry a detection model inside the APK, so a phone with no network can start. `Robot Range V10` is released
into the models folder on first start; the Models page also lists the store's models and takes your own files.

If Android says "App not installed as package conflicts with an existing package", the copy on your phone was signed with a different key. Uninstall it once, then install again. Releases from 0.3.0-beta.2 on are signed with the same key, so they install over each other.
