# API

Sunshine's Web UI and scripts use the same HTTPS API. Existing scripts that send HTTP Basic credentials
must switch to a session cookie. First create the administrator account on the Web UI welcome page.

## POST /api/login

Send a JSON object with `username` and `password`. A successful response returns `{"status":true}` and sets
an HttpOnly, Secure, SameSite=Strict cookie named `__Host-Sunshine`. Keep this cookie private. Browsers send
it automatically on same-origin requests. Use a dedicated HTTPS hostname for Sunshine because services on
the same host share cookies across paths and ports.

A session expires after eight hours or when Sunshine restarts. Changing credentials invalidates all sessions.
Signing in opens a new session. After 64 active sessions Sunshine removes the oldest one. A protected API
request with a missing, expired or invalid session returns HTTP 401. Sign in again before retrying.

The examples below use a trusted server certificate and the default URL. Substitute the HTTPS URL of
your server, including any configured Web UI base path. For a private CA, configure your client to trust it.

```bash
# Use a private temporary file for the session and remove it when the shell exits.
cookies=$(mktemp)
trap 'rm -f "$cookies"' EXIT
curl --fail --cookie-jar "$cookies" --json @- https://localhost:47990/api/login <<'JSON'
{"username":"user","password":"pass"}
JSON
curl --fail --cookie "$cookies" https://localhost:47990/api/apps
```

The Python examples use a signed-in Requests session. The PowerShell examples use a web session.
Run JavaScript examples on the signed-in Sunshine page.

```python
import requests

session = requests.Session()
session.post('https://localhost:47990/api/login', json={'username': 'user', 'password': 'pass'}).raise_for_status()
```

```powershell
Invoke-RestMethod -Uri 'https://localhost:47990/api/login' -Method Post -SessionVariable sunshineSession `
  -ContentType 'application/json' -Body (@{ username = 'user'; password = 'pass' } | ConvertTo-Json)
```

## POST /api/logout

End the current session on the server and clear its cookie. Other signed-in clients stay connected.
For example, run `curl --fail --cookie "$cookies" -X POST https://localhost:47990/api/logout` after your last call.

## CSRF Protection

State-changing API endpoints (POST, DELETE) are protected against Cross-Site Request Forgery (CSRF) attacks.

**For Web Browsers:**
- Requests from same-origin (configured via `csrf_allowed_origins`) are automatically allowed
- Other origins require a CSRF token from the same signed-in session. A token does not override browser cookie policies.

**For Non-Browser Applications:**
- Non-browser clients (e.g. `curl`, scripts, custom apps) are **exempt** from CSRF protection
- CSRF attacks require a browser to silently attach credentials to a cross-origin request — this threat
  does not apply to non-browser clients that explicitly supply the session cookie
- Requests with no `Origin` or `Referer` header (as is typical for non-browser clients) are automatically
  allowed without a CSRF token

**Example (browser-equivalent cross-origin request):**
```bash
# Get CSRF token
curl --cookie "$cookies" https://localhost:47990/api/csrf-token

# Use token in request
curl --cookie "$cookies" -H "X-CSRF-Token: your_token_here" \
  -X POST https://localhost:47990/api/restart
```

@htmlonly
<script src="api.js"></script>
@endhtmlonly

## GET /api/csrf-token
@copydoc confighttp::getCSRFToken()

## GET /api/apps
@copydoc confighttp::getApps()

## POST /api/apps
@copydoc confighttp::saveApp()

## POST /api/apps/close
@copydoc confighttp::closeApp()

## DELETE /api/apps/{index}
@copydoc confighttp::deleteApp()

## GET /api/audio-sinks
@copydoc confighttp::getAudioSinks()

## GET /api/browse
@copydoc confighttp::browseDirectory()

## GET /api/clients/list
@copydoc confighttp::getClients()

## POST /api/clients/unpair
@copydoc confighttp::unpair()

## POST /api/clients/unpair-all
@copydoc confighttp::unpairAll()

## POST /api/clients/update
@copydoc confighttp::updateClient()

## GET /api/config
@copydoc confighttp::getConfig()

## GET /api/configLocale
@copydoc confighttp::getLocale()

## POST /api/config
@copydoc confighttp::saveConfig()

## GET /api/covers/{index}
@copydoc confighttp::getCover()

## POST /api/covers/upload
@copydoc confighttp::uploadCover()

## GET /api/logs
@copydoc confighttp::getLogs()

## GET /api/displays
@copydoc confighttp::getDisplays()

## POST /api/password
@copydoc confighttp::savePassword()

## GET /api/pin
@copydoc confighttp::getPendingPairings()

## POST /api/pin
@copydoc confighttp::savePin()

## POST /api/reset-display-device-persistence
@copydoc confighttp::resetDisplayDevicePersistence()

## POST /api/reset-portal-token
@copydoc confighttp::resetPortalToken()

## POST /api/restart
@copydoc confighttp::restart()

## GET /api/virtual-input/status
@copydoc confighttp::getVirtualInputStatus()

## GameStream display controls
@copydoc nvhttp::display_request()
