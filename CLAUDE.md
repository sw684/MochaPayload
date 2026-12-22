# CLAUDE.md: MochaPayload fork for WiiU USB Loader

Notes for Claude Code (and humans) working on this repo. It is a fork of wiiu-env/MochaPayload with a few additions for WiiU USB Loader; everything else is upstream code.

## The project is three repos

| Part | Repo | Output | Installed at |
|---|---|---|---|
| App | sw684/WiiU-USB-Loader | `WiiUUSBLoader.wuhb` | `sd:/wiiu/apps/` |
| Plugin | sw684/WiiU-USB-Loader-Plugin | `WiiUUSBLoader.wps` | `sd:/wiiu/environments/aroma/plugins/` |
| Mocha fork (this repo) | sw684/MochaPayload | `00_mocha.rpx` | `sd:/wiiu/environments/aroma/modules/setup/` |

The app runs games in place of Daily Log. This fork is what makes Daily Log's process load the game's code. See the app repo's CLAUDE.md for the full launch sequence. Keep release tags the same as the other two repos.

## What the fork adds

Only additions; no upstream behaviour is removed. Search for `WiiU USB Loader` to find every change.

- `source/ios_mcp/source/mcp_loadfile.c`: IPC command `0xE0` (ioctl 100). The app sends a code folder (relative to the SD root), the game's `.rpx` name and, optionally, the game's cos.xml memory values (magic `COS1`; `0xFFFFFFFF` means keep the host's value).
  - For the next app only, the host's main RPX (`safe.rpx`) is served as the game's `.rpx` from that folder, and the process's own `.rpl` files too (system `.rpl` files are found earlier and are not affected). The setting survives the whole next app and is cleared when the app after it starts.
  - The process gets the game's memory layout instead of the homebrew boost (DK Tropical Freeze and MK8 ran out of memory without it).
- Same file: IPC command `0xE1`, sent before `0xE0`. A map of the code files on the FAT32 USB drive (device, sector size, files, runs of sectors; magic `MAP1`), so they're read with raw sector reads instead of from the SD card. IOSU can't mount that drive itself. The reply has a checksum per file, which the app compares with its own reads. `0xE0` with the folder `@usb` then uses the map; with any other folder the map is dropped. Raw reads work while the plugin has the drive open too.
  - MCP's code space is nearly full: `link.ld` allows 0x9F00 bytes of `.text`.
- `source/ios_mcp/source/mcp_loadfile_asm.s`, `source/ios_kernel/source/instant_patches.c`, `ios_mcp_patches.c`: MCP sets the SDK version from the host's app.xml after reading cos.xml, so a value set earlier is lost. A branch at `0x0501de6a` wraps the last call of that routine and sets the game's SDK version afterwards.
- `.github/workflows/build.yml`: builds and releases `00_mocha.rpx` (replaces upstream's CI files).

Addresses are for the IOS-MCP of the current Wii U firmware (5.5.x), like upstream's patches.

## Build

```
make            # devkitPro with wiiu-dev and devkitARM, plus libmocha and libstroopwafel installed
```
libmocha (github.com/wiiu-env/libmocha) and libstroopwafel (github.com/StroopwafelCFW/libstroopwafel) are built from source with `make && make install`; libstroopwafel installs into `$DEVKITPRO/wut/usr`, which the Makefile already searches. Don't override `LIBDIRS` on the command line: it leaks into the IOS sub-makes and breaks them. On Windows run it from devkitPro's MSYS2 shell. Docker: see README.

A build from a different toolchain version won't be byte-identical to the release; that is expected.

## Testing on a console

- **This patches IOS. A bad build can stop Aroma from booting.** Ask the person testing before replacing `00_mocha.rpx` on their SD card, and have them keep the stock one so they can put it back from a PC.
- Install over FTP (ftpiiu, port 21, SD card at `/fs/vol/external01/`) from the Wii U Menu, then power the console fully off and on.
- The Aroma Updater restores stock Mocha: copy the fork's file back afterwards.
- Logs: the console's OSReport log comes over TCP 7965. Receive it with `tools/tcplog.py` from the app repo (sw684/WiiU-USB-Loader; Python 3, standard library only; its CLAUDE.md explains how to turn the log on). The first time the app talks to it, the fork logs `[usbloadiine] Mocha fork active`, which proves it is the one running. `tcp_log_server.py` is upstream's receiver for the IOS log.
- Test with the app and plugin installed: launch a game, quit, launch a second game, and check that an ordinary Daily Log start still runs Daily Log.

## Rules

- Keep changes small and marked, so the fork can be rebased onto upstream.
- Warning text: proof of concept, no warranty, no support, can crash games or the console or cause data loss. Keep it in the README; release notes don't repeat it.
