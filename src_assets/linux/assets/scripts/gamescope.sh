#!/bin/sh

## @file src_assets/linux/assets/scripts/gamescope.sh
## @brief Include Steam overlays in KMS capture for the lifetime of a Sunshine app.

set -eu
export LC_ALL=C

## @brief Report a preparation error and stop the app launch.
fail() {
  echo "Sunshine Gamescope: $*" >&2
  exit 1
}

case "${1:-}" in
  do|undo) ;;
  *) fail "Usage: sh gamescope.sh do|undo" ;;
esac
: "${SUNSHINE_APP_ID:?Run this as a Sunshine app preparation command}"
command -v xprop >/dev/null || fail "Install xprop to control Gamescope composition."

# Only the primary Gamescope Xwayland server publishes the focused application.
focus=$(xprop -root GAMESCOPE_FOCUSED_APP)
case "$focus" in
  "GAMESCOPE_FOCUSED_APP(CARDINAL) ="*) ;;
  *) fail "Set DISPLAY to the Gamescope session's primary X display." ;;
esac

force=GAMESCOPE_COMPOSITE_FORCE
saved=_SUNSHINE_GAMESCOPE_COMPOSITE
current=$(xprop -root "$force")

# Store only what we changed, on the same X server. An app can be resumed
# without running its preparation commands again.
if [ "$1" = "do" ]; then
  case "$current" in
    "$force(CARDINAL) = 1") exit 0 ;;
    "$force(CARDINAL) = 0") original=0 ;;
    "$force:  not found."|"$force:  no such atom on any window.") original=absent ;;
    *) fail "Unexpected value for $force: $current" ;;
  esac

  xprop -root -f "$saved" 8s -set "$saved" "$SUNSHINE_APP_ID:$original"
  if ! xprop -root -f "$force" 32c -set "$force" 1; then
    # Sunshine only runs Undo for preparation commands that succeeded.
    xprop -root -remove "$saved"
    fail "Could not enable Gamescope composition."
  fi
  # Give Gamescope time to repaint before Sunshine enumerates KMS planes.
  sleep 1
  exit 0
fi

previous=$(xprop -root "$saved")
case "$previous" in
  "$saved(STRING) = \"$SUNSHINE_APP_ID:0\"") original=0 ;;
  "$saved(STRING) = \"$SUNSHINE_APP_ID:absent\"") original=absent ;;
  *) exit 0 ;;
esac

# Respect changes made by the user while the app was running.
if [ "$current" = "$force(CARDINAL) = 1" ]; then
  if [ "$original" = absent ]; then
    xprop -root -remove "$force"
  else
    xprop -root -f "$force" 32c -set "$force" 0
  fi
fi
xprop -root -remove "$saved"
