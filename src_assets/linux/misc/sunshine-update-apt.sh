#!/bin/sh

## @file src_assets/linux/misc/sunshine-update-apt.sh
## @brief Refresh APT and upgrade only the installed Sunshine package for the announced release.

set -eu
export LC_ALL=C
export DEBIAN_FRONTEND=noninteractive
export PATH=/usr/sbin:/usr/bin:/sbin:/bin

apt-get update --error-on=any
candidate=$(apt-cache policy sunshine | awk '$1 == "Candidate:" { print $2 }')
# A stale mirror, a pin, or a different configured channel must not install a different release.
[ "${candidate%%-*}" = "${1#v}" ] || exit 1
apt-get install --only-upgrade --no-remove -y "sunshine=$candidate"
