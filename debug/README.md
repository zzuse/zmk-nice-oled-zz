# Debugging nice_oled and dongle_display

Tools for reproducing a user's report and finding out why a keyboard crashes, reboots or freezes.

| File | What it does |
|---|---|
| `build.sh` | Builds a ZMK config the way GitHub Actions does. `DEBUG=1` adds USB logging, crash capture and stack usage logging |
| `decode.sh` | Turns code addresses (from a crash log or the dongle guard's screen) into function names and source lines |
| `lock.sh` | Writes `west.lock.txt` with the exact commit of every project, so a repro can be repeated |
| `debug.conf` | Kconfig settings added by `DEBUG=1` |
| `fault-capture/` | Small Zephyr module: records a crash instead of halting or rebooting, and logs it every 5 s |
| [KCONFIG_TUTORIAL.md](KCONFIG_TUTORIAL.md) | How Kconfig options and Zephyr modules work, using `fault-capture` as the example |

Examples of investigations done with these tools (in zzuse/zmk-config):
[reboot loop](https://github.com/zzuse/zmk-config/blob/main/docs/nice-oled-reboot-loop.md) (display stack overflow),
[dongle freeze](https://github.com/zzuse/zmk-config/blob/main/docs/dongle-freeze.md) (Bluetooth controller assert).

## 1. Set up a workspace to reproduce a report

Use a separate workspace per investigation, so your own config and local patches don't leak into the repro.

**Prerequisites (once):** `brew install cmake ninja dtc`, a venv with `west`
(`python3 -m venv ~/zephyrproject/.venv && ~/zephyrproject/.venv/bin/pip install west`), and Zephyr SDK 0.17.0.
The scripts look for the SDK in `~/Documents/Code/Self/zmk/zephyr-sdk-0.17.0`; set `ZEPHYR_SDK_INSTALL_DIR` to use another one.

```sh
mkdir -p ~/zmk-repro && cd ~/zmk-repro
git clone https://github.com/<user>/zmk-config zmk-config
git -C zmk-config checkout <commit to reproduce>

# Point west at the config's manifest, one level up. Don't run `west init -l zmk-config/config`:
# that makes zmk-config/ the topdir and drops zmk/, zephyr/ and modules/ into the user's repo.
mkdir .west
cat > .west/config <<'CFG'
[manifest]
path = zmk-config/config
file = west.yml

[zephyr]
base = zephyr
CFG
west topdir                          # should print ~/zmk-repro

west update --narrow -o=--depth=1    # zmk, zephyr, modules and zmk-nice-oled-zz (with this debug/ folder)
pip install -r zephyr/scripts/requirements-base.txt   # if the venv doesn't have Zephyr's Python deps yet
zmk-nice-oled-zz/debug/lock.sh       # record exact revisions
```

If the user's manifest doesn't pull zmk-nice-oled-zz, call the scripts from your own clone of it instead.
All scripts run from the workspace root.

## 2. Build

```sh
T=zmk-nice-oled-zz/debug
$T/build.sh left                               # -> build/left/zephyr/zmk.uf2
$T/build.sh left -DCONFIG_ZMK_POINTING=n       # extra Kconfig overrides, to rule things out
DEBUG=1 $T/build.sh left                       # -> build/left-debug/zephyr/zmk.uf2
SHIELD="corne_left nice_oled" $T/build.sh left # keyboards other than the Sofle
SNIPPET=studio-rpc-usb-uart $T/build.sh dongle # extra snippet (Studio)
```

Targets: `left`, `right`, `dongle` (`sofle_dongle dongle_display`), `reset` (`settings_reset`).

## 3. Debug a crash (`DEBUG=1`)

`DEBUG=1` adds the `zmk-usb-logging` snippet, `debug.conf` and the `fault-capture` module. On current ZMK,
`-DCONFIG_ZMK_USB_LOGGING=y` alone fails Kconfig, because the snippet's CDC-ACM devicetree node is missing.

A reboot-on-fatal handler throws away Zephyr's deferred fault log. `fault_capture.c` records the fault and
returns instead: Zephyr aborts only the faulting thread, USB logging keeps running, and the fault is logged
again every 5 s. Thread stack usage is logged every 10 s, and `HW_STACK_PROTECTION` makes a stack overflow
fault right away in the right thread instead of corrupting its neighbour.

`fault-capture` can't be combined with `NICE_OLED_REBOOT_ON_FATAL=y` or the dongle guard, because all of them
define `k_sys_fatal_error_handler`. `build.sh` turns both off in `DEBUG` builds, for whichever module version the
workspace has.

```sh
DEBUG=1 $T/build.sh left                    # flash build/left-debug/zephyr/zmk.uf2
ls /dev/tty.usbmodem*                       # after it boots
tio /dev/tty.usbmodem*                      # or: screen /dev/tty.usbmodem* 115200
```

Each report looks like this:

```
FAULT x1 at 812 ms: bus fault: precise data access (bad pointer, see bfar) (reason 25)
  thread 0x20002450 '<unnamed>' stack 0x2000....+3072 psp=0x2000....
  pc=0x... lr=0x... cfsr=0x... bfar=0x... mmfar=0x...
  r0=... r1=... ... r12=...
  backtrace? 0x... 0x... ...
```

- **reason**: values of 16 and above are ARM fault types from `zephyr/include/zephyr/arch/arm/arch.h`
  (`enum k_fatal_error_reason_arch`, counting from `K_ERR_ARCH_START = 16`).
- **thread**: compare the pointer with `nm build/left-debug/zephyr/zmk.elf`. For example,
  `display_work_q` is ZMK's display thread, which has no name.
- **bfar**: the address the bad load or store tried to reach (meaningful for bus faults).
- **backtrace?**: every word on the faulting thread's stack that looks like a return address. The real call
  chain is among them, and a few may be stale.
- **Stack usage**: a thread at or near 100 % is the first suspect, even if the crash shows up elsewhere.

If the board freezes instead of looping, the fault came from an interrupt or a kernel panic, which can't be
recovered. In that case the last log lines before the freeze matter most.

## 4. Decode addresses

```sh
ELF=build/left-debug/zephyr/zmk.elf $T/decode.sh 0x<pc> 0x<lr> 0x<backtrace...>
```

Addresses only match the exact build that produced them, so rebuilding means re-flashing and capturing again.

**Dongle guard** (`CONFIG_ZMK_DONGLE_DISPLAY_GUARD`): after a recovery the dongle's OLED shows
`F<reason>` (fatal error) or `H<queue>` (hung work queue), then the thread, `pc lr`, and stack addresses.
Prefix each with `0x` and decode against the ELF of the firmware on the dongle. For a GitHub Actions build,
rebuild the same commits locally first.

## Lessons from past investigations

- One run can mislead. Repeat a surprising result before building a theory on it.
- A Kconfig `default` in a shield's `Kconfig.defconfig` doesn't override a symbol ZMK already defined with its
  own default (the first default wins). Set the value in the shield's `.conf` instead.
- Some Zephyr options sit in menus that are only visible when another option is on (for example,
  `BT_CTLR_ASSERT_OVERHEAD_START` needs `BT_CTLR_ADVANCED_FEATURES`). Otherwise the setting is ignored with
  only a warning. Check `build/<dir>/zephyr/.config` to see what really took effect.
