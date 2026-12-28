#!/bin/sh

## @file src_assets/common/misc/sunshine-update.sh
## @brief Install the verified GitHub release for a FreeBSD package or a signed macOS app.

set -eu
export PATH=/usr/bin:/bin:/usr/sbin:/sbin:/usr/local/bin
export LC_ALL=C
umask 077

tag=${1:?Expected the release tag}
case "$tag" in
  *[!v0-9.]*) exit 1 ;;
  *) : ;; # Check the version format below.
esac
printf '%s\n' "$tag" | grep -Eq '^v[0-9]+\.[0-9]+\.[0-9]+$' || exit 1

platform=$(uname -s)
case "$platform" in
  FreeBSD)
    release=$(freebsd-version -u)
    asset="Sunshine-FreeBSD-${release%%-*}-$(uname -p).pkg"
    ;;
  Darwin)
    # Sunshine starts bundled helpers in Contents/MacOS. Only update that installed copy.
    parent=$PPID
    [ "$parent" -gt 1 ] || exit 1
    executable=$(pwd -P)/Sunshine
    app=${executable%/Contents/MacOS/Sunshine}
    [ "$app" != "$executable" ] && [ -w "${app%/*}" ] && [ ! -L "$app" ] || exit 1
    [ -f "$executable" ] || exit 1
    asset="Sunshine-macOS-$(uname -m).dmg"
    ;;
  *) exit 1 ;;
esac

work=$(mktemp -d /tmp/sunshine-update.XXXXXXXX)
mounted=false
stage=

## @brief Detach the disk image and preserve the old app if a replacement failed.
cleanup() {
  if [ -n "$stage" ]; then
    if [ -d "$stage/previous.app" ] && [ ! -e "$app" ]; then
      mv "$stage/previous.app" "$app" || return 1
      open "$app"
    fi
    rm -rf -- "$stage"
  fi
  if [ "$mounted" = true ]; then
    hdiutil detach "$work/mount" || return 1
  fi
  rm -rf -- "$work"
}
trap cleanup EXIT
trap 'exit 1' HUP INT TERM

## @brief Restrict both the initial request and GitHub asset redirects to HTTPS.
download() {
  timeout=$1
  destination=$2
  url=$3
  curl -q --fail --silent --show-error --location --proto '=https' --proto-redir '=https' \
    --connect-timeout 15 --max-time "$timeout" --output "$destination" "$url"
}

repo=SunshineStream/Sunshine
download 30 "$work/release.json" "https://api.github.com/repos/$repo/releases/tags/$tag"
digest=$(jq -er --arg tag "$tag" --arg asset "$asset" '
  select(.tag_name == $tag and .draft == false)
  | [.assets[] | select(.name == $asset)]
  | select(length == 1) | .[0].digest
  | select(test("^sha256:[a-f0-9]{64}$")) | ltrimstr("sha256:")
' "$work/release.json")
archive="$work/$asset"
download 300 "$archive" "https://github.com/$repo/releases/download/$tag/$asset"

if [ "$platform" = FreeBSD ]; then
  [ "$(sha256 -q "$archive")" = "$digest" ] || exit 1
  pkg install -y "$archive"
  exit 0
fi

actual=$(shasum -a 256 "$archive")
[ "${actual%% *}" = "$digest" ] || exit 1
mkdir "$work/mount"
hdiutil attach -readonly -nobrowse -mountpoint "$work/mount" "$archive"
mounted=true

# Stage on the destination filesystem. Check the bundle identity, signer and version before quitting.
stage=$(mktemp -d "${app%/*}/.sunshine-update.XXXXXXXX")
next="$stage/Sunshine.app"
ditto "$work/mount/Sunshine.app" "$next"
team=$(codesign -dv "$app" 2>&1 | sed -n 's/^TeamIdentifier=//p')
printf '%s\n' "$team" | grep -Eq '^[A-Z0-9]{10}$' || exit 1
codesign --verify --deep --strict -R "=anchor apple generic and identifier \"dev.lizardbyte.app.Sunshine\" and certificate leaf[subject.OU] = \"$team\"" "$next"
spctl --assess --type execute "$next"
[ "$(plutil -extract CFBundleVersion raw "$next/Contents/Info.plist")" = "${tag#v}" ] || exit 1

# Stop only the Sunshine process that launched this helper and give it time to shut down.
[ "$(ps -ww -p "$parent" -o comm=)" = "$executable" ] || exit 1
cd "$work"
kill -TERM "$parent"
attempts=15
while kill -0 "$parent" 2>/dev/null; do
  [ "$attempts" -gt 0 ] || exit 1
  sleep 1
  attempts=$((attempts - 1))
done
mv "$app" "$stage/previous.app"
mv "$next" "$app"
if ! open "$app"; then
  mv "$app" "$next"
  exit 1
fi
