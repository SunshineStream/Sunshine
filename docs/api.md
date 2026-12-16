# API

Sunshine has a RESTful API which can be used to interact with the service.

@htmlonly
<p><a href="openapi.json" download>Download the OpenAPI 3.1 specification</a></p>
@endhtmlonly

Import the JSON file into an API client and set the server URL to your Sunshine Web UI address.
The default is `https://localhost:47990`. Include any configured Web UI base path in the server URL.
The schemas describe fields shown in the examples. Additional fields may be available depending on
your host platform and configuration.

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

On success, `sinks` maps suggested `audio_sink` values to display names for detected devices.
On Windows, the same device IDs are also valid for `virtual_sink`. Other values can still be entered manually.
An empty map means no devices were detected. When discovery fails, `status` is false and `sinks` is omitted.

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

## POST /api/password
@copydoc confighttp::savePassword()

## GET /api/permissions
@copydoc confighttp::getPermissions()

## POST /api/permissions/request
@copydoc confighttp::requestPermission()

## GET /api/pin
@copydoc confighttp::getPendingPairings()

## POST /api/pin
@copydoc confighttp::savePin()

## DELETE /api/pin
@copydoc confighttp::cancelPairing()

## POST /api/reset-display-device-persistence
@copydoc confighttp::resetDisplayDevicePersistence()

## POST /api/reset-portal-token
@copydoc confighttp::resetPortalToken()

## POST /api/restart
@copydoc confighttp::restart()

## GET /api/virtual-input/license
@copydoc confighttp::getVirtualInputLicense()

## POST /api/virtual-input/license
@copydoc confighttp::updateVirtualInputLicense()

## GET /api/virtual-input/status
@copydoc confighttp::getVirtualInputStatus()
