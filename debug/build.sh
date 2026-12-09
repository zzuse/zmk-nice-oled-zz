#!/usr/bin/env bash
# Build a ZMK config the way zmkfirmware/zmk build-user-config.yml does, with optional crash debugging.
# Run from the root of a west workspace whose user config is cloned at ./zmk-config (see README.md).
#
#   path/to/zmk-nice-oled-zz/debug/build.sh left|right|dongle|reset [extra cmake args...]
#   .../build.sh left -DCONFIG_ZMK_POINTING=n      # extra Kconfig overrides
#   DEBUG=1 .../build.sh left                      # USB logging + fault capture + stack analysis
#   SHIELD="corne_left nice_oled" .../build.sh left  # keyboards other than the Sofle
#   SNIPPET=studio-rpc-usb-uart .../build.sh dongle  # extra snippet
#
# Output: build/<target>[-debug]/zephyr/zmk.uf2  (override with BUILD_DIR=...)
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
ws="$PWD"
cfg="${ZMK_CONFIG_REPO:-$ws/zmk-config}"
[ -d "$ws/zmk/app" ] && [ -d "$cfg/config" ] || {
  echo "run from a west workspace root containing zmk/ and zmk-config/ (or set ZMK_CONFIG_REPO)" >&2; exit 1; }

export ZEPHYR_TOOLCHAIN_VARIANT=zephyr
export ZEPHYR_SDK_INSTALL_DIR="${ZEPHYR_SDK_INSTALL_DIR:-$HOME/Documents/Code/Self/zmk/zephyr-sdk-0.17.0}"

target="${1:?usage: build.sh left|right|dongle|reset [cmake args...]}"
shift
case "$target" in
  left)   default_shield="sofle_left nice_oled" ;;
  right)  default_shield="sofle_right nice_oled" ;;
  dongle) default_shield="sofle_dongle dongle_display" ;;
  reset)  default_shield="settings_reset" ;;
  *) [ -n "${SHIELD:-}" ] || { echo "unknown target: $target (or set SHIELD=...)" >&2; exit 1; } ;;
esac
shield="${SHIELD:-$default_shield}"

# Like the CI workflow: the config repo is only a module if it has zephyr/module.yml
modules=()
[ -e "$cfg/zephyr/module.yml" ] && modules+=("$cfg")
snippets=()
[ -n "${SNIPPET:-}" ] && snippets+=(-S "$SNIPPET")
debug_args=()
if [ -n "${DEBUG:-}" ]; then
  # fault_capture, nice_oled's reboot-on-fatal and the dongle guard all define
  # k_sys_fatal_error_handler: turn off whichever the workspace's module version has
  mod="$(west list -f '{abspath}' zmk-nice-oled-zz 2>/dev/null || true)"
  has_option() { grep -qs "^config $1\$" "$mod"/boards/shields/*/Kconfig.defconfig; }
  if [[ "$shield" == *nice_oled* ]] && has_option NICE_OLED_REBOOT_ON_FATAL; then
    debug_args+=(-DCONFIG_NICE_OLED_REBOOT_ON_FATAL=n)
  fi
  if [[ "$shield" == *dongle_display* ]] && has_option ZMK_DONGLE_DISPLAY_GUARD; then
    debug_args+=(-DCONFIG_ZMK_DONGLE_DISPLAY_GUARD=n)
  fi
  modules+=("$here/fault-capture")
  snippets+=(-S zmk-usb-logging)
  debug_args+=(-DEXTRA_CONF_FILE="$here/debug.conf")
fi
extra_modules="$(IFS=';'; echo "${modules[*]-}")"

west build -p -s zmk/app ${snippets[@]+"${snippets[@]}"} -d "${BUILD_DIR:-build/$target${DEBUG:+-debug}}" -b nice_nano//zmk -- \
  -DSHIELD="$shield" \
  -DZMK_CONFIG="$cfg/config" \
  ${extra_modules:+-DZMK_EXTRA_MODULES="$extra_modules"} \
  ${debug_args[@]+"${debug_args[@]}"} \
  "$@"
