"""Restore the game-derived release assets (LYT_MAINFRAME.SGO, ONLINEHUDTEXTURE.RAB) for automated CI releases.

The release workflow runs on GitHub-hosted runners without an installed copy of EARTH DEFENSE FORCE 6.
Instead of checking game-derived assets into the public repository, it downloads a SHA-256-pinned private ZIP
from https://edf6.fushi.moe/api/ci/coop-assets/<sha256>.zip using EDF6COOP_ASSETS_TOKEN and verifies every byte
against multislot/assets-manifest.json before placing the files under multislot/assets/.

Usage:
  python -B multislot/tools/fetch_ci_assets.py                # restore into multislot/assets/
  python -B multislot/tools/fetch_ci_assets.py --pack OUT     # pack local multislot/assets/ into OUT/<sha256>.zip
                                                              # and update multislot/assets-manifest.json
"""
from __future__ import annotations

import argparse
import hashlib
from http.client import HTTPException
import io
import json
import os
from pathlib import Path
import re
import sys
import time
import urllib.error
import urllib.request
import zipfile

MULTISLOT = Path(__file__).resolve().parents[1]
MANIFEST = MULTISLOT / 'assets-manifest.json'
ASSETS_DIR = MULTISLOT / 'assets'
URL_RE = re.compile(r'^https://edf6\.fushi\.moe/api/ci/coop-assets/([0-9a-f]{64})\.zip$')
HASH_RE = re.compile(r'^[0-9a-f]{64}$')
EXPECTED_FILES = ('LYT_MAINFRAME.SGO', 'ONLINEHUDTEXTURE.RAB')


class _NoRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        return None


def _download(url: str, token: str, size_bytes: int, sha256: str) -> bytes:
    m = URL_RE.fullmatch(url)
    if not m or m.group(1) != sha256:
        raise ValueError(f'unexpected asset URL {url!r}')
    req = urllib.request.Request(url, headers={
        'User-Agent': 'EDF6Coop-release-CI',
        'Accept-Encoding': 'identity',
    })
    req.add_unredirected_header('Authorization', 'Bearer ' + token)
    opener = urllib.request.build_opener(_NoRedirect())
    for attempt in range(3):
        try:
            with opener.open(req, timeout=60) as resp:
                if resp.geturl() != req.full_url:
                    raise ValueError('unexpected redirect while downloading assets')
                data = resp.read(size_bytes + 1)
            if len(data) != size_bytes:
                raise ValueError(f'asset zip size mismatch: got {len(data)}, expected {size_bytes}')
            got = hashlib.sha256(data).hexdigest()
            if got != sha256:
                raise ValueError(f'asset zip SHA-256 mismatch: got {got}, expected {sha256}')
            return data
        except urllib.error.HTTPError as exc:
            exc.close()
            if exc.code not in (408, 429, 500, 502, 503, 504) or attempt == 2:
                raise
        except (OSError, HTTPException):
            if attempt == 2:
                raise
        time.sleep(2 ** attempt)
    raise AssertionError('unreachable')


def _extract_verified(zip_bytes: bytes, manifest: dict, dest: Path) -> None:
    entries = manifest.get('files')
    if not isinstance(entries, list) or [e.get('name') for e in entries] != list(EXPECTED_FILES):
        raise ValueError('manifest file list does not match expected asset names')
    dest.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(io.BytesIO(zip_bytes), 'r') as zf:
        names = sorted(zf.namelist())
        if names != sorted(EXPECTED_FILES):
            raise ValueError(f'unexpected zip members: {names!r}')
        for entry in entries:
            name = entry['name']
            exp_size = int(entry['size_bytes'])
            exp_sha = str(entry['sha256']).lower()
            if not HASH_RE.fullmatch(exp_sha) or exp_size <= 0:
                raise ValueError(f'invalid manifest entry for {name}')
            raw = zf.read(name)
            if len(raw) != exp_size:
                raise ValueError(f'{name}: size {len(raw)} != {exp_size}')
            got = hashlib.sha256(raw).hexdigest()
            if got != exp_sha:
                raise ValueError(f'{name}: SHA-256 {got} != {exp_sha}')
            target = dest / name
            tmp = target.with_suffix(target.suffix + '.tmp')
            tmp.write_bytes(raw)
            tmp.replace(target)
            print(f'restored {target} ({len(raw)} bytes, sha256 {got})')


def restore(manifest_path: Path, dest: Path, *, zip_path: Path | None = None) -> None:
    manifest = json.loads(manifest_path.read_text(encoding='utf-8'))
    if manifest.get('schema') != 1:
        raise ValueError(f'unsupported manifest schema: {manifest.get("schema")!r}')
    sha = str(manifest['sha256']).lower()
    size = int(manifest['size_bytes'])
    if not HASH_RE.fullmatch(sha) or size <= 0:
        raise ValueError('invalid manifest sha256 or size_bytes')
    if zip_path is not None:
        raw = zip_path.read_bytes()
        if len(raw) != size or hashlib.sha256(raw).hexdigest() != sha:
            raise ValueError('local asset zip does not match manifest')
    else:
        token = os.environ.get('EDF6COOP_ASSETS_TOKEN', '').strip()
        if not token:
            raise ValueError('EDF6COOP_ASSETS_TOKEN is required to fetch CI release assets')
        raw = _download(str(manifest['url']), token, size, sha)
    _extract_verified(raw, manifest, dest)


def pack(assets_dir: Path, out_dir: Path, manifest_path: Path) -> Path:
    out_dir.mkdir(parents=True, exist_ok=True)
    buf = io.BytesIO()
    files = []
    with zipfile.ZipFile(buf, 'w', zipfile.ZIP_STORED) as zf:
        for name in EXPECTED_FILES:
            src = assets_dir / name
            if not src.is_file():
                raise FileNotFoundError(f'missing {src}; run make_menu_label.py and make_hud_colours.py first')
            raw = src.read_bytes()
            info = zipfile.ZipInfo(name, (1980, 1, 1, 0, 0, 0))
            info.create_system = 0
            info.external_attr = 0
            info.file_size = len(raw)
            zf.writestr(info, raw)
            files.append({
                'name': name,
                'size_bytes': len(raw),
                'sha256': hashlib.sha256(raw).hexdigest(),
            })
    zip_bytes = buf.getvalue()
    zip_sha = hashlib.sha256(zip_bytes).hexdigest()
    dest = out_dir / f'{zip_sha}.zip'
    dest.write_bytes(zip_bytes)
    manifest = {
        'schema': 1,
        'url': f'https://edf6.fushi.moe/api/ci/coop-assets/{zip_sha}.zip',
        'sha256': zip_sha,
        'size_bytes': len(zip_bytes),
        'files': files,
    }
    manifest_path.write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    print(f'packed {dest} ({len(zip_bytes)} bytes) and updated {manifest_path}')
    return dest


def main(argv: list[str]) -> int:
    ap = argparse.ArgumentParser(description='Fetch or pack EDF6Coop CI release assets.')
    ap.add_argument('--manifest', type=Path, default=MANIFEST)
    ap.add_argument('--dest', type=Path, default=ASSETS_DIR)
    ap.add_argument('--zip', type=Path, default=None, help='Restore from a local zip instead of downloading')
    ap.add_argument('--pack', type=Path, default=None, help='Pack local multislot/assets into this directory')
    args = ap.parse_args(argv)
    if args.pack is not None:
        pack(args.dest, args.pack, args.manifest)
    else:
        restore(args.manifest, args.dest, zip_path=args.zip)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
