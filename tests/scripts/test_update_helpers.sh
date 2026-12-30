#!/usr/bin/env bash

## @file tests/scripts/test_update_helpers.sh
## @brief Exercise the POSIX updater scripts with private fixtures and no real installs or signals.

set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
parser=$(command -v jq)

# Run each helper in a fresh shell so its exit status and cleanup traps are exercised.
# The sourced production scripts call these command doubles.
# shellcheck disable=SC2329
if [[ $# -gt 0 ]]; then
  scenario=$1
  dest=$2
  cd "$dest"
  case "$scenario" in
    apt*)
      apt-get() {
        echo "$*" >> calls
        [[ "$scenario" != apt-failure ]]
      }
      apt-cache() {
        echo "Candidate: 1.2.3-1+ubuntu24.04"
      }
      set -- v1.2.3
      [[ "$scenario" != apt-mismatch ]] || set -- v1.2.4
      # shellcheck source=/dev/null
      source "$root/src_assets/linux/misc/sunshine-update-apt.sh"
      exit 0
      ;;
    *) : ;; # Exercise the FreeBSD and macOS helper below.
  esac

  os=FreeBSD
  expected=Sunshine-FreeBSD-15.1-amd64.pkg
  if [[ "$scenario" == mac-* ]]; then
    os=Darwin
    expected=Sunshine-macOS-arm64.dmg
    mkdir -p "Sunshine.app/Contents/MacOS"
    cd "Sunshine.app/Contents/MacOS"
    touch Sunshine
  fi

  uname() {
    case "$1" in
      -s) echo "$os" ;;
      -p) echo amd64 ;;
      -m) echo arm64 ;;
      *) return 1 ;;
    esac
  }
  freebsd-version() { echo 15.1-RELEASE-p1; }
  jq() {
    # Windows jq emits CRLF under MSYS2.
    local result
    result=$("$parser" "$@") || return 1
    printf '%s\n' "${result%$'\r'}"
  }
  curl() {
    local output_arg=$(( $# - 1 ))
    local url=${!#} out=${!output_arg} hash
    case "$url" in
      https://api.github.com/repos/SunshineStream/Sunshine/releases/tags/v1.2.3)
        hash=$(printf payload | sha256sum)
        [[ "$scenario" != missing ]] || expected=unrelated
        printf '{"tag_name":"v1.2.3","draft":false,"assets":[{"name":"%s","digest":"sha256:%s"}]}' \
          "$expected" "${hash%% *}" > "$out"
        ;;
      "https://github.com/SunshineStream/Sunshine/releases/download/v1.2.3/$expected")
        printf payload > "$out"
        [[ "$scenario" != tampered ]] || echo extra >> "$out"
        [[ "$scenario" != interrupted ]]
        ;;
      *) return 1 ;;
    esac
  }
  sha256() { local file=$2; sha256sum "$file" | cut -d' ' -f1; }
  shasum() { local file=$3; sha256sum "$file"; }
  pkg() {
    local command=$1 flag=$2 file=$3
    [[ "$command $flag" == "install -y" && "${file##*/}" == "$expected" && -s "$file" ]] || return 1
    echo "$file" > "$dest/installed"
    [[ "$scenario" != install-failure ]]
  }
  hdiutil() { local action=$1; echo "$action" >> "$dest/disk"; }
  ditto() { local bundle=$2; mkdir -p "$bundle/Contents"; touch "$bundle/new"; }
  codesign() {
    local mode=$1
    if [[ "$mode" == -dv ]]; then
      echo TeamIdentifier=ABCDE12345
    else
      [[ "$*" == *ABCDE12345* && "$scenario" != mac-signature ]]
    fi
  }
  spctl() { [[ "$scenario" != mac-policy ]]; }
  plutil() {
    if [[ "$scenario" == mac-version ]]; then echo 1.2.2; else echo 1.2.3; fi
  }
  ps() {
    if [[ "$scenario" == mac-parent ]]; then echo /other/Sunshine; else echo "$PWD/Sunshine"; fi
  }
  kill() {
    local signal=$1 pid=$2
    [[ "$signal" == -TERM && "$pid" == "$PPID" ]] || return 1
    touch "$dest/stopped"
  }
  open() { local bundle=$1; [[ "$scenario" != mac-rollback || ! -f "$bundle/new" ]]; }
  set -- v1.2.3
  [[ "$scenario" != invalid ]] || set -- 'v1.2.3/extra'
  # shellcheck source=/dev/null
  source "$root/src_assets/common/misc/sunshine-update.sh"
  exit 0
fi

scratch=$(mktemp -d "${TMPDIR:-/tmp}/sunshine-updates.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
for example in apt apt-failure apt-mismatch freebsd invalid missing tampered interrupted install-failure \
    mac-success mac-signature mac-policy mac-version mac-parent mac-rollback; do
  folder="$scratch/$example"
  mkdir "$folder"
  status=0
  bash "$0" "$example" "$folder" || status=$?
  case "$example" in
    apt|freebsd|mac-success) [[ $status == 0 ]] ;;
    *) [[ $status != 0 ]] ;;
  esac
  case "$example" in
    apt) grep -Fxq 'install --only-upgrade --no-remove -y sunshine=1.2.3-1+ubuntu24.04' "$folder/calls" ;;
    apt-*) [[ "$(cat "$folder/calls")" == 'update --error-on=any' ]] ;;
    freebsd|install-failure) [[ -s "$folder/installed" && ! -e "$(cat "$folder/installed")" ]] ;;
    mac-success) [[ -f "$folder/stopped" && -f "$folder/Sunshine.app/new" ]] ;;
    mac-rollback) [[ -f "$folder/stopped" && -f "$folder/Sunshine.app/Contents/MacOS/Sunshine" ]] ;;
    mac-*) [[ ! -e "$folder/stopped" && -f "$folder/Sunshine.app/Contents/MacOS/Sunshine" ]] ;;
    *) [[ ! -e "$folder/installed" ]] ;;
  esac
  if [[ "$example" == mac-* ]]; then
    [[ "$(cat "$folder/disk")" == $'attach\ndetach' ]]
  fi
  echo "Passed $example"
done
