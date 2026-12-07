package com.aimbuddy

import org.json.JSONObject
import org.junit.Assert.*
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.security.MessageDigest

/** Packaging and safe upgrade coverage. Does not load a native model or need an Android service. */
class BundledV13Test {
    @get:Rule val temporary = TemporaryFolder()

    @Test fun onlyV13IsRegisteredAndPackagedWithMatchingBytes() {
        val model = BundledModels.all.single()
        assertEquals("valorant-v13", model.id)
        assertEquals(13, model.version)
        assertEquals(384, model.inputSize)
        assertEquals(listOf("body", "ignore", "ignore", "ignore"), model.roles)
        val root = File("src/main/assets/models")
        assertEquals(setOf(model.id), root.listFiles()!!.filter { it.isDirectory }.map { it.name }.toSet())
        assertEquals(setOf("model.onnx", "model.json"), File(root, model.id).listFiles()!!.map { it.name }.toSet())
        for (entry in model.files) {
            val file = File("src/main/assets", entry.assetPath)
            assertTrue(file.isFile)
            assertEquals(entry.sizeBytes, file.length())
            val digest = MessageDigest.getInstance("SHA-256").digest(file.readBytes()).joinToString("") { "%02x".format(it) }
            assertEquals(entry.sha256, digest)
        }
        val profile = JSONObject(File(root, "${model.id}/model.json").readText())
        assertEquals(model.version, profile.getInt("version"))
        assertEquals(model.title, profile.getString("title"))
        assertEquals(model.description, profile.getString("description"))
    }

    private fun fixture(id: String, source: ModelSource, models: File): InstalledModel {
        val directory = File(models, id).apply { mkdirs() }
        val file = File(directory, "model.onnx").apply { writeText("fixture") }
        return InstalledModel(id, id, "", source, ModelFiles.Onnx(file.path), file.length(), 1)
    }

    @Test fun retiredBundledEntryIsRemovedAndActiveFallsBackToV13() {
        val models = temporary.newFolder("models")
        val catalog = ModelCatalog(models, InMemoryPreferences())
        val v13 = fixture("valorant-v13", ModelSource.BUNDLED, models)
        val v11 = fixture("robot-range-v11", ModelSource.BUNDLED, models)
        catalog.addOrUpdateModel(v13)
        catalog.addOrUpdateModel(v11)
        assertTrue(catalog.retireBundledModel(v11.id))
        assertEquals(listOf(v13.id), catalog.getInstalledModels().map { it.id })
        assertEquals(v13.id, catalog.getActiveModel()?.id)
        assertFalse(File(models, v11.id).exists())
    }

    @Test fun localAndStoreModelsAreNeverDeletedEvenIfTheyReuseRetiredIds() {
        for (source in listOf(ModelSource.LOCAL, ModelSource.STORE)) {
            val models = temporary.newFolder("models-${source.name}")
            val catalog = ModelCatalog(models, InMemoryPreferences())
            val imported = fixture("robot-range-v11", source, models)
            catalog.addOrUpdateModel(imported)
            assertFalse(catalog.retireBundledModel(imported.id, previouslyBundled = true))
            assertTrue(File(imported.files.modelPath).exists())
            assertEquals(imported.id, catalog.getActiveModel()?.id)
        }
    }

    @Test fun aMissingBundledFileDoesNotPreventRemovingItsCatalogRecord() {
        val models = temporary.newFolder("models")
        val preferences = InMemoryPreferences()
        val catalog = ModelCatalog(models, preferences)
        val old = fixture("valorant-v12", ModelSource.BUNDLED, models)
        catalog.addOrUpdateModel(old)
        File(old.files.modelPath).delete()
        assertTrue(catalog.retireBundledModel(old.id))
        assertFalse(preferences.getString("installed_models_json", "")!!.contains(old.id))
        assertNull(catalog.getActiveModel())
    }

    @Test fun unlistedFoldersNeedProofAndExternalFilesAreNotTouched() {
        val models = temporary.newFolder("models")
        val catalog = ModelCatalog(models, InMemoryPreferences())
        val orphan = fixture("robot-range-v10", ModelSource.BUNDLED, models)
        assertFalse(catalog.retireBundledModel(orphan.id))
        assertTrue(File(orphan.files.modelPath).exists())
        assertTrue(catalog.retireBundledModel(orphan.id, previouslyBundled = true))
        val external = temporary.newFile("external.onnx")
        catalog.addOrUpdateModel(InstalledModel("robot-range-v11", "old", "", ModelSource.BUNDLED,
            ModelFiles.Onnx(external.path), external.length(), 11))
        assertTrue(catalog.retireBundledModel("robot-range-v11"))
        assertTrue(external.exists())
        assertFalse(catalog.retireBundledModel("../external.onnx", previouslyBundled = true))
        assertTrue(external.exists())
    }
}