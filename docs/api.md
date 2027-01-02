# API

Sunshine has a RESTful API which can be used to interact with the service.

Unless otherwise specified, authentication is required for all API calls. You can authenticate using
basic authentication with the admin username and password.

## CSRF Protection

State-changing API endpoints (POST, DELETE) are protected against Cross-Site Request Forgery (CSRF) attacks.

**For Web Browsers:**
- Requests from same-origin (configured via `csrf_allowed_origins`) are automatically allowed
- Cross-origin requests require a CSRF token

**For Non-Browser Applications:**
- Non-browser clients (e.g. `curl`, scripts, custom apps) are **exempt** from CSRF protection
- CSRF attacks require a browser to silently attach credentials to a cross-origin request — this threat
  does not apply to non-browser clients that explicitly provide credentials with every request
- Requests with no `Origin` or `Referer` header (as is typical for non-browser clients) are automatically
  allowed without a CSRF token

**Example (browser-equivalent cross-origin request):**
```bash
# Get CSRF token
curl -u user:pass https://localhost:47990/api/csrf-token

# Use token in request
curl -u user:pass -H "X-CSRF-Token: your_token_here" \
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

These optional extensions use the GameStream HTTPS port (47984 by default) and the paired client's TLS certificate.
The client must have a running stream. Use the same certificate that launched or resumed it. Read the
`status_code` attribute on the XML `root` element. A client without a running stream receives `403`.
Clients should hide the selector on hosts that do not support these endpoints.

### GET /displaylist

Use each `Display` element to build a selector. The list includes only outputs that all running capture backends
can select by name. `Name` is the exact, case-sensitive selector. Display `FriendlyName` when present.
`Active` is `1` when every backend is capturing that output. Desktop coordinates, pixel dimensions and
`Primary` are optional because some capture backends cannot be matched to a desktop device.

```xml
<root status_code="200">
  <Display>
    <Name>Left</Name><Active>1</Active><FriendlyName>Studio</FriendlyName>
    <X>-1920</X><Y>0</Y><Width>1920</Width><Height>1080</Height><Primary>0</Primary>
  </Display>
  <Display><Name>HDMI 2</Name><Active>0</Active></Display>
</root>
```

If there are no selectable outputs or capture is restarting, the host returns `503`. Refresh the list after
capture resumes. The list reflects the last successful capture initialization.

### POST /switchdisplay?name=HDMI%202

Percent-encode the selected `Name` as a single query parameter. Send an empty request body.
The host returns `400` for a missing, empty or repeated name and `404` for an unavailable selector.

```xml
<root status_code="200"><Queued>1</Queued></root>
```

`Queued` acknowledges the request. Query the list again to confirm the active output after capture restarts.
Like the display hotkeys, switching affects **all clients sharing the stream**. It leaves the host's primary
display and saved output setting unchanged.
