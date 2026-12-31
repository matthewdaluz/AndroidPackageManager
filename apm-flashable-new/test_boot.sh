#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Run with a native Linux amsd built with APM_EMULATOR_MODE=OFF.
set -euo pipefail
export LC_ALL=C

amsd=${1:?Usage: test_boot.sh /path/to/native/amsd}
init_dir="$(dirname "$0")/system/etc/init"
root=$(mktemp -d)
trap 'rm -rf "$root"' EXIT

# No real mounts, Android properties or SELinux policy loader in this root.
mkdir -p "$root/bin"
cp "$amsd" "$root/amsd"
cp /bin/sh "$root/bin/sh"
ldd "$amsd" /bin/sh | awk '/=> \// {print $3} NF > 1 && $1 ~ /^\// {print $1}' |
  sort -u | xargs cp -L --parents -t "$root"
printf '#!/bin/sh\necho "$@" > /property\n' > "$root/bin/setprop"
chmod +x "$root/bin/setprop"

preflight() {
  PATH=/usr/sbin:/usr/bin:/bin timeout 3 unshare -Urnm chroot "$root" /amsd --boot-apply
}

# Both a missing /data and a missing init-created root must fail promptly.
for path in / /data/ams/.runtime; do
  mkdir -p "$root$path"
  status=0
  preflight || status=$?
  [[ $status == 1 && ! -e "$root/data/apm" && ! -e "$root/property" ]]
done
rmdir "$root/data/ams/.runtime" "$root/data/ams"

# Replay the relevant post-fs-data commands in init's filename order.
# A new top-level directory must still be empty when init sets its policy.
mkdir -p "$root/data/local/tmp"
for rc in "$init_dir"/init.*.rc; do
  active=false
  while read -r cmd arg rest; do
    case "$cmd" in
      on|service)
        active=false
        if [[ $cmd == on && $arg == post-fs-data ]]; then active=true; fi
        continue ;;
    esac
    if [[ $active != true ]]; then continue; fi
    case "$cmd $arg" in
      'mkdir /data/'*)
        if [[ $arg == /data/apm || $arg == /data/ams ]]; then
          [[ ! -e "$root$arg" ]] || { echo "Premature creation of $arg" >&2; exit 1; }
        fi
        mkdir -p "$root$arg" ;;
      'exec_start amsd-boot')
        grep -Fqx 'service amsd-boot /system/bin/amsd --boot-apply' "$rc"
        [[ -d "$root/data/apm/.security" && -d "$root/data/ams/.runtime" ]] ||
          { echo 'Preflight ran before init prepared both roots' >&2; exit 1; }
        preflight ;;
      'start amsd')
        grep -Fqx 'amsd.overlays.ready 1' "$root/property" ;;
    esac
  done < "$rc"
done
grep -Fqx 'amsd.overlays.ready 1' "$root/property"
echo 'Fresh-install preflight passed'
