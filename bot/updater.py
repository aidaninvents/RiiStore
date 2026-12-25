"""
RiiStore Bot & Validator
- Validates .riimeta and .wiimeta JSON manifests under apps/
- Downloads the referenced zip (GitHub Latest Release for version="auto", or direct link)
- Verifies SHA-256 (or computes/updates it when version="auto")
- Checks that the zip contains apps/<folder>/boot.dol and meta.xml
- Builds catalog.json
- Supports --watch (default 60s) for live 1-minute auto-update polling
"""

import argparse
import hashlib
import io
import json
import os
import re
import subprocess
import sys
import time
import zipfile
from datetime import datetime, timezone
from pathlib import Path

import requests

ROOT = Path(__file__).resolve().parent.parent
APPS_DIR = ROOT / "apps"
CACHE_DIR = ROOT / "cache"
CATALOG_PATH = ROOT / "catalog.json"

REQUIRED_FIELDS = ("id", "name", "version", "link", "desc")
ALLOWED_EXTS = (".riimeta", ".wiimeta")
VALID_ID_RE = re.compile(r"^[a-z0-9][a-z0-9_-]{1,40}$")
GH_REPO_RE = re.compile(r"^https?://github\.com/([^/]+)/([^/#?]+?)(?:\.git)?/?$")

