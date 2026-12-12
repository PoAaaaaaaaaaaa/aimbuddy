package com.aimbuddy

import android.content.Context
import android.content.SharedPreferences
import android.content.res.AssetManager
import android.util.Log
import java.io.File
import java.io.IOException
import java.io.InputStream
import java.security.MessageDigest

private const val TAG = "BundledModel"

/** One file the app ships with a model: where it is inside the APK, what it is called on disk, and what it must hash to. */
data class BundledFile(val assetPath: String, val fileName: String, val sizeBytes: Long, val sha256: String)

/**
 * A detection model that travels inside the APK.
 *
 * The model store is the project's `model` folder, served from GitHub, and the app carries no model of its own: a
 * phone with no network cannot start at all. A bundled model is the way out of that, so it is kept to the same shape
 * the store uses — `model.param`, `model.bin` and `model.json` in one folder — and released into the same place a
 * downloaded model goes, `files/models/<id>/`. Everything after that (the catalog, the detector, the screens) cannot
 * tell a bundled model from a downloaded one, which is why nothing below the catalog had to change.
 *
 * The files are read out of the APK rather than run from it: NCNN wants a path it can open, and `filesDir` is the one
 * place the app may write. The copy is verified against the SHA-256 recorded here, so a build whose assets drifted
 * from the description refuses to install rather than shipping a model that decodes nonsense.
 */
data class BundledModel(
    val id: String,
    val title: String,
    val description: String,
    val author: String,
    val version: Int,
    val inputSize: Int,
    val roles: List<String>,
    val files: List<BundledFile>,
) {
    val totalSizeBytes: Long get() = files.sumOf { it.sizeBytes }

    /** The folder inside the APK holding this model's files. */
    val assetDir: String get() = "models/$id"

    fun paramFile(): BundledFile = files.first { it.fileName.endsWith(".param") }
    fun binFile(): BundledFile = files.first { it.fileName.endsWith(".bin") }

    /**
     * The file the detector opens: the `.param` of an NCNN pair, or the one `.onnx` / `.tflite` file of a format that
     * keeps its weights inside it.
     */
    fun modelFile(): BundledFile = files.first {
        it.fileName.endsWith(".param") || it.fileName.endsWith(".onnx") || it.fileName.endsWith(".tflite")
    }

    /** The weights of an NCNN pair; null for a format that holds them in [modelFile]. */
    fun weightsFile(): BundledFile? = files.firstOrNull { it.fileName.endsWith(".bin") }
}

/**
 * Releases the models the app ships with into the models folder, once per version, and keeps the record that says so.
 *
 * Installing is idempotent: a folder already holding files that match the recorded hashes is left alone, so the cost
 * on every start is the verification of the recorded files rather than recopying the model. A folder whose files do not match — a half-written
 * copy, or a build that shipped different weights under the same id — is replaced whole, through the same
 * download-then-swap dance the store uses, so a failure halfway leaves the working copy in place.
 */
object BundledModels {

    /**
     * The only model packaged in this build: Valorant V13.
     *
     * The manifest below must match the unmodified assets byte-for-byte. The four output classes
     * remain in the model; the profile tracks only enemies and leaves the other classes ignored.
     * Imported/downloaded models stay separate from this built-in list.
     */
    val all: List<BundledModel> = listOf(
        BundledModel(
            id = "valorant-v14",
            title = "Valorant V14 (yolo26s 12k x640)",
            description = "yolo26s trained at 640 px on 12000 Valorant frames relabelled by yolo26x, then exported at 384 px and w16a16 quantized. Class 0 is an enemy to track; classes 1-3 (enemy head, crosshair, teammate) are ignored. Runs on the Hexagon NPU through ONNX Runtime + QNN at about 2.3 ms a frame, and falls back to the CPU when the phone has no QAIRT beside the app.",
            author = "PoA",
            version = 14,
            inputSize = 384,
            roles = listOf("body", "ignore", "ignore", "ignore"),
            files = listOf(
                BundledFile("models/valorant-v14/model.onnx", "model.onnx", 19089526L,
                    "5a71948f816a18e1cf3f8ffcf8edef0c8aafe61ec40ec84f518fe0ffece38e23"),
                BundledFile("models/valorant-v14/model.json", "model.json", 531L,
                    "bca50aaefaf6fb907d8b3d93e4a3ffc3aaa7a8570f631ed72546234d2cdc95b7"),
            ),
        ),
    )

