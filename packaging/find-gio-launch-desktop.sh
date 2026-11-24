#!/usr/bin/env bash
set -euo pipefail

prefix=${1:?Expected the staged GTK prefix}
gio_libdir=$(pkg-config --variable=libdir gio-2.0)

if compgen -G "$prefix/lib/libgio-2.0.so*" >/dev/null; then
  candidates=("$prefix/libexec/gio-launch-desktop" "$prefix/lib/gio-launch-desktop")
else
  candidates=("$gio_libdir/gio-launch-desktop" "$gio_libdir/glib-2.0/gio-launch-desktop"
              /usr/libexec/gio-launch-desktop /usr/lib/glib-2.0/gio-launch-desktop
              /usr/lib/gio-launch-desktop)
fi
for helper in "${candidates[@]}"; do
  if [[ -f "$helper" && -x "$helper" ]]; then
    printf '%s\n' "$helper"
    exit 0
  fi
done

echo 'Missing gio-launch-desktop for the GIO runtime being packaged.' >&2
exit 1
