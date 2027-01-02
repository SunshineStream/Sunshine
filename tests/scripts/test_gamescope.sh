#!/bin/sh

## @file tests/scripts/test_gamescope.sh
## @brief Exercise the Gamescope preparation commands on a private X server.

set -eu
cd "$(dirname "$0")/../.."
export LC_ALL=C
export SUNSHINE_APP_ID=42

# Never change the caller's desktop. Keep properties alive between xprop clients.
xvfb-run -a -s "-noreset -screen 0 640x480x24" sh -eu <<'TEST'
helper=src_assets/linux/assets/scripts/gamescope.sh
force=GAMESCOPE_COMPOSITE_FORCE

## @brief Verify the property value and the type read by Gamescope.
check_value() {
  actual=$(xprop -root "$force")
  [ "$actual" = "$force(CARDINAL) = $1" ] || {
    echo "Expected $1, got $actual" >&2
    exit 1
  }
}

# A regular X desktop must be left alone.
if sh "$helper" do; then exit 1; fi
[ "$(xprop -root "$force")" = "$force:  no such atom on any window." ]
xprop -root -f GAMESCOPE_FOCUSED_APP 32c -set GAMESCOPE_FOCUSED_APP 769

# Restore an initially absent property, including after repeated starts.
sh "$helper" do
check_value 1
sh "$helper" do
SUNSHINE_APP_ID=7 sh "$helper" undo
check_value 1
sh "$helper" undo
[ "$(xprop -root "$force")" = "$force:  not found." ]

# An explicit zero must remain distinguishable from an absent property.
xprop -root -f "$force" 32c -set "$force" 0
sh "$helper" do
check_value 1
sh "$helper" undo
check_value 0

# Don't undo composition enabled outside Sunshine.
xprop -root -f "$force" 32c -set "$force" 1
sh "$helper" do
sh "$helper" undo
check_value 1

# Keep changes made while streaming and discard our saved state.
xprop -root -remove "$force"
sh "$helper" do
xprop -root -f "$force" 32c -set "$force" 0
sh "$helper" undo
check_value 0
xprop -root -f "$force" 32c -set "$force" 1
sh "$helper" undo
check_value 1

# Refuse unrecognized values and calls outside an app preparation.
xprop -root -f "$force" 32c -set "$force" 2
if sh "$helper" do; then exit 1; fi
check_value 2
if sh "$helper" invalid; then exit 1; fi
if SUNSHINE_APP_ID='' sh "$helper" undo; then exit 1; fi
check_value 2
TEST
