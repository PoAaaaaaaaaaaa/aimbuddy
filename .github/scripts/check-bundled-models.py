#!/usr/bin/env python3
"""Check the sole bundled model without Gradle/Android SDK: python3 .github/scripts/check-bundled-models.py."""
from pathlib import Path
import hashlib
import json
import re

ROOT = Path(__file__).resolve().parents[2]
ASSETS = ROOT / 'app/src/main/assets'
MODELS = ASSETS / 'models'
SOURCE = ROOT / 'app/src/main/java/com/aimbuddy/BundledModel.kt'


def main():
    expected_id = 'valorant-v13'
    actual_ids = {path.name for path in MODELS.iterdir()}
    if actual_ids != {expected_id}:
        raise SystemExit(f'Expected only {expected_id} in APK model assets, got {sorted(actual_ids)}')

    code = SOURCE.read_text(encoding='utf-8')
    bundled = code.split('val all: List<BundledModel> = listOf(', 1)[1].split('private val retired:', 1)[0]
    ids = re.findall(r'\bid\s*=\s*"([^"]+)"', bundled)
    if ids != [expected_id]:
        raise SystemExit(f'Expected a single V13 registry entry, got {ids}')

    entries = re.findall(
        r'BundledFile\("([^"]+)",\s*"([^"]+)",\s*(\d+)L,\s*"([a-f0-9]{64})"\)', bundled
    )
    expected_files = {f'models/{expected_id}/model.onnx', f'models/{expected_id}/model.json'}
    if {entry[0] for entry in entries} != expected_files or len(entries) != 2:
        raise SystemExit('Registry must contain exactly the V13 ONNX and profile')
    actual_files = {str(path.relative_to(ASSETS)) for path in MODELS.rglob('*') if path.is_file()}
    if actual_files != expected_files:
        raise SystemExit(f'Unexpected model files in assets: {sorted(actual_files ^ expected_files)}')
    for asset, filename, size, digest in entries:
        path = ASSETS / asset
        if path.name != filename or path.stat().st_size != int(size):
            raise SystemExit(f'File size/name mismatch: {asset}')
        actual = hashlib.sha256(path.read_bytes()).hexdigest()
        if actual != digest:
            raise SystemExit(f'SHA-256 mismatch: {asset}: {actual}')
        print(f'OK {asset}: {size} bytes {digest}')

    profile = json.loads((MODELS / expected_id / 'model.json').read_text(encoding='utf-8'))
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
    if profile['version'] != 13 or profile['inputSize'] != 384:
        raise SystemExit('Unexpected V13 profile')
    print('PASS: only Valorant V13 is bundled; metadata, sizes and SHA-256 match.')


if __name__ == '__main__':
    main()
