"""
RiiStore Admin Console
Interactive terminal window to view, add, remove, and sync .riimeta/.wiimeta apps.

Commands:
  /list                       List all apps currently on RiiStore
  /add <name>.riimeta         Pull from GitHub (origin/main), validate, download & cache zip/icon
  /remove <name>.riimeta      Remove manifest + cached files from RiiStore and rebuild catalog.json
  /sync                       git pull --ff-only origin main and refresh catalog.json
  /refresh                    Re-check version="auto" apps now
  /help                       Show commands
  /quit                       Exit console
"""

import json
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from bot import updater  # noqa: E402


def normalize_meta_name(raw: str) -> str:
    name = raw.strip().strip('"').strip("'")
    if "/" in name or "\\" in name:
        name = Path(name).name
    if not name.lower().endswith((".riimeta", ".wiimeta")):
        name = f"{name}.riimeta"
    return name


def rebuild_catalog() -> list[dict]:
    entries = []
    for p in updater.list_manifests():
        try:
            entries.append(json.loads(p.read_text(encoding="utf-8")))
        except Exception as exc:
            print(f"  [warn] could not read {p.name}: {exc}")
    updater.CATALOG_PATH.write_text(
        json.dumps(updater.build_catalog(entries), indent=2) + "\n",
        encoding="utf-8",
    )
    return entries


def show_apps():
    apps = updater.list_manifests()
    print("\n=== Apps on RiiStore ===")
    if not apps:
        print("  (none)")
        return
    for p in apps:
        try:
            meta = json.loads(p.read_text(encoding="utf-8"))
            app_id = meta.get("id", p.stem)
            name = meta.get("name", app_id)
            ver = meta.get("resolved_version") or meta.get("version") or "?"
            cat = meta.get("category", "other")
            cached = (updater.CACHE_DIR / f"{app_id}.zip").exists()
            badge = "cached" if cached else "not cached"
            print(f"  - {p.name:<24} {name:<18} {ver:<10} [{cat}] ({badge})")
        except Exception as exc:
            print(f"  - {p.name:<24} ERROR: {exc}")
    print(f"Total: {len(apps)} app(s)\n")


def cmd_sync():
    print("[sync] Pulling latest changes from origin/main...")
    res = subprocess.run(
        ["git", "pull", "--ff-only", "origin", "main"],
        cwd=str(ROOT), capture_output=True, text=True
    )
    out = (res.stdout or "").strip() or (res.stderr or "").strip()
    if out:
        print(f"  {out}")
    rebuild_catalog()
    show_apps()


def cmd_add(arg: str):
    if not arg.strip():
        print("Usage: /add <name>.riimeta")
        return
    filename = normalize_meta_name(arg)
    target = updater.APPS_DIR / filename

    # Pull latest from GitHub first if the file isn't local yet
    if not target.exists():
        print(f"[add] Fetching apps/{filename} from GitHub...")
        subprocess.run(
            ["git", "fetch", "origin", "main"],
            cwd=str(ROOT), capture_output=True, text=True
        )
        show = subprocess.run(
            ["git", "show", f"origin/main:apps/{filename}"],
            cwd=str(ROOT), capture_output=True, text=True
        )
        if show.returncode == 0 and show.stdout.strip():
            updater.APPS_DIR.mkdir(parents=True, exist_ok=True)
            target.write_text(show.stdout, encoding="utf-8")
            print(f"[add] Pulled apps/{filename} from origin/main.")
        else:
            print(f"[add] Could not find apps/{filename} locally or on origin/main.")
            print("      Make sure the PR is merged or place the file in apps/ first.")
            return

    print(f"[add] Validating and downloading {filename}...")
    meta, changed, errs = updater.process_manifest(
        target, download=True, update_auto=True, save_cache=True
    )
    if errs:
        print("[add] ERRORS:")
        for e in errs:
            print(f"  - {e}")
        return

    rebuild_catalog()
    ver = meta.get("resolved_version") or meta.get("version")
    print(f"[add] Added {meta.get('name', meta.get('id'))} ({ver}) and cached zip!")
    show_apps()


def cmd_remove(arg: str):
    if not arg.strip():
        print("Usage: /remove <name>.riimeta")
        return
    filename = normalize_meta_name(arg)
    target = updater.APPS_DIR / filename
    app_id = Path(filename).stem.lower()

    if not target.exists():
        print(f"[remove] Not found: apps/{filename}")
        return

    try:
        meta = json.loads(target.read_text(encoding="utf-8"))
        app_id = str(meta.get("id", app_id)).lower()
    except Exception:
        pass

    target.unlink(missing_ok=True)
    for ext in (".zip", ".png", "_icon2.png"):
        f = updater.CACHE_DIR / f"{app_id}{ext}"
        if f.exists():
            f.unlink(missing_ok=True)

    rebuild_catalog()
    print(f"[remove] Removed apps/{filename} and cached files for '{app_id}'.")
    show_apps()


def main():
    print("=" * 56)
    print("  RiiStore Admin Console")
    print("  Commands: /list  /add <name>.riimeta  /remove <name>.riimeta")
    print("            /sync  /refresh  /help  /quit")
    print("=" * 56)
    show_apps()

    while True:
        try:
            line = input("riistore> ").strip()
        except (EOFError, KeyboardInterrupt):
            print("\nExiting RiiStore console.")
            break
        if not line:
            continue

        parts = line.split(None, 1)
        cmd = parts[0].lower()
        arg = parts[1] if len(parts) > 1 else ""

        if cmd in ("/quit", "quit", "/exit", "exit"):
            break
        elif cmd in ("/help", "help"):
            print("  /list                     Show all apps on RiiStore")
            print("  /add <name>.riimeta       Pull from GitHub, validate & cache")
            print("  /remove <name>.riimeta    Remove app manifest & cache")
            print("  /sync                     git pull origin/main & rebuild catalog")
            print("  /refresh                  Check version='auto' updates now")
            print("  /quit                     Exit console")
        elif cmd in ("/list", "list", "/ls"):
            show_apps()
        elif cmd in ("/add", "add"):
            cmd_add(arg)
        elif cmd in ("/remove", "remove", "/rm", "/del"):
            cmd_remove(arg)
        elif cmd in ("/sync", "sync"):
            cmd_sync()
        elif cmd in ("/refresh", "refresh"):
            updater.run_once(download=True, update_auto=True, save_cache=True, write_catalog=True)
            show_apps()
        else:
            print(f"Unknown command: {cmd} (type /help)")


if __name__ == "__main__":
    main()
