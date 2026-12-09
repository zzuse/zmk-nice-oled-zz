# How to add a Kconfig option and a module (worked example)

Uses this folder's `fault-capture` module and nice_oled's `NICE_OLED_REBOOT_ON_FATAL` as examples.
Paths like `build/left-debug` are relative to the workspace root (see [README.md](README.md)).

## Concepts

- **Kconfig option** (`CONFIG_FOO`): a build-time switch (bool, int, string...). It's
  declared in a `Kconfig*` file, given a value in `.conf` files, and read by CMake and C.
  The final value of every option is in `build/<dir>/zephyr/.config`.
- **Zephyr module**: a directory with a `zephyr/module.yml`. That file tells the build which
  `CMakeLists.txt` to compile and which `Kconfig` to load. ZMK, LVGL, `zmk-nice-oled-zz`,
  the user's `zmk-config` and `debug/fault-capture` are all modules.
- A module joins a build in one of two ways:
  1. **As a west project**: listed in `zmk-config/config/west.yml` and fetched by `west update`.
     That's how `zmk-nice-oled-zz` comes in, both locally and on GitHub Actions.
  2. **With `-DZMK_EXTRA_MODULES="dir1;dir2"`**: a local directory, no git needed. That's how
     `debug/build.sh` adds `zmk-config` and, with `DEBUG=1`, `debug/fault-capture`. The ZMK
     GitHub Actions build passes the config repo itself this way.

## Step 1: create the module skeleton

```
debug/fault-capture/
├── zephyr/module.yml     # "I am a module": points at the CMake + Kconfig below
├── CMakeLists.txt        # what to compile
├── Kconfig               # the options this module adds
└── fault_capture.c       # the code
```

`zephyr/module.yml`:

```yaml
name: fault-capture
build:
  cmake: .          # directory with CMakeLists.txt, relative to the module root
  kconfig: Kconfig  # Kconfig file, relative to the module root
```

A module that only provides boards or shields uses `settings: board_root: .` instead.
That's what the user's `zmk-config/zephyr/module.yml` does.

## Step 2: declare the option (`Kconfig`)

```kconfig
config FAULT_CAPTURE
    bool "Record fatal errors, kill only the faulting thread, and re-log the fault every 5 s"
    depends on LOG && THREAD_NAME
    help
      Debug aid for reboot loops...
```

- Declare the name without the `CONFIG_` prefix. Kconfig adds it.
- `bool "prompt"`: the prompt string makes the option user-settable from `.conf`. Without
  a prompt, only `default`/`select` can set it.
- `default y|n|<value>`: used when no `.conf` sets it. `default y if OTHER` is allowed.
- `depends on X`: the option can't be `y` unless X is. If you force it in a `.conf`,
  Kconfig warns, and Zephyr fails the build on Kconfig warnings.
- `select X`: force-enable another bool option (`NICE_OLED_REBOOT_ON_FATAL` uses
  `select REBOOT` so that `sys_reboot()` is linked). Use it sparingly, because it ignores
  X's own dependencies.

nice_oled declares its option in the shield's `Kconfig.defconfig`, inside `if SHIELD_NICE_OLED`:

```kconfig
config NICE_OLED_REBOOT_ON_FATAL
    bool "Reboot instead of halting on a fatal error"
    default y
    select REBOOT
```

That works, but by convention `Kconfig.defconfig` is for changing the defaults of existing
options. New options belong in `Kconfig.shield` or a module-level `Kconfig`.

## Step 3: compile code only when the option is on (`CMakeLists.txt`)

```cmake
if(CONFIG_FAULT_CAPTURE)
  zephyr_library()                          # a library named after this module
  zephyr_library_sources(fault_capture.c)
endif()
```

nice_oled adds a single file to its existing library instead:

```cmake
zephyr_library_sources_ifdef(CONFIG_NICE_OLED_REBOOT_ON_FATAL fatal.c)
```

## Step 4: use the option in C

```c
#if IS_ENABLED(CONFIG_FAULT_CAPTURE)        /* compile-time branch */
...
#endif

if (IS_ENABLED(CONFIG_FOO)) { ... }        /* normal if; dead branch is optimized away */
int n = CONFIG_SOME_INT_OPTION;            /* int/string options are plain macros */
```

A bool that is `n` isn't defined at all, so use `IS_ENABLED()` or `#if defined(...)`,
not `#if CONFIG_FOO`.

## Step 5: set the option (`.conf`)

```conf
CONFIG_FAULT_CAPTURE=y
CONFIG_NICE_OLED_REBOOT_ON_FATAL=n
```

- Every line needs the `CONFIG_` prefix. A line like `NICE_OLED_GEM_ANIMATION=n` is a
  malformed Kconfig line, and Zephyr aborts the build on it.
- Precedence, from lowest to highest: Kconfig `default` → board/shield `.conf`
  (e.g. `nice_oled.conf`) → `zmk-config/config/<keyboard>.conf` → `EXTRA_CONF_FILE`
  (`debug/debug.conf`) → `-DCONFIG_...=` on the command line.

## Step 6: verify

```sh
DEBUG=1 zmk-nice-oled-zz/debug/build.sh left
grep -E 'CONFIG_(FAULT_CAPTURE|NICE_OLED_REBOOT_ON_FATAL)' build/left-debug/zephyr/.config
west build -d build/left-debug -t menuconfig     # browse/search options, see why one is n
```

To check that your code is the one that got linked (useful when overriding a weak function
like `k_sys_fatal_error_handler`):

```sh
ELF=build/left-debug/zephyr/zmk.elf zmk-nice-oled-zz/debug/decode.sh 0x$($ZEPHYR_SDK_INSTALL_DIR/arm-zephyr-eabi/bin/arm-zephyr-eabi-nm \
  build/left-debug/zephyr/zmk.elf | awk '/ T k_sys_fatal_error_handler$/{print $1}')
```