    /**
     * Ids of models earlier builds carried. Their folders are deleted on the first start after the upgrade: a model
     * that is no longer shipped would otherwise sit in `models` for ever, listed and selectable.
     */
    private val retired: List<String> = listOf(
        "robot-range-384", "robot-range-v2", "robot-range-v4", "robot-range-v5", "robot-range-v6",
        "robot-range-v7", "robot-range-v10", "robot-range-v11", "valorant-v12", "valorant-v13",
    )

    private const val PREFS_NAME = "aimbuddy_bundled"
    /** The version of each bundled model that is on disk, by id. */
    private const val KEY_INSTALLED_VERSION = "installed_version_"
    /** The ids of bundled models the player removed on purpose; those are not put back. */
    private const val KEY_DECLINED = "declined_"

    /** Set once the first time a model is checked in this process; see [retireOldModels]. */
    private val retiredCleaned = java.util.concurrent.atomic.AtomicBoolean(false)

    fun isBundled(id: String): Boolean = all.any { it.id == id }

    fun bundled(id: String): BundledModel? = all.firstOrNull { it.id == id }

    private fun prefs(context: Context): SharedPreferences =
        context.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)

    /**
     * Stops a bundled model from being released again after the player deletes it. The model stays deletable — a
     * phone that does not want it should not have it forced back — and this is what makes the deletion stick.
     */
    fun decline(context: Context, id: String) {
        if (!isBundled(id)) {
            return
        }
        prefs(context).edit().putBoolean(KEY_DECLINED + id, true).apply()
        Log.i(TAG, "$id will not be released again")
    }

    /** Undoes [decline], for a screen that offers the model back. */
    fun accept(context: Context, id: String) {
        prefs(context).edit().remove(KEY_DECLINED + id).apply()
    }

    fun isDeclined(context: Context, id: String): Boolean = prefs(context).getBoolean(KEY_DECLINED + id, false)

    /**
     * Makes sure every bundled model the player has not removed is on disk and on the catalog, and that one of them
     * is in use when nothing else is. Returns true when anything was written.
     *
     * Called from the app's model list and again when the assist starts, because the assist can be started against a
     * catalog the app has not looked at since the model was deleted.
     */
    fun ensureInstalled(context: Context, catalog: ModelCatalog): Boolean {
        var changed = retireOldModels(context, catalog)
        for (model in all) {
            if (isDeclined(context, model.id)) {
                continue
            }
            try {
                if (release(context, model)) {
                    changed = true
                }
            } catch (e: IOException) {
                // A phone out of space, or an APK whose assets are not what this class describes. Either way the
                // player is told the model is missing, which is true, instead of the app refusing to open.
                Log.w(TAG, "${model.id} could not be released: ${e.message}")
                continue
            }
            if (register(context, catalog, model)) {
                changed = true
            }
        }
        return changed
    }

    /**
     * Retires only app-owned bundled copies. An imported or store model is never removed just
     * because its id resembles an old bundled model. An unlisted folder is removed only when
     * our installation preferences prove it was released from an earlier APK.
     */
    private fun retireOldModels(context: Context, catalog: ModelCatalog): Boolean {
        if (!retiredCleaned.compareAndSet(false, true)) {
            return false
        }
        var changed = false
        val preferences = prefs(context)
        for (id in retired) {
            if (isBundled(id)) {
                continue
            }
            if (catalog.retireBundledModel(id, previouslyBundled = preferences.contains(KEY_INSTALLED_VERSION + id))) {
                changed = true
                Log.i(TAG, "Retired the app-owned bundled model $id")
            }
            preferences.edit().remove(KEY_INSTALLED_VERSION + id).remove(KEY_DECLINED + id).apply()
        }
        return changed
    }

    /** Puts the model's files in place when they are missing or differ from what this build describes. */
    private fun release(context: Context, model: BundledModel): Boolean {
        val targetDir = File(context.filesDir, "models/${model.id}")
        val installedVersion = prefs(context).getInt(KEY_INSTALLED_VERSION + model.id, 0)
        if (installedVersion == model.version && filesMatch(targetDir, model)) {
            return false
        }

        val parent = targetDir.parentFile ?: throw IOException("There is no place to put the model")
        if (!parent.exists() && !parent.mkdirs()) {
            throw IOException("Could not create ${parent.path}")
        }
        val work = File(parent, targetDir.name + DOWNLOAD_SUFFIX)
        work.deleteRecursively()
        if (!work.mkdirs()) {
            throw IOException("Could not create ${work.path}")
        }

        var finished = false
        try {
            for (file in model.files) {
                val copy = File(work, file.fileName)
                val digest = copyAsset(context, file, copy)
                if (digest != file.sha256) {
                    throw IOException("${file.assetPath} hashes to $digest, not ${file.sha256}")
                }
            }
            swapIn(work, targetDir)
            finished = true
        } finally {
            if (!finished) {
                work.deleteRecursively()
            }
        }

        prefs(context).edit().putInt(KEY_INSTALLED_VERSION + model.id, model.version).apply()
        Log.i(TAG, "Released ${model.id} v${model.version} (${model.totalSizeBytes} bytes)")
        return true
    }

    /** True when every file is there at the size this build describes and hashes to what it says. */
    private fun filesMatch(dir: File, model: BundledModel): Boolean {
        return model.files.all { file ->
            val copy = File(dir, file.fileName)
            copy.isFile && copy.length() == file.sizeBytes && sha256Of(copy) == file.sha256
        }
    }

    /** Copies one asset out of the APK, returning the SHA-256 of what was written. */
    private fun copyAsset(context: Context, file: BundledFile, to: File): String {
        val digest = MessageDigest.getInstance("SHA-256")
        val buffer = ByteArray(64 * 1024)
        context.assets.open(file.assetPath, AssetManager.ACCESS_STREAMING).use { input: InputStream ->
            to.outputStream().use { output ->
                while (true) {
                    val read = input.read(buffer)
                    if (read < 0) {
                        break
                    }
                    digest.update(buffer, 0, read)
                    output.write(buffer, 0, read)
                }
            }
        }
        if (to.length() != file.sizeBytes) {
            throw IOException("${file.fileName} is ${to.length()} bytes, not ${file.sizeBytes}")
        }
        return digest.digest().joinToString("") { "%02x".format(it) }
    }

    private fun sha256Of(file: File): String {
        val digest = MessageDigest.getInstance("SHA-256")
        val buffer = ByteArray(64 * 1024)
        file.inputStream().use { input ->
            while (true) {
                val read = input.read(buffer)
                if (read < 0) {
                    break
                }
                digest.update(buffer, 0, read)
            }
        }
        return digest.digest().joinToString("") { "%02x".format(it) }
    }

    /**
     * The files of `model` as the detector sees them, or null when what is on disk is not a model this build knows.
     * A `.onnx` or `.tflite` file stands alone; an NCNN pair needs both of its halves.
     */
    private fun modelFilesIn(dir: File, model: BundledModel): ModelFiles? {
        val main = model.modelFile()
        val mainPath = File(dir, main.fileName).path
        return when {
            main.fileName.endsWith(".onnx", ignoreCase = true) -> ModelFiles.Onnx(mainPath)
            main.fileName.endsWith(".tflite", ignoreCase = true) -> ModelFiles.Tflite(mainPath)
            else -> model.weightsFile()?.let { ModelFiles.Ncnn(mainPath, File(dir, it.fileName).path) }
        }
    }

    /**
     * Puts the released model on the catalog, or brings an entry that is already there up to this build's version.
     *
     * The entry is made active only when nothing else can be used: a player who chose a downloaded model keeps it,
     * and a bundled model is a floor under the app, not a preference.
     */
    private fun register(context: Context, catalog: ModelCatalog, model: BundledModel): Boolean {
        val dir = File(context.filesDir, "models/${model.id}")
        val files = modelFilesIn(dir, model) ?: return false
        if (!files.paths.all { File(it).isFile }) {
            return false
        }
        val existing = catalog.getInstalledModels().firstOrNull { it.id == model.id }
        if (existing != null && existing.version == model.version && existing.source == ModelSource.BUNDLED &&
            existing.files == files) {
            return false
        }
        val nothingToUse = catalog.getActiveModel() == null
        catalog.addOrUpdateModel(
            InstalledModel(
                id = model.id,
                title = model.title,
                description = model.description,
                source = ModelSource.BUNDLED,
                files = files,
                totalSizeBytes = model.totalSizeBytes,
                version = model.version,
            ),
            makeActive = nothingToUse,
        )
        Log.i(TAG, "Listed ${model.id} v${model.version}${if (nothingToUse) " as the model in use" else ""}")
        return true
    }
}