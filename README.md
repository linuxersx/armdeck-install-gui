# armdeck-install-gui

Standalone fullscreen wizard for installing ArmDeck to the internal
eMMC/UFS/NVMe storage.  It is only a GUI around the existing
`/usr/local/bin/armdeck-install`; it never partitions or copies anything by
itself and never modifies ARMDECKSYS.

The UI is drawn with LVGL through a small SDL2 backend (no Qt dependency).
It builds standalone from the vendored `third_party/lvgl` sources like the
other ArmDeck GUI components.

## Flow

0. Welcome / installation notes screen — OOBE-style overview of the steps and
   the mandatory "安装必读" checklist.  Nothing on disk is modified before
   the final "开始安装" confirmation on step 7; the earlier commands only
   read disk/partition metadata and compute a plan.
1. `disks --json` — pick an internal disk that is not removable, not the
   running system, not mounted, has `userdata`, and is not installed.
2. `probe --target DEV --json` — target, SD source, system image and
   `constraints` (partition size floors).  The probe page and confirmation
   page show the selected source image as `将复制的源系统镜像：槽位 X（路径）`
   using `system_image.slot`, with fallback to the `.A` / `.B` suffix of
   `system_image.path` for older probes.  The fixed layout shrinks the tail
   of `userdata` in place (preserving its original GPT type/GUID and
   PARTUUID) and creates `ESP` and `ARMDECK` (btrfs with system and data)
   after it; the target initially contains only `ARMDECKSYS.A` (even when the
   SD boots from slot B).  The probe also reports `reuse_existing` and
   `android` (`present`, `userdata`, `userdata_bytes`, `metadata_candidates`
   etc.); the GUI displays those fields directly as returned by the backend
   and never assumes fixed `md_udc` / `metadata` paths.  The legacy
   `system_size` field and `--system-size` flag are ignored/not passed.
   When `reuse_existing=true`, the probe page shows the reuse notice and the
   flow skips the Android data choice: existing ESP/ARMDECK partitions are
   reused, `userdata` is untouched, and Android data is preserved.
3. Android data choice (only when `reuse_existing=false` and
   `android.present=true`) — two radio options are shown and neither is
   selected by default; Next stays disabled until a choice is confirmed:
   recommended **wipe** (`--android-data=wipe`, wipes Android apps/data,
   keeps Android system, deletes Android metadata keys and zeroes the first
   8 MiB of userdata; after repair, next Android boot should automatically
   format/encrypt userdata and enter the system without a Recovery wipe) or
   risky **keep** (`--android-data=keep`, shrinks userdata in place while
   preserving its original GPT type/GUID and creates ESP/ARMDECK, overwrites
   tail data, Android usually will not boot; ABL/LK uninstall can restore the
   partition size but data integrity is not guaranteed; requires a secondary
   risk confirmation).  When `android.present=false`, this page is skipped
   and `--android-data` is not passed.
4. Personalisation — system locale, timezone, default Wayland session,
   optional hostname and autologin.  Locale/timezone/session/hostname default
   to "keep the image default"; autologin defaults to on for the production
   Taiji session (`taiji-compositor.desktop`), and toggling it off passes
   `--no-autologin` so the installer writes an explicit SDDM override.
5. Sizes — ESP and ARMDECK (btrfs, containing the system image and data);
   every change re-runs `plan` with `--android-data=<mode>` (when selected),
   `--esp-size` / `--data-size` only (the legacy `--system-size` flag is not
   passed), minimums come from `probe.constraints` (`min_esp_bytes` /
   `min_data_bytes` / `min_userdata_bytes`, with userdata kept at >= 8 GiB),
   and the GUI displays the real `partitions[].number` from `plan`.
   For the `userdata` row the GUI shows `保留原类型` instead of echoing the
   plan JSON `type` (which may still be `0700`, `keep`, `preserve`, empty or
   the original type); other partitions display their type normally.
   `install` never passes `--system-image` unless a custom image is explicitly
   selected; the backend chooses the current boot slot (A or B).
6. Confirmation — the target serial (or `ERASE`) must be typed.
7. `install --json-events` — streamed progress (including optional
   `android-wipe` steps/events), cancel via SIGTERM to the installer's process
   group (and every descendant, in case sudo's `use_pty` put the installer in
   another group), no automatic reboot.  `--android-data=<mode>` is passed
   when the Android choice was shown; it is omitted for reuse or non-Android
   targets.

