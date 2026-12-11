# CS Fixes — QTR3 fork

A fork of [Garey27/CS_Patches](https://github.com/Garey27/CS_Patches) with a
Linux cross-build and the QTR3 boombox voice patch.

## Upstream fixes (kept)

- Steam avatars smaller than 1024x768
- Unicode console fix
- Colored console say messages
- High quality voice (48 kHz)
- Widescreen resolution fix (correct FOV in non-4:3 resolutions)
- `HUD_GetHullBounds` bugfix

## QTR3 fork additions

- **Linux cross-build**: the project builds with MinGW-w64 i686
  (`./build-all.sh`). MSVC Detours is replaced with a MinHook shim
  (`MiniBase/detours.h`), libao is replaced with WinMM `waveOut`.
- **48 kHz stereo voice mixer**: every incoming `svc_voicedata` packet is
  decoded at 48000 Hz, all 32 client slots are mixed into one stereo
  device and the engine's own voice playback is suppressed. AGC is applied
  only to live players, not to the DJ stream.
- **Boombox**: the server sends `qtr3_boombox <x> <y> <z> <radius> <slotL>
  <slotR>` (or `qtr3_boombox off`) as stufftext. The client plays the
  indicated voice slot(s) at the boombox position: per-ear gain from the
  distance and the view direction, smoothed; a smooth fade in/out; the
  stream is mono by default (one slot, the client pans it between the
  ears), stereo is supported with two slots.
- **Fallbacks** for clients whose stufftext filter drops the command: the
  patch scans the entity list for `qtr3_boombox` and reads the origin from
  the model; if no command ever arrived it pairs the DJ slot by the SteamID
  header of the voice packets.
- **Diagnostics**: `qtr3_boombox_status` prints the build stamp, box
  position, slots, gains, fade and the active cvars.
- **Loader robustness**: the DLL exports the Miles RIB entry points
  (`_RIB_Main@20`, `RIB_Main@20`, `RIB_Main`, plus a 2-arg `@8` stub) and
  pins itself in memory so `mss32.dll` can never unload it under the
  worker thread.

## Install

1. Close CS 1.6.
2. Put `CS_Fixes_qtr3Fork.asi` (the file name can be anything, the `.asi`
   extension is what matters) into the Half-Life folder, next to `hl.exe`.
   Remove old `.asi`/`.mix` files that did the same job (e.g. ExtraMirror)
   if they conflict.
3. Start the game.

The upstream fixes work on any server. The boombox needs the QTR3 server
part (the AMXX boombox plugin and the `djbot` Metamod plugin that stream
the music as HLTV voice data); without it the client patch only applies the
upstream fixes.

## Build from Linux

```bash
sudo apt install g++-mingw-w64-i686 gcc-mingw-w64-i686 binutils-mingw-w64-i686
./build-all.sh
```

Output: `MiniBase/MiniBase.asi` (rename it to `CS_Fixes_qtr3Fork.asi` or any
other `.asi` name).

## Client console

```
qtr3_boombox_status
qtr3_boombox_pan 0.8
qtr3_boombox_volume 0.20
qtr3_boombox_radius 1000
qtr3_boombox_curve 2
qtr3_boombox_maxdb 64
qtr3_boombox_fade 0.7
qtr3_boombox_auto 1
qtr3_boombox_debug 0
```

`qtr3_boombox_volume` also tells the server that the client has this patch
(the server queries it to decide whether a vanilla client may receive the
stream at all).

## Credits

- [Garey27/CS_Patches](https://github.com/Garey27/CS_Patches) — upstream
- [MinHook](https://github.com/TsudaKageyu/minhook) — hooking library
- QTR3 server fork

The upstream repository has no license file; the original copyright
notices are kept. See `README.ru.md` for the detailed Russian notes.
