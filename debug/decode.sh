#!/usr/bin/env bash
# Turn code addresses (fault_capture log, or the dongle guard's OLED message) into function + source line.
#
#   ELF=build/left-debug/zephyr/zmk.elf path/to/debug/decode.sh 0x000751f2 0x0007598d ...
#
# Addresses only match the exact build that produced them: rebuild = re-flash = new log.
set -euo pipefail

sdk="${ZEPHYR_SDK_INSTALL_DIR:-$HOME/Documents/Code/Self/zmk/zephyr-sdk-0.17.0}"
elf="${ELF:-build/left-debug/zephyr/zmk.elf}"
[ $# -gt 0 ] || { echo "usage: ELF=<build>/zephyr/zmk.elf decode.sh 0xADDR [0xADDR...]" >&2; exit 1; }
[ -f "$elf" ] || { echo "no ELF at $elf (set ELF=...)" >&2; exit 1; }

for addr in "$@"; do
  printf '%s  ' "$addr"
  "$sdk/arm-zephyr-eabi/bin/arm-zephyr-eabi-addr2line" -f -i -p -e "$elf" "$addr" \
    | sed "s#$PWD/##"
done
