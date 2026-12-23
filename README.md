# RiiStore

A community **Nintendo Wii Homebrew Store** with Pull Request submissions using `.riimeta` / `.wiimeta` manifests, an automatic download/verify bot, a `version: "auto"` updater, and a live web + JSON API server.

## How to Submit an App (Pull Request)
1. Fork this repo.
2. Copy [`templates/example.riimeta`](templates/example.riimeta) to `apps/<your-app-id>.riimeta` (or `.wiimeta`).
3. Fill in:
   - `id` — lowercase folder/app ID (must match filename)
   - `name` — display name
   - `author` — creator name
   - `version` — exact version (e.g. `"1.0.0"`) or **`"auto"`** to let the bot track your latest GitHub Release automatically
   - `link` — GitHub repo URL (or direct `.zip` link)
   - `file` — release asset zip filename (optional)
   - `sha256` — SHA-256 checksum (optional for `version: "auto"`, computed automatically)
   - `desc` — short description
   - `platforms`, `peripherals`, `flags` — optional metadata
4. Open a Pull Request. The **PR Validation Bot** immediately downloads the zip, checks for `boot.dol` + `meta.xml`, and verifies the SHA-256.

## Running the Store Server + 1-Minute Bot
Double-click **`Start-RiiStore-Server.bat`** or run:
```bash
python -m venv .venv
.venv\Scripts\pip install -r requirements.txt
.venv\Scripts\python server/server.py
```
- **Storefront:** `http://127.0.0.1:8095`
- **Catalog API:** `GET /api/apps`
- **Download:** `GET /api/download/<id>`
- **Other-software check:** `GET /api/check-installed?ids=wiitube,myotherapp`  
  Returns `"installed_source": "riistore"` for apps in RiiStore, or `"This app was installed using other software"` for apps installed outside RiiStore.
- **Auto-update interval:** The local/server bot polls every **60 seconds** (`POLL_INTERVAL_SEC=60`). GitHub Actions runs every **5 minutes** (GitHub's minimum cron limit).
