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
 * on every start is a `stat` of three files, not a 9.6 MB hash. A folder whose files do not match — a half-written
 * copy, or a build that shipped different weights under the same id — is replaced whole, through the same
 * download-then-swap dance the store uses, so a failure halfway leaves the working copy in place.
 */
object BundledModels {

    /**
     * The models this build carries.
     *
     * `robot-range-v11` is the model this build ships, and the first one that runs on the NPU. It is the same kind of
     * graph as V10 — `yolov8n` at 384 px, two classes, 3024 anchors, so the same `(6, 3024)` answer the decoder already
     * reads — exported to ONNX rather than NCNN, because ONNX Runtime's QNN provider is what compiles a graph for the
     * Hexagon DSP. About 0.9 ms a frame there against 22 ms on the CPU, which is the whole reason for the change.
     *
     * The paragraphs below describe V10, which this build retires. They are kept because they are why the classes are
     * what they are: V10 keys on the rim the game draws rather than on appearance, and V11 was trained on that same
     * data with the same two classes.
     *

     * `robot-range-v10` is the model this build ships. Same graph as V7 — the same 320 layers, the same 3024 anchors
     * and the same two classes, so the same decoding — with new weights and a different `.param`, and it is the first
     * of these built from a `s`-scale backbone rather than an `n`-scale one.
     *
     * What it changes is how a teammate is recognised. V7 was trained on a capture where teammates were mostly shown
     * with no outline at all, and it learned to separate them by appearance: it got teammate F1 from 0.124 to 0.950,
     * but it gave up eight points of teammate recall on the older map set, and appearance does not transfer between
     * teams or maps. V10 keys on the rim the game itself draws — **red or orange means an enemy, cyan or no rim means
     * a teammate** — which is a property of the game rather than of one capture's art.
     *
     * The `.bin` is 9.62 MB against V7's 9.60 MB, so the two are the same size on disk and the load path is
     * unchanged. Its weights were trained with INT8 quantisation-aware training; the file itself holds float32, so
     * nothing in the inference path needs to change for it — see the note on `use_int8_inference` in
     * `detector/ncnn_detector.cpp`.
     *
     * V7 and everything before it are retired rather than kept alongside: each separates enemies from teammates less
     * reliably, and a player who stayed on one would keep the error this build exists to remove. [retired] has the
     * mechanism.
     *
     * Its output is `(6, 3024)`: four box values and two class scores per anchor, which the app reads as
     * `kChannelsFirst` with two classes. `roles: ["body", "ignore"]` says class 0 is an enemy to outline and track and
     * class 1 is a teammate to leave alone — `coveredByIgnored` in the decoder drops a body box that a surer ignored
     * box sits on, which is what makes one figure both boxed and not aimed at.
     *
     * `inputSize: 384` skips the detector's probe over 256/320/384/416/512/640, and `inferInputSize(3024)` agrees:
     * `(384/8)² + (384/16)² + (384/32)² = 2304 + 576 + 144 = 3024`.
     */
    val all: List<BundledModel> = listOf(
        BundledModel(
            id = "robot-range-v11",
            title = "Robot Range V11",
            description = "yolov8n at 384 px, run on the NPU. Class 0 is an enemy to track; class 1 is a teammate the model was taught to leave alone.",
            author = "PoA",
            version = 11,
            inputSize = 384,
            // Class 1 is an ignored class here, unlike V10: V11 was trained to put teammates in a class of their own,
            // so the decoder can drop them without a colour rule. Note what that also does — `coveredByIgnored` drops
            // a body box that a surer ignored box sits on, so a teammate standing in front of an enemy hides that
            // enemy. That is the intended reading of "a teammate is in the way", not a bug, but it is worth knowing
            // before wondering where a detection went.
            roles = listOf("body", "ignore"),
            files = listOf(
                BundledFile("models/robot-range-v11/model.onnx", "model.onnx", 12651365L,
                    "9fbb6de35c0e963c520a390383ec6bfefaf31009627e9b4463110d63acaaf097"),
                BundledFile("models/robot-range-v11/model.json", "model.json", 320L,
                    "471f4546c553d3e0e97f2f27913acbcc8c08204f5eedd447992567e0ef1760bf"),
            ),
        ),
        BundledModel(
            id = "valorant-v12",
            title = "Valorant V12",
            description = "yolo26s trained on 620 Valorant frames at 384 px, run on the NPU. Class 0 is an enemy to track; the enemy head, the crosshair and a teammate are classes of their own and are left alone.",
            author = "PoA",
            version = 1,
            inputSize = 384,
            // Four classes here, not two: the export separates the enemy's head and the game's crosshair from the
            // body, so `coveredByIgnored` can drop a box that sits on a crosshair without needing a colour rule.
            // Listed after V11 on purpose — `register` makes a bundled model active only when nothing else can be
            // used, so the first entry stays the one a fresh install starts on.
            roles = listOf("body", "ignore", "ignore", "ignore"),
            files = listOf(
                BundledFile("models/valorant-v12/model.onnx", "model.onnx", 19089527L,
                    "4e873a1b336e87185ae4101342842e860b5a50c33edb8ba21e1eaa48daac19a2"),
                BundledFile("models/valorant-v12/model.json", "model.json", 451L,
                    "813b7594ed3218287ec2bc9e6f3c2c511249ae705989def781eb677440c9aad7"),
            ),
        ),
    )

    /**
     * Ids of models earlier builds carried. Their folders are deleted on the first start after the upgrade: a model
     * that is no longer shipped would otherwise sit in `files/models` for ever, listed and selectable.
     */
    private val retired: List<String> = listOf(
        "robot-range-384", "robot-range-v2", "robot-range-v4", "robot-range-v5", "robot-range-v6",
        "robot-range-v7", "robot-range-v10",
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
     * Removes models an earlier build carried and this one does not. Runs once per process.
     *
     * Without this, upgrading leaves the old model in `files/models`, on the catalog, selectable and aimable, with
     * nothing left that would ever update or remove it. The catalog entry goes first, so the files are only deleted
     * once nothing points at them; [ModelCatalog.deleteModel] would then also pick a different model as the one in
     * use, which is what should happen when the model in use disappears.
     */
    private fun retireOldModels(context: Context, catalog: ModelCatalog): Boolean {
        if (!retiredCleaned.compareAndSet(false, true)) {
            return false
        }
        var changed = false
        for (id in retired) {
            if (isBundled(id)) {
                continue   // still shipped: never retire a model this build carries
            }
            val listed = catalog.getInstalledModels().any { it.id == id }
            if (listed) {
                catalog.deleteModel(id)
                changed = true
                Log.i(TAG, "Retired $id, which this build no longer carries")
            }
            // A folder left without a catalog entry (a release that failed halfway, or a catalog already cleaned).
            val folder = File(context.filesDir, "models/$id")
            if (folder.exists() && folder.deleteRecursively()) {
                changed = true
            }
            prefs(context).edit().remove(KEY_INSTALLED_VERSION + id).remove(KEY_DECLINED + id).apply()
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