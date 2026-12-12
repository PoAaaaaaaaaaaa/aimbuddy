#!/usr/bin/env python3
"""Check the bundled model against its registry entry, without Gradle or the Android SDK.

    python3 .github/scripts/check-bundled-models.py

The app releases a bundled model into `files/models/<id>/` and verifies it against the sizes and SHA-256s in
`BundledModel.kt`; a mismatch there makes the release fail on the phone, silently. This catches the same class of
mistake on the runner, where it is one line instead of a bug report.

The id is read out of the registry rather than written here: the model is bumped often (V10, V11, V12, V13, V14 …)
and a hard-coded name turns every bump into a broken build for a reason that has nothing to do with the model.
"""
from pathlib import Path
import hashlib
import json
import re

ROOT = Path(__file__).resolve().parents[2]
ASSETS = ROOT / 'app/src/main/assets'
MODELS = ASSETS / 'models'
SOURCE = ROOT / 'app/src/main/java/com/aimbuddy/BundledModel.kt'


def main():
    code = SOURCE.read_text(encoding='utf-8')
    # Only the `all` list: `retired` names models that are gone on purpose.
    bundled = code.split('val all: List<BundledModel> = listOf(', 1)[1].split('private val retired:', 1)[0]

    ids = re.findall(r'\bid\s*=\s*"([^"]+)"', bundled)
    if len(ids) != 1:
        raise SystemExit(f'Expected exactly one bundled model in the registry, got {ids}')
    model_id = ids[0]

    # The assets folder must hold that model and nothing else: a leftover folder is 19 MB shipped for nothing.
    actual_ids = {path.name for path in MODELS.iterdir() if path.is_dir()}
    if actual_ids != {model_id}:
        raise SystemExit(f'Expected only {model_id} under assets/models, got {sorted(actual_ids)}')

    entries = re.findall(
        r'BundledFile\("([^"]+)",\s*"([^"]+)",\s*(\d+)L,\s*"([a-f0-9]{64})"\)', bundled
    )
    expected_files = {f'models/{model_id}/model.onnx', f'models/{model_id}/model.json'}
    if {entry[0] for entry in entries} != expected_files or len(entries) != 2:
        raise SystemExit(f'Registry must name exactly {sorted(expected_files)}, got {[e[0] for e in entries]}')

    actual_files = {str(path.relative_to(ASSETS)) for path in MODELS.rglob('*') if path.is_file()}
    if actual_files != expected_files:
        raise SystemExit(f'Unexpected files under assets/models: {sorted(actual_files ^ expected_files)}')

    for asset, filename, size, digest in entries:
        path = ASSETS / asset
        if path.name != filename:
            raise SystemExit(f'Registry calls {asset} "{filename}"')
        if path.stat().st_size != int(size):
            raise SystemExit(f'Size mismatch: {asset} is {path.stat().st_size}, registry says {size}')
        actual = hashlib.sha256(path.read_bytes()).hexdigest()
        if actual != digest:
            raise SystemExit(f'SHA-256 mismatch: {asset}: {actual}')
        print(f'OK {asset}: {size} bytes {digest}')

    # The two descriptions must agree, or the phone shows one thing and the model card another.
    profile = json.loads((MODELS / model_id / 'model.json').read_text(encoding='utf-8'))
    for key in ('title', 'description', 'author'):
        match = re.search(rf'\b{key}\s*=\s*("(?:[^"\\]|\\.)*")', bundled)
        if not match or json.loads(match.group(1)) != profile[key]:
            raise SystemExit(f'Registry/profile mismatch: {key}')
    for key in ('version', 'inputSize'):
        match = re.search(rf'\b{key}\s*=\s*(\d+)', bundled)
        if not match or int(match.group(1)) != profile[key]:
            raise SystemExit(f'Registry/profile mismatch: {key}')
    roles = re.search(r'roles\s*=\s*listOf\(([^)]*)\)', bundled)
    if not roles or re.findall(r'"([^"]+)"', roles.group(1)) != profile['roles']:
        raise SystemExit('Registry/profile mismatch: class roles')

    # The two numbers the detector cannot work out for itself.
    if profile['inputSize'] not in (256, 320, 384, 416, 512, 640):
        raise SystemExit(f'Unexpected input size: {profile["inputSize"]}')
    if not 0 < profile['version'] < 1000:
        raise SystemExit(f'Unexpected model version: {profile["version"]}')

    print(f'PASS: only {model_id} is bundled; metadata, sizes and SHA-256 match.')


if __name__ == '__main__':
    main()
