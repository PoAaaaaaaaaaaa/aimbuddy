# Built-in model: Valorant V13 only

The APK bundles exactly one model: **Valorant V13 (yolo26s 12k)**.

```text
app/src/main/assets/models/
└── valorant-v13/
    ├── model.onnx   19,089,527 bytes
    └── model.json          490 bytes
```

- Registry: `app/src/main/java/com/aimbuddy/BundledModel.kt`, `BundledModels.all`.
- Format: ONNX, input 384×384, four classes retained in the model.
- Roles: `body, ignore, ignore, ignore`; only class 0 is outlined/tracked.
- Version: 13. The model card describes 12,000 auto-labelled training images and W16A16 quantization.
- ONNX SHA-256: `b7c1945effadefb3ae32c563b1647acfa0264cdec09d6b1702ad9228429ad247`.
- Profile SHA-256: `f43362edc4fc56422176a20ef7f3da74d1379fd5d106b96a0e81a689090af0e7`.

The weights and profile were preserved byte-for-byte during this packaging change. Registering V13 is important:
placing a model under assets without adding it to `BundledModels.all` does not install it into the app's catalog.

## Installation and upgrade

`BundledModels.ensureInstalled()` runs when refreshing the model list and when starting the service. It verifies
and copies the bundled files into `files/models/valorant-v13/`, registers `ModelSource.BUNDLED`, and uses it when
there is no other valid active model. The existing decline/accept behavior remains: a bundled model removed by
the user is not silently reinstalled.

V10, V11 and V12 files were moved out of the APK assets into the external project's rollback directory
`../.models-v13-20261207/retired-assets/`. This removes **41,386,061 uncompressed bytes** from the model asset set;
actual APK size savings depend on compression.

The retirement list includes old Robot Range IDs and `valorant-v12`. Upgrade cleanup removes only catalog entries
marked `ModelSource.BUNDLED` and app-owned `models/<id>` folders. It does not remove a `LOCAL` or `STORE` model just
because its ID matches. An unlisted folder is cleaned only with an earlier `installed_version_<id>` marker.
External file paths are not deleted by this migration.

Downloaded/imported models and the remote `model/` catalog remain available. “Only V13 bundled” is not a ban on
users installing other models themselves. Runtime provider libraries (ORT/QNN/NCNN/LiteRT) are unchanged.

## Checks

```sh
python3 .github/scripts/check-bundled-models.py
```

This checks the complete model asset list, the single registry entry, profile values, file sizes and SHA-256.

`BundledV13Test.kt` adds JVM coverage for registration/asset hashes, retirement, active fallback, missing files,
LOCAL/STORE protection and external paths. Those JVM tests require the project's Gradle/Android environment;
they were added but not run on this device.

The historical NCNN INT8 graph regression now uses
`app/src/test/native/fixtures/robot-range-v10.param` (23,609 bytes, **no weights**). This is test data, not an APK
asset. The three existing INT8-format tests passed after moving the fixture.

A standalone native run of V13 on one real 384×384 ROI succeeded. The existing runtime reported `NPU (QNN)`,
median runtime inference about 2.38 ms, and passed 20 two-slot output-isolation checks. This is a smoke test,
not an accuracy evaluation or a per-operator NPU-placement proof.

## Replacing the built-in model next time

1. Put the intended model/profile in `app/src/main/assets/models/<id>/` and remove retired asset directories.
2. Update `BundledModels.all` with exact IDs, metadata, version, sizes and hashes.
3. Update retired IDs and migration tests, preserving LOCAL/STORE entries.
4. Update and run `check-bundled-models.py`, then run JVM and native tests and build an APK.

This change updates source and packaged resources. An already-installed APK does not change until a new build is
installed; its bundled-copy cleanup runs on the next model-list refresh/start after the upgrade.
