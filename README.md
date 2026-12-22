# BlanKart-NetEx, what the hell is this?

An experimental fork of **BlanKart** focused on making online racing feel instant and responsive even at higher pings, heavily inspired by [darkplaces](https://github.com/darkplacesengine/darkplaces) netcode to make it work

- It features 100% BLua compability
- Ping tolerance up to 300ms
- New collision system (toggleable)

---

## Contents


- [Introduction & Summary of Changes](#introduction-and-summary-of-changes)
- [Server Commands](#new-commands-and-other-serverclient-commands)
- [Dependencies](#dependencies)
- [Compiling](#compiling)
  - [Linux](#linux-1)
  - [Windows MSYS2](#windows-msys2-1)
- [Compiling (Debug Enabled)](#compilingdebug-enabled)
  - [Linux (Debug Enabled)](#linux-debug-enabled)
  - [Windows MSYS2 (Debug Enabled)](#windows-msys2-debug-enabled)
- [Installing & Running](#installing--running)
- [Disclaimer](#disclaimer)

---

## Introduction and Summary of Changes

In regular BlanKart (and original SRB2Kart), online play uses a classic **lockstep / input-delay** system: every time you steer, drift, or use an item, your game waits for the server to confirm your button press before your kart actually reacts. On a local or very low-ping connection that feels fine, but at medium or high ping your steering and boosts feel heavy and delayed.

In this new netcode, online play instead uses **client-side prediction with smooth server reconciliation**: every time you steer, drift, or boost, your kart reacts immediately on your screen without waiting for the server to answer, while the server still verifies and confirms everything in the background. If the server's official position ever differs slightly from what your game predicted (such as a bump or item hit), your kart smoothly glides into place instead of snapping — keeping controls crisp and responsive even at higher ping (roughly 200–300 ms).

**What changed in this Network Experiment:**

- **Instant controls ("0-ping feel"):** While waiting for the server's reply, your computer immediately drives a private local preview of your kart (a "shadow kart") using the exact same BlanKart physics. Steering, drifting, mini-turbos, dash panels, springs, the camera, and your HUD react right away instead of waiting on your ping.
- **Smooth corrections instead of jarring teleports:** The server is still the official referee so nobody can cheat or desync. Whenever the server confirms an older moment and notices a small difference from your local preview (for example, another racer bumped you or an item hit you), your kart smoothly glides into the official position instead of snapping abruptly.
- **Built-in packet-loss protection & smaller input packets:** Every time your game sends your current button presses to the server, it quietly attaches compressed backup copies of your last couple of inputs (`cl_netrepeatinput`). If Wi-Fi or the internet drops a packet, the server fills in the missing buttons automatically so your kart does not stall or eat your drift.
- **Instant sounds & visual feedback without double audio:** Drift spark chimes, dash/sneaker boosts, spring panel bounces, wall/kart bumps, item boxes, self-used items, item hits, and lap crossings trigger right away on your screen — and the engine automatically mutes the late duplicate sound/effect when the server catches up a split-second later.
- **Nearby racers, hazards & kart effects stay lined up:** Your kart's drift sparks, tire dust, boost flames, and held/orbiting shields move with your predicted kart instead of trailing behind. Nearby rival karts (`cl_movement_extrapplayers`) and thrown items like Orbinauts, Jawz, and Ballhogs (`cl_movement_extrapitems`) are also gently projected forward visually so passing, dodging, and hits match what you see.
- **Tunable online kart bumping (`cl_newcollision` & `cl_newcollision_hardness`):** A new server option (enabled by default) replaces harsh laggy bounce-teleports when two karts rub sides with a clean side-by-side push that feels great with prediction, with `cl_newcollision_hardness` (`0`–`800`, default `400`) to tune push strength from pure pass-through (`0`) and soft nudges (`100`) to classic SRB2Kart feel (`400`) or aggressive bumper-car shoves (`800`).
- **Upgraded ping display & inspection tools:** You can now set `pingmeasurement Both` to see both frame delay and milliseconds (`ms`) on the HUD at the same time, check live netcode stats with `cl_movement_status` or `cl_movement_debug`, and toggle every new netcode feature on or off via console variables (see [servercommands.md](servercommands.md#1-new-netcode-commands--options)).

> **Multiplayer note:** Because this experiment upgrades the network packet format for numbered inputs and server confirmations, players using this build should connect to servers running the same build. Local split-screen falls back cleanly to standard behavior.

---

## New commands and other server/client commands

All of the new commands and existing commands prior the experiment are in [servercommands.md](servercommands.md)

[New Netcode Commands & Options](servercommands.md#1-new-netcode-commands--options)
[BlanKart Unique Commands & Options](servercommands.md#2-blankart-unique-commands--options)
[Original SRB2Kart Commands & Options](servercommands.md#3-original-srb2kart-commands--options)

## Dependencies

> **Compiler requirement:** **MSVC is not supported.** Please use **GCC**, **Clang**, or **Zig** along with **Git** and **CMake 3.14+**.

### Linux

On Linux, CMake uses your system's installed development libraries by default:

- **Build tools:** `git`, `cmake`, `gcc`/`g++` (or `clang`), and `make` (or `ninja`)
- **Required core libraries:**
  - `curl` (libcurl)
  - `zlib`
  - `libpng`
  - `libminiupnpc` (for UPnP port forwarding; can be skipped with `-DSRB2_CONFIG_UPNP=OFF`)
- **Required client libraries (not needed for dedicated server builds):**
  - `SDL3`
  - `libsndfile`
  - `OpenAL-Soft`
  - `libopenmpt`
  - `libgme` (can be skipped with `-DSRB2_CONFIG_USE_GME=OFF`)
- **WebM video recording libraries (client only, enabled by default; skip with `-DSRB2_CONFIG_ENABLE_WEBM_MOVIES=OFF`):**
  - `make` (required even when using another build system if building `libvpx` from source)
  - `nasm` or `yasm` (required when building `libvpx` from source)
  - `libogg`
  - `libvorbis` (with `libvorbisenc`)
  - `libvpx`
  - `libyuv`
  - *(`libwebm` is already bundled under `thirdparty/libwebm`.)*
- **Optional:**
  - `libbacktrace` (for detailed crash backtraces)
  - `ccache` (speeds up rebuilds)

### Windows (MSYS2)

On Windows, CMake automatically downloads and builds most third-party libraries (`SDL3`, `zlib-ng`, `libpng`, `curl`, `OpenMPT`, `libgme`, `OpenAL-Soft`, `miniupnpc`, plus `libogg`, `libvorbis`, `libvpx`, and `libyuv` when WebM recording is enabled) internally (`libwebm` is bundled). You only need an **MSYS2 MinGW64 (or UCRT64)** environment with:

- `git`
- `cmake`
- `make` (MSYS Makefiles)
- MinGW-w64 `gcc` / `g++` (or `clang`)
- `nasm` or `yasm` (client only, when building with WebM recording enabled; skip with `-DSRB2_CONFIG_ENABLE_WEBM_MOVIES=OFF`)
- `libsndfile` (e.g., `mingw-w64-x86_64-libsndfile` or `mingw-w64-ucrt-x86_64-libsndfile`)
- `patch` (MSYS2 `patch` package, used while preparing internal libraries)

---

## Compiling

Use this build for **normal online play and best performance**. It compiles with full optimization (`-O3`), Link-Time Optimization (`LTO`), and **all debug checks, extra logging, and debug-only testing commands turned off** (`_DEBUG`, `ZDEBUG`, `PARANOIA`, `RANGECHECK`, `PACKETDROP`, `MOBJCONSISTANCY`, and `DEVELOP` are all disabled).

### Linux

```bash
git clone --recursive -b rollback-nettest https://github.com/Azur1200/blankart-network-experiment.git
cd blankart-network-experiment
mkdir build
cd build
cmake ..
make -j$(nproc)
```

The compiled executable will be placed in `build/bin/`.

### Windows MSYS2

Open an **MSYS2 MinGW64** (or **UCRT64**) terminal and run:

```bash
git clone --recursive -b rollback-nettest https://github.com/Azur1200/blankart-network-experiment.git
cd blankart-network-experiment
mkdir build
cd build
cmake -G "MSYS Makefiles" .. -DCMAKE_POLICY_VERSION_MINIMUM=3.5
make -j$(nproc)
```

The compiled `.exe` will be placed in `build/bin/`.

> **Note:** If `main.pk3` or other packed asset `.pk3` files give you hash mismatch errors (for example, when packed locally with a different `zlib` implementation), add `-DSRB2_CONFIG_NOVERIFYIWADS=ON` to the `cmake` command above. Make sure both the server and connecting clients still use the same `.pk3` files.

---

## Compiling(Debug Enabled)

Use this build for **testing, crash reporting, and network debugging**. Turning on `SRB2_CONFIG_DEBUGMODE=ON` enables `_DEBUG`, `ZDEBUG` (memory checks), `PARANOIA` & `RANGECHECK` (extra safety assertions), and `PACKETDROP` (unlocking packet-loss simulation commands like `drop` and `droprate`, plus `causecfail` and other debug tools).

- Using `-DCMAKE_BUILD_TYPE=RelWithDebInfo` (shown below) keeps optimization enabled so the game stays smooth and playable while still including debug symbols for crash logs.
- If you plan to step through code line-by-line in `gdb`, replace `RelWithDebInfo` with `-DCMAKE_BUILD_TYPE=Debug` (unoptimized `-O0 -g`, slower in-game).
- Optional extra flags you can add if specifically hunting bugs:
  - `-DSRB2_CONFIG_DEV_BUILD=ON` — enables developer build features (`DEVELOP`).
  - `-DSRB2_CONFIG_MOBJCONSISTANCY=ON` — enables heavy per-object network sync checks (`MOBJCONSISTANCY`); only turn this on when diagnosing desyncs, as it adds network/CPU overhead in busy lobbies.
  - `-DSRB2_CONFIG_NOVERIFYIWADS=ON` — disables startup base-asset hash checks (useful if `main.pk3` or other locally packed asset `.pk3` files keep triggering hash mismatch warnings/errors; server and clients should still use the same `.pk3` files).

### Linux (Debug Enabled)

```bash
git clone --recursive -b rollback-nettest https://github.com/Azur1200/blankart-network-experiment.git
cd blankart-network-experiment
mkdir build-debug
cd build-debug
cmake .. -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSRB2_CONFIG_DEBUGMODE=ON
make -j$(nproc)
```

The compiled executable will be placed in `build-debug/bin/`.

### Windows MSYS2 (Debug Enabled)

Open an **MSYS2 MinGW64** (or **UCRT64**) terminal and run:

```bash
git clone --recursive -b rollback-nettest https://github.com/Azur1200/blankart-network-experiment.git
cd blankart-network-experiment
mkdir build-debug
cd build-debug
cmake -G "MSYS Makefiles" .. -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DCMAKE_BUILD_TYPE=RelWithDebInfo -DSRB2_CONFIG_DEBUGMODE=ON
make -j$(nproc)
```

The compiled `.exe` will be placed in `build-debug/bin/`.

*(Tip: To build a headless **Dedicated Server** instead of a normal client on either OS, add `-DSRB2_CONFIG_DEDICATED=ON` to the `cmake` command above.)*

---

## Installing & Running

1. Obtain or compile a client executable using the steps above.
2. Grab the BlanKart `.pk3` assets from a BlanKart release or build them from the [blankart-assets repository](https://codeberg.org/NepDisk/blankart-assets).
3. Copy your compiled executable and the BlanKart `.pk3` files into a folder containing the [SRB2Kart 1.6 base assets](https://github.com/STJr/Kart-Public/releases/download/v1.6/AssetsLinuxOnly.zip) (such as an existing SRB2Kart install).
4. See [servercommands.md](servercommands.md) for all netcode, BlanKart, and SRB2Kart server/console commands.

---

## Disclaimer

This project is an experimental fork of [BlanKart](https://codeberg.org/NepDisk/blankart) and is in no way affiliated with Kart Krew Dev, Sonic Team Jr., or SEGA. Please report issues specific to this netcode experiment on this repository rather than upstream.
