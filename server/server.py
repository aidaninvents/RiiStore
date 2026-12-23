"""
RiiStore Server (Flask)
Serves the RiiStore web storefront, REST API, and background 60-second auto-update bot.

Default port: 8095 (separate from WiiTube 8080 and WiiBrowser27 8090).
"""

import json
import os
import sys
import threading
import time
from datetime import datetime, timezone
from pathlib import Path

from flask import Flask, Response, jsonify, redirect, request, send_file

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))

from bot import updater  # noqa: E402

PORT = int(os.environ.get("PORT", "8095"))
POLL_INTERVAL = int(os.environ.get("POLL_INTERVAL_SEC", "60"))
ENABLE_BOT = os.environ.get("ENABLE_BOT", "1") == "1"

app = Flask(__name__)

bot_state = {
    "enabled": ENABLE_BOT,
    "interval_sec": POLL_INTERVAL,
    "last_check": None,
    "last_status": "starting",
}


def load_apps() -> list[dict]:
    apps = []
    for path in updater.list_manifests():
        try:
            meta = json.loads(path.read_text(encoding="utf-8"))
            meta["_meta_file"] = path.name
            apps.append(meta)
        except Exception:
            continue
    return apps


def git_sync_if_clean():
    """Safely fast-forward local repo every cycle so merged/reverted PRs sync automatically."""
    import subprocess
    try:
        st = subprocess.run(
            ["git", "status", "--porcelain"],
            cwd=str(ROOT), capture_output=True, text=True, timeout=10
        )
        if st.returncode == 0 and not st.stdout.strip():
            subprocess.run(
                ["git", "pull", "--ff-only", "origin", "main"],
                cwd=str(ROOT), capture_output=True, text=True, timeout=20
            )
    except Exception:
        pass


def bot_loop():
    while True:
        try:
            git_sync_if_clean()
            code = updater.run_once(download=True, update_auto=True, save_cache=True, write_catalog=True)
            bot_state["last_status"] = "ok" if code == 0 else "errors"
        except Exception as exc:
            bot_state["last_status"] = f"error: {exc}"
        bot_state["last_check"] = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
        time.sleep(max(30, POLL_INTERVAL))


@app.route("/health")
def health():
    return jsonify({"ok": True, "store": "RiiStore", "bot": bot_state})


@app.route("/api/status")
def api_status():
    apps = load_apps()
    return jsonify({
        "store": "RiiStore",
        "app_count": len(apps),
        "bot": bot_state,
    })


@app.route("/api/apps")
def api_apps():
    apps = load_apps()
    cat = request.args.get("category", "").strip().lower()
    if cat:
        apps = [a for a in apps if str(a.get("category", "")).lower() == cat]
    return jsonify({
        "store": "RiiStore",
        "count": len(apps),
        "updated_at": bot_state["last_check"],
        "apps": apps,
    })


@app.route("/api/apps/<app_id>")
def api_app(app_id: str):
    for a in load_apps():
        if str(a.get("id", "")).lower() == app_id.lower():
            return jsonify(a)
    return jsonify({"error": "App not found"}), 404


@app.route("/api/download/<app_id>")
def api_download(app_id: str):
    safe_id = app_id.lower().strip()
    cached = updater.CACHE_DIR / f"{safe_id}.zip"
    if cached.exists():
        return send_file(cached, as_attachment=True, download_name=f"{safe_id}.zip")
    for a in load_apps():
        if str(a.get("id", "")).lower() == safe_id:
            dl = a.get("download_url") or a.get("link")
            if dl:
                # Download & cache on-demand so Wii clients always get HTTP 200 (no HTTPS 302 redirect)
                try:
                    _, _, errs = updater.download_and_verify(dl, safe_id, expected_sha="", save_cache=True)
                    if not errs and cached.exists():
                        return send_file(cached, as_attachment=True, download_name=f"{safe_id}.zip")
                    return jsonify({"error": "; ".join(errs) or "Cache failed"}), 502
                except Exception as exc:
                    return jsonify({"error": f"Download failed: {exc}"}), 502
    return jsonify({"error": "App not found"}), 404


@app.route("/api/icon-rgb/<app_id>")
def api_icon_rgb(app_id: str):
    """Serve pre-decoded 128x48 RGB24 (18,432 bytes) so the Wii never needs PNG decoding."""
    from PIL import Image
    safe_id = app_id.lower().strip()
    # Prefer icon2.png (custom store card icon) over icon.png
    icon2_override = updater.CACHE_DIR / f"{safe_id}_icon2.png"
    icon_cache = updater.CACHE_DIR / f"{safe_id}.png"
    chosen = icon2_override if icon2_override.exists() else icon_cache
    if not chosen.exists():
        api_icon(safe_id)
        chosen = icon2_override if icon2_override.exists() else icon_cache
    if not chosen.exists():
        return jsonify({"error": "Icon not found"}), 404
    img = Image.open(chosen).convert("RGBA").resize((128, 48), Image.BILINEAR)
    bg = Image.new("RGBA", (128, 48), (15, 23, 42, 255))
    bg.alpha_composite(img)
    rgb = bg.convert("RGB").tobytes()
    return Response(rgb, mimetype="application/octet-stream", headers={"Content-Length": str(len(rgb))})


@app.route("/api/icon/<app_id>")
def api_icon(app_id: str):
    import zipfile
    safe_id = app_id.lower().strip()
    icon2_override = updater.CACHE_DIR / f"{safe_id}_icon2.png"
    if icon2_override.exists():
        return send_file(icon2_override, mimetype="image/png")
    icon_cache = updater.CACHE_DIR / f"{safe_id}.png"
    if icon_cache.exists():
        return send_file(icon_cache, mimetype="image/png")

    zip_cache = updater.CACHE_DIR / f"{safe_id}.zip"
    if not zip_cache.exists():
        for a in load_apps():
            if str(a.get("id", "")).lower() == safe_id:
                dl = a.get("download_url") or a.get("link")
                if dl:
                    try:
                        updater.download_and_verify(dl, safe_id, expected_sha="", save_cache=True)
                    except Exception:
                        pass
                break

    if zip_cache.exists():
        try:
            with zipfile.ZipFile(zip_cache, "r") as zf:
                found_data = None
                found_is_icon2 = False
                for name in zf.namelist():
                    low = name.replace("\\", "/").lower()
                    if low.endswith("icon2.png"):
                        found_data = zf.read(name)
                        found_is_icon2 = True
                        break
                    if low.endswith("icon.png") and found_data is None:
                        found_data = zf.read(name)
                if found_data is not None:
                    updater.CACHE_DIR.mkdir(parents=True, exist_ok=True)
                    target = icon2_override if found_is_icon2 else icon_cache
                    target.write_bytes(found_data)
                    return Response(found_data, mimetype="image/png")
        except Exception:
            pass
    return jsonify({"error": "Icon not found"}), 404


@app.route("/api/check-installed")
def api_check_installed():
    """
    Compares installed Wii SD/USB app folder names against RiiStore.
    Returns 'installed_source': 'riistore' or 'other_software'.
    """
    raw = request.args.get("ids", "")
    ids = [x.strip().lower() for x in raw.split(",") if x.strip()]
    known = {str(a.get("id", "")).lower(): a for a in load_apps()}
    results = []
    for item in ids:
        if item in known:
            results.append({
                "id": item,
                "in_riistore": True,
                "installed_source": "riistore",
                "latest_version": known[item].get("resolved_version") or known[item].get("version"),
                "message": "Tracked by RiiStore",
            })
        else:
            results.append({
                "id": item,
                "in_riistore": False,
                "installed_source": "other_software",
                "message": "This app was installed using other software",
            })
    return jsonify({"count": len(results), "results": results})


@app.route("/")
def home():
    apps = load_apps()
    cards = []
    for a in apps:
        ver = a.get("resolved_version") or a.get("version") or "?"
        sha = (a.get("sha256") or "")[:12]
        flags = " · ".join(a.get("flags") or [])
        cards.append(f"""
        <div class="card">
          <div class="row">
            <h2>{a.get('name', a.get('id'))}</h2>
            <span class="ver">{ver}</span>
          </div>
          <div class="meta">by {a.get('author', 'unknown')} · {a.get('category', 'misc')}{' · ' + flags if flags else ''}</div>
          <p>{a.get('desc', '')}</p>
          <div class="meta">SHA-256: <code>{sha or 'pending'}...</code> · file: <code>{a.get('_meta_file', '')}</code></div>
          <div class="actions">
            <a class="btn" href="/api/download/{a.get('id')}">Download ZIP</a>
            <a class="btn ghost" href="{a.get('link', '#')}" target="_blank">Source</a>
          </div>
        </div>""")
    html = f"""<!doctype html>
<html>
<head>
  <meta charset="utf-8">
  <title>RiiStore — Wii Homebrew Store</title>
  <style>
    body {{ margin:0; font-family:system-ui,-apple-system,sans-serif; background:#0f172a; color:#f1f5f9; }}
    header {{ padding:24px 32px; background:#111827; border-bottom:1px solid #1e293b; display:flex; justify-content:space-between; align-items:center; }}
    h1 {{ margin:0; font-size:24px; color:#38bdf8; }}
    .sub {{ font-size:13px; color:#94a3b8; }}
    main {{ max-width:960px; margin:28px auto; padding:0 20px; }}
    .grid {{ display:grid; grid-template-columns:repeat(auto-fill,minmax(300px,1fr)); gap:16px; }}
    .card {{ background:#1e293b; border:1px solid #334155; border-radius:12px; padding:18px; display:flex; flex-direction:column; gap:10px; }}
    .row {{ display:flex; justify-content:space-between; align-items:center; }}
    h2 {{ margin:0; font-size:18px; }}
    .ver {{ background:#0ea5e9; color:#082f49; font-weight:700; font-size:12px; padding:3px 8px; border-radius:999px; }}
    .meta {{ font-size:12px; color:#94a3b8; }}
    p {{ margin:0; font-size:14px; color:#e2e8f0; line-height:1.45; }}
    code {{ background:#0f172a; padding:2px 5px; border-radius:4px; color:#7dd3fc; }}
    .actions {{ display:flex; gap:8px; margin-top:auto; padding-top:6px; }}
    .btn {{ text-decoration:none; background:#0284c7; color:white; padding:8px 12px; border-radius:8px; font-size:13px; font-weight:600; }}
    .btn.ghost {{ background:transparent; border:1px solid #475569; color:#cbd5e1; }}
  </style>
</head>
<body>
  <header>
    <div>
      <h1>RiiStore</h1>
      <div class="sub">Wii Homebrew Store · .riimeta / .wiimeta PR catalog · Bot poll: {POLL_INTERVAL}s ({bot_state['last_status']})</div>
    </div>
    <div class="sub">{len(apps)} apps · <a href="/api/apps" style="color:#38bdf8">JSON API</a></div>
  </header>
  <main>
    <div class="grid">{''.join(cards)}</div>
  </main>
</body>
</html>"""
    return Response(html, mimetype="text/html")


if __name__ == "__main__":
    if ENABLE_BOT:
        t = threading.Thread(target=bot_loop, daemon=True)
        t.start()
    print(f"[RiiStore] Listening on http://0.0.0.0:{PORT} (bot={'on' if ENABLE_BOT else 'off'}, interval={POLL_INTERVAL}s)")
    app.run(host="0.0.0.0", port=PORT, threaded=True)