def _get_github_token() -> str:
    tok = (os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN") or "").strip()
    if tok:
        return tok
    try:
        res = subprocess.run(
            ["gh", "auth", "token"],
            capture_output=True, text=True, timeout=5
        )
        if res.returncode == 0 and res.stdout.strip():
            return res.stdout.strip()
    except Exception:
        pass
    return ""


SESSION = requests.Session()
SESSION.headers.update({
    "User-Agent": "RiiStore-Bot/1.0 (+https://github.com/aidaninvents/RiiStore)",
    "Accept": "application/vnd.github+json",
})
_gh_token = _get_github_token()
if _gh_token:
    SESSION.headers["Authorization"] = f"Bearer {_gh_token}"


def now_iso() -> str:
    return datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


def list_manifests() -> list[Path]:
    if not APPS_DIR.exists():
        return []
    files = []
    for p in sorted(APPS_DIR.iterdir()):
        if p.is_file() and p.suffix.lower() in ALLOWED_EXTS:
            files.append(p)
    return files


def validate_schema(meta: dict, path: Path) -> list[str]:
    errors = []
    for field in REQUIRED_FIELDS:
        val = meta.get(field)
        if not isinstance(val, str) or not val.strip():
            errors.append(f"{path.name}: missing or empty required field '{field}'")

    app_id = str(meta.get("id", ""))
    if app_id and not VALID_ID_RE.match(app_id):
        errors.append(f"{path.name}: invalid id '{app_id}' (use lowercase letters, numbers, -, _)")

    if app_id and path.stem.lower() != app_id.lower():
        errors.append(f"{path.name}: filename stem '{path.stem}' must match id '{app_id}'")

    link = str(meta.get("link", ""))
    if link and not link.startswith(("https://", "http://")):
        errors.append(f"{path.name}: link must start with http:// or https://")

    return errors


def _resolve_github_latest_web(owner: str, repo: str, asset_name: str | None) -> tuple[str, str, str | None]:
    """Fallback when api.github.com hits 403/429 rate limits (no API quota used)."""
    latest_url = f"https://github.com/{owner}/{repo}/releases/latest"
    r = requests.get(
        latest_url,
        headers={"User-Agent": "RiiStore-Bot/1.0"},
        allow_redirects=False,
        timeout=20,
    )
    loc = r.headers.get("Location", "")
    m = re.search(r"/releases/tag/([^/?#]+)", loc)
    if not m:
        raise RuntimeError(f"Could not determine latest tag from {latest_url} (HTTP {r.status_code})")
    tag = m.group(1)

    expanded_url = f"https://github.com/{owner}/{repo}/releases/expanded_assets/{tag}"
    er = requests.get(
        expanded_url,
        headers={"User-Agent": "RiiStore-Bot/1.0"},
        timeout=20,
    )
    er.raise_for_status()
    hrefs = re.findall(r'href="(/[^"]+/releases/download/[^"]+\.zip)"', er.text, flags=re.IGNORECASE)
    if not hrefs:
        raise RuntimeError(f"No .zip assets found on {expanded_url}")

    chosen = None
    if asset_name:
        for h in hrefs:
            if h.lower().endswith("/" + asset_name.lower()):
                chosen = h
                break
    if chosen is None:
        chosen = hrefs[0]

    return tag, "https://github.com" + chosen, None


def resolve_github_latest(repo_url: str, asset_name: str | None) -> tuple[str, str, str | None]:
    """Return (tag_name, download_url, api_sha256_or_none)."""
    m = GH_REPO_RE.match(repo_url.strip())
    if not m:
        raise ValueError(f"Not a GitHub repo URL: {repo_url}")
    owner, repo = m.group(1), m.group(2)
    api_url = f"https://api.github.com/repos/{owner}/{repo}/releases/latest"
    resp = SESSION.get(api_url, timeout=20)
    if resp.status_code in (401, 403, 429):
        if resp.status_code == 401:
            SESSION.headers.pop("Authorization", None)
        return _resolve_github_latest_web(owner, repo, asset_name)
    resp.raise_for_status()
    data = resp.json()
    tag = str(data.get("tag_name") or "").strip()
    assets = data.get("assets") or []

    chosen = None
    if asset_name:
        for a in assets:
            if a.get("name", "").lower() == asset_name.lower():
                chosen = a
                break
    if chosen is None:
        for a in assets:
            if a.get("name", "").lower().endswith(".zip"):
                chosen = a
                break

    if chosen is None:
        raise RuntimeError(f"No matching .zip asset found in {owner}/{repo} release {tag}")

    digest = chosen.get("digest") or ""
    api_sha = digest.split("sha256:", 1)[1].lower() if digest.startswith("sha256:") else None
    return tag, chosen["browser_download_url"], api_sha


def verify_zip_bytes(raw: bytes, app_id: str) -> tuple[str, list[str]]:
    """Verify zip structure and return (sha256_hex, errors)."""
    sha = hashlib.sha256(raw).hexdigest()
    errors = []
    try:
        with zipfile.ZipFile(io.BytesIO(raw), "r") as zf:
            names = [n.replace("\\", "/").lower() for n in zf.namelist()]
            has_dol = any(n.endswith("/boot.dol") or n == "boot.dol" for n in names)
            has_meta = any(n.endswith("/meta.xml") or n == "meta.xml" for n in names)
            if not has_dol:
                errors.append(f"{app_id}: zip is missing boot.dol")
            if not has_meta:
                errors.append(f"{app_id}: zip is missing meta.xml")
    except zipfile.BadZipFile:
        errors.append(f"{app_id}: downloaded file is not a valid zip archive")
    return sha, errors


def normalize_sha256(val: str) -> str:
    s = (val or "").strip().lower()
    if s.startswith("sha256:"):
        s = s.split("sha256:", 1)[1].strip()
    return s


def download_and_verify(url: str, app_id: str, expected_sha: str = "", save_cache: bool = False) -> tuple[str, int, list[str]]:
    resp = SESSION.get(url, timeout=60, stream=False)
    resp.raise_for_status()
    raw = resp.content
    sha, errors = verify_zip_bytes(raw, app_id)
    exp = normalize_sha256(expected_sha)
    if exp and sha.lower() != exp:
        errors.append(f"{app_id}: SHA-256 mismatch (expected {exp}, got {sha})")
    if save_cache and not errors:
        CACHE_DIR.mkdir(parents=True, exist_ok=True)
        (CACHE_DIR / f"{app_id}.zip").write_bytes(raw)
    return sha, len(raw), errors


def process_manifest(path: Path, download: bool = True, update_auto: bool = False, save_cache: bool = False) -> tuple[dict, bool, list[str]]:
    errors = []
    changed = False
    meta = json.loads(path.read_text(encoding="utf-8"))
    errors.extend(validate_schema(meta, path))
    if errors:
        return meta, False, errors

    app_id = meta["id"]
    version = str(meta["version"]).strip()
    link = str(meta["link"]).strip()
    asset_file = meta.get("file")

    target_url = meta.get("download_url") or link
    resolved_ver = meta.get("resolved_version") or version

    if GH_REPO_RE.match(link):
        if version.lower() == "auto" or not target_url.lower().endswith(".zip"):
            try:
                tag, dl_url, api_sha = resolve_github_latest(link, asset_file)
                is_new = (tag != meta.get("resolved_version")) or (dl_url != meta.get("download_url"))
                target_url = dl_url
                resolved_ver = tag

                if update_auto and is_new:
                    sha, size, dl_errs = download_and_verify(dl_url, app_id, expected_sha="", save_cache=save_cache)
                    if dl_errs:
                        errors.extend(dl_errs)
                    else:
                        meta["resolved_version"] = tag
                        meta["download_url"] = dl_url
                        meta["sha256"] = sha
                        meta["size_bytes"] = size
                        meta["last_checked"] = now_iso()
                        changed = True
                        print(f"[bot] UPDATED {app_id} -> {tag} ({sha[:12]}...)")
                elif download and not update_auto:
                    expected = meta.get("sha256", "") if version.lower() != "auto" else (api_sha or "")
                    sha, size, dl_errs = download_and_verify(dl_url, app_id, expected_sha=expected, save_cache=save_cache)
                    errors.extend(dl_errs)
                    meta["resolved_version"] = tag
                    meta["download_url"] = dl_url
                    meta["sha256"] = sha
                    meta["size_bytes"] = size
            except Exception as exc:
                errors.append(f"{path.name}: failed to resolve GitHub release: {exc}")
    elif download:
        try:
            expected = meta.get("sha256", "")
            sha, size, dl_errs = download_and_verify(target_url, app_id, expected_sha=expected, save_cache=save_cache)
            errors.extend(dl_errs)
            if update_auto and not expected:
                meta["sha256"] = sha
                meta["size_bytes"] = size
                changed = True
        except Exception as exc:
            errors.append(f"{path.name}: download failed ({target_url}): {exc}")

    if update_auto and changed:
        path.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")

    return meta, changed, errors


def build_catalog(entries: list[dict]) -> dict:
    return {
        "store": "RiiStore",
        "updated_at": now_iso(),
        "count": len(entries),
        "apps": entries,
    }


def run_once(download: bool = True, update_auto: bool = False, save_cache: bool = False, write_catalog: bool = True) -> int:
    manifests = list_manifests()
    if not manifests:
        print("[bot] No .riimeta or .wiimeta files found in apps/")
        return 0

    all_errors = []
    entries = []
    any_changed = False

    for path in manifests:
        meta, changed, errs = process_manifest(path, download=download, update_auto=update_auto, save_cache=save_cache)
        if changed:
            any_changed = True
        if errs:
            all_errors.extend(errs)
            for e in errs:
                print(f"[bot] ERROR: {e}", file=sys.stderr)
        else:
            print(f"[bot] OK: {meta['id']} ({meta.get('resolved_version', meta['version'])})")
        entries.append(meta)

    if write_catalog and (any_changed or not CATALOG_PATH.exists()):
        CATALOG_PATH.write_text(json.dumps(build_catalog(entries), indent=2) + "\n", encoding="utf-8")
        print(f"[bot] Wrote {CATALOG_PATH.name} ({len(entries)} apps)")

    return 1 if all_errors else 0


def main():
    parser = argparse.ArgumentParser(description="RiiStore manifest validator and auto-update bot")
    parser.add_argument("--validate-only", action="store_true", help="Validate PR manifests and download to verify")
    parser.add_argument("--update-auto", action="store_true", help="Check version='auto' apps and update manifests + catalog.json")
    parser.add_argument("--save-cache", action="store_true", help="Save verified zips to cache/<id>.zip")
    parser.add_argument("--no-download", action="store_true", help="Skip downloading archives")
    parser.add_argument("--watch", action="store_true", help="Poll continuously in the background")
    parser.add_argument("--interval", type=int, default=60, help="Poll interval in seconds for --watch (default: 60)")
    args = parser.parse_args()

    if args.watch:
        print(f"[bot] Watching apps/ every {args.interval}s for updates...")
        while True:
            try:
                run_once(download=not args.no_download, update_auto=True, save_cache=args.save_cache, write_catalog=True)
            except Exception as exc:
                print(f"[bot] Loop error: {exc}", file=sys.stderr)
            time.sleep(max(15, args.interval))
    else:
        code = run_once(
            download=not args.no_download,
            update_auto=args.update_auto,
            save_cache=args.save_cache,
            write_catalog=not args.validate_only,
        )
        sys.exit(code)


if __name__ == "__main__":
    main()
