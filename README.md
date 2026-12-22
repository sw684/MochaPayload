# MochaPayload for WiiU USB Loader

> [!WARNING]
> **Proof of concept: use at your own risk.** The WiiU USB Loader changes in this fork are provided as-is, without
> warranty of any kind (see [LICENSE](LICENSE)), and **no support is provided**. They patch the console's system
> software (IOS) while it runs, so they can crash games or the console, or cause data loss.
> Make backups.
>
> **AI disclosure:** the WiiU USB Loader changes were written by an AI (Anthropic's Claude). The original
> MochaPayload code is by its authors (see Credits below).

A fork of [wiiu-env/MochaPayload](https://github.com/wiiu-env/MochaPayload) with the IOS changes
[WiiU USB Loader](https://github.com/sw684/WiiU-USB-Loader) needs to run Wii U games from a FAT32 USB drive. Stock
Mocha features still work; the changes only take effect when the WiiU USB Loader app asks for them.

## Installation

Unzip `MochaPayload-USBLoader-<version>.zip` from the [releases](https://github.com/sw684/MochaPayload/releases) to
the root of the SD card (it replaces `wiiu/environments/aroma/modules/setup/00_mocha.rpx`), then power the console
fully off and on. The Aroma Updater restores stock Mocha: copy this one back afterwards. Full setup:
[WiiU USB Loader README](https://github.com/sw684/WiiU-USB-Loader#installation).

## Changes from upstream

- New IPC command `0xE0` (`IPC_CUSTOM_USBLDR_SET_CODE_DIR`): the app sends the SD folder with the game's code and
  the game's memory settings (`cos.xml`) and SDK version (`app.xml`).
- New IPC command `0xE1` (`IPC_CUSTOM_USBLDR_SET_CODE_MAP`): the app sends where the code files lie on the FAT32 USB
  drive, and they are read straight from it instead of from the SD card.
- `source/ios_mcp/source/mcp_loadfile.c`: on the next launch of Daily Log, MCP loads the game's `.rpx`/`.rpl` files
  from that folder and applies its memory settings.
- `source/ios_kernel/source/instant_patches.c`, `ios_mcp_patches.c`, `mcp_loadfile_asm.s`: a hook that sets the
  game's SDK version.
- `.github/workflows/build.yml`: builds every push; a `v*` tag publishes a release.

## Building

You need [devkitPro](https://devkitpro.org/wiki/Getting_Started) (including devkitARM, for the IOS parts) and two
libraries built from source.

1. **Install devkitPro.**
   - Windows: run the [devkitPro installer](https://github.com/devkitPro/installer/releases) and select Wii U
     development. Run the commands below in the **devkitPro MSYS2** shell it installs.
   - Linux / macOS: install [devkitPro pacman](https://devkitpro.org/wiki/devkitPro_pacman), use `sudo dkp-pacman`
     where it says `pacman` below, then open a new shell.
2. **Install the packages:**
   ```
   pacman -S --needed git wiiu-dev devkitARM
   ```
3. **Build and install libmocha and libstroopwafel** (not in pacman):
   ```
   git clone --depth 1 https://github.com/wiiu-env/libmocha.git
   git clone --depth 1 https://github.com/StroopwafelCFW/libstroopwafel.git
   (cd libmocha && make && make install)
   (cd libstroopwafel && make && make install)
   ```
   On Linux / macOS, use `sudo -E make install` if `/opt/devkitpro` isn't writable.
4. **Build the payload:**
   ```
   git clone https://github.com/sw684/MochaPayload.git
   cd MochaPayload && make
   ```
   This produces `00_mocha.rpx`.

With Docker instead: `docker build . -t mochapayload-builder`, then
`docker run --rm -v ${PWD}:/project mochapayload-builder make`.

The original README follows.

---

[![CI-Release](https://github.com/wiiu-env/MochaPayload/actions/workflows/ci.yml/badge.svg)](https://github.com/wiiu-env/MochaPayload/actions/workflows/ci.yml)

# MochaPayload - a simple custom firmware
This a version of the [original mocha](https://github.com/dimok789/mocha) to be used with the [EnvironmentLoader](https://github.com/wiiu-env/EnvironmentLoader).

## Usage
([ENVIRONMENT] is a placeholder for the actual environment name.)
1. Place the `00_mocha.rpx` in the `sd:/wiiu/environments/[ENVIRONMENT]/modules/setup` folder and run the [EnvironmentLoader](https://github.com/wiiu-env/EnvironmentLoader).
2. Requires [PayloadFromRPX](https://github.com/wiiu-env/PayloadFromRPX) as `sd:/wiiu/environments/[ENVIRONMENT]/root.rpx` to support returning from the system settings.

## Building

For building you just need [wut](https://github.com/devkitPro/wut/) installed, then use the `make` command.

## Building using the Dockerfile

It's possible to use a docker image for building. This way you don't need anything installed on your host system.

```
# Build docker image (only needed once)
docker build . -t mochapayload-builder

# make 
docker run -it --rm -v ${PWD}:/project mochapayload-builder make

# make clean
docker run -it --rm -v ${PWD}:/project mochapayload-builder make clean
```

## Format the code via docker

`docker run --rm -v ${PWD}:/src ghcr.io/wiiu-env/clang-format:13.0.0-2 -r ./source -i`

## Credits
dimok
Maschell
orboditilt
QuarkTheAwesome