Messages, choice lists and the cancel confirmation are drawn as in-window
LVGL overlays, so they render identically under the Wayland/KMS session, a
bare X server and SDL's dummy test driver.  Hostname and confirmation text
fields as well as partition-size input invoke the system on-screen keyboard
(`armdeck-osk`) over its socket: ordinary text fields request the alpha
layout, partition-size fields request the numeric keypad layout.  A physical
keyboard continues to work as well.

## Input

* B / Esc always goes back; on simple pages (welcome, probe, confirmation,
  partition sizes) A / Enter advances to the next step.
* The Android data page shows two radio cards; Up/Down moves between the two
  options and the Next row (disabled until a choice is made), A selects the
  focused option, and choosing Keep opens a secondary risk confirmation.
* The personalisation page uses a blue highlight bar for focus: Up/Down moves through
  the list rows, where the last row is "下一步 / 进入分区大小" (the footer Next
  button is hidden on this page); A opens the selected choice / edits
  hostname / toggles autologin / activates the focused row, Left/Right
  changes values directly; B still goes back and pointer/touch also works.
* On the partition-size page Up/Down moves through the rows and the last
  "下一步 / 进入危险确认" list item, A opens the system numeric keyboard
  (`armdeck-osk`) on a partition row to type a value, and Left/Right nudges
  the size by one.  On the confirmation page A opens the system alpha
  keyboard until the serial / ERASE token is valid, then advances.
* Keyboard: arrows, Enter/Space confirm, Esc/Backspace/Back navigate,
  Backspace deletes text while editing.
* Controller positions follow printed labels: Xbox A confirm / B back,
  PlayStation × confirm / ○ back, Switch printed A (right) confirm / printed
  B (bottom) back; D-pad and left stick navigate, Start confirms.  Labels on
  the footer buttons update for PlayStation.

## CLI adapter

All CLI calls live in `src/installer_cli.cpp` and use POSIX fork/exec with
pipes (no blocking of the render loop during `install --json-events`).
`disks` runs unprivileged; `probe`, `plan`, `install` and `verify` are run
through `sudo -n` as the `armdeck`/wheel user (the package installs a
sudoers rule limited to `armdeck-install` and `systemctl reboot`).  If the
GUI itself is root it calls the script directly, so cancellation still
reaches the installer.

## Progress mapping

| event | overall |
|---|---:|
| `step.write-test` start | 5% |
| `step.partition` done | 20% |
| `step.format` done | 30% |
| `progress.copy-system` | `30 + percent * 0.50` (30–80%) |
| `step.customize` start | 84% |
| `step.verify` done | 90% |
| `done` | 100% |

`copy-system` may sit at 100% while the installer verifies ARMDECKSYS
sha256; the GUI never times out.  This mapping follows the task brief; the
CLI document §5.8 mentions 0.55/85%, but the task acceptance uses 0.50.

## Build / test

```sh
# in the repository, using the vendored LVGL next to armdeck-install-gui
cmake -S armdeck-install-gui -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j"$(nproc)"

# run with a mock installer, windowed, no real disks
ARMDECK_INSTALL_BIN=$PWD/armdeck-install-gui/test/mock-armdeck-install \
ARMDECK_INSTALL_NO_SUDO=1 \
ARMDECK_INSTALL_GUI_WINDOWED=1 ./build/armdeck-install-gui
```

Packaging uses `packaging/make-source-tarball.sh`, which includes
`lv_conf.h`, the vendored `third_party/lvgl` tree and the bundled CJK font.

Useful environment variables:

* `ARMDECK_INSTALL_GUI_WINDOWED=1` — run in a 1280×720 window.
* `ARMDECK_INSTALL_GUI_SIZE=WxH` — windowed test size.
* `ARMDECK_INSTALL_GUI_SCREENSHOT=/path.png` — save a PNG after startup.
* `ARMDECK_INSTALL_GUI_FONT=/path/font.ttf` — override the CJK font.
* `ARMDECK_INSTALL_GUI_TEST_KEYS=...` — scripted input for smoke tests.
* `ARMDECK_INSTALL_BIN`, `ARMDECK_INSTALL_NO_SUDO`.

`test/mock-armdeck-install` covers disks/probe/plan/install events and the
`MOCK_INSTALL_FAIL=1` / `MOCK_PROBE_FAIL=1` / `MOCK_SLOW=1` paths.
