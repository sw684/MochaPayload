# MochaPayload for WiiU USB Loader

> [!WARNING]
> **Proof of concept.** The WiiU USB Loader changes in this fork are experimental and provided **as-is, without
> warranty of any kind**, express or implied (see the [LICENSE](LICENSE)). Use them at your own risk, and keep
> backups of your saves.
>
> **AI disclosure:** the WiiU USB Loader changes in this fork were written by an AI (Anthropic's Claude), under the
> direction of and tested by [@sw684](https://github.com/sw684). The original MochaPayload code is by its authors
> (see Credits below).

A fork of [wiiu-env/MochaPayload](https://github.com/wiiu-env/MochaPayload) with the IOS changes needed by
[WiiU USB Loader](https://github.com/sw684/WiiU-USB-Loader), which runs Wii U games from a FAT32 USB drive on Aroma.
Everything stock Mocha does still works; the changes only take effect when the WiiU USB Loader app asks for them.

## Installation

1. Download `MochaPayload-USBLoader-<version>.zip` from the [releases](https://github.com/sw684/MochaPayload/releases).
2. Unzip it to the root of the SD card. This replaces `sd:/wiiu/environments/aroma/modules/setup/00_mocha.rpx`.
3. Power the console fully off and on.

The Aroma Updater puts stock Mocha back; copy this `00_mocha.rpx` again afterwards. See the
[WiiU USB Loader README](https://github.com/sw684/WiiU-USB-Loader#installation) for the full setup.

## Changes from upstream

- A new IPC command (`0xE0`, `IPC_CUSTOM_USBLDR_SET_CODE_DIR`): the app sends the SD folder holding the game's
  code, plus the game's `cos.xml` memory settings and `app.xml` SDK version.
- `source/ios_mcp/source/mcp_loadfile.c`: on the next launch of Daily Log (the host app), MCP loads the `.rpx` and
  `.rpl` files from that SD folder instead, and uses the game's memory settings (max size, code size, codegen
  area, overlay arena).
- `source/ios_kernel/source/instant_patches.c`, `ios_mcp_patches.c`, `mcp_loadfile_asm.s`: a hook after MCP
  prepares the title, to set the game's SDK version over the host's.
- `.github/workflows/build.yml`: builds every push; a `v*` tag publishes a release with the SD card zip.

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