#!/usr/bin/env bash
# Record the exact commit of every cloned west project into west.lock.txt (in the current
# workspace root), so a repro can be compared against, or reset to, a known state.
set -euo pipefail
cfg="${ZMK_CONFIG_REPO:-$PWD/zmk-config}"

{
  echo "# Exact revisions in this workspace, generated $(date -u +%Y-%m-%dT%H:%MZ) by lock.sh"
  printf '%-22s %s %s\n' zmk-config "$(git -C "$cfg" rev-parse HEAD)" "$cfg"
  west list -f '{name} {path}' | while read -r name path; do
    [ "$name" = manifest ] && continue
    [ -d "$path/.git" ] || continue
    printf '%-22s %s %s\n' "$name" "$(git -C "$path" rev-parse HEAD)" "$path"
  done
} > west.lock.txt

grep -E '^(zmk-config|zmk|zmk-nice-oled-zz|zephyr) ' west.lock.txt
