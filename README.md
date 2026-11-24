# Studio Mixer

A DAW-style mixing console for OBS Studio, shown in OBS as the **Sound Desk**. Every input of your audio interface becomes a track of its own, with effects, sends and outputs. It's a plugin for the official OBS Studio and changes nothing else in OBS.

![The Sound Desk docked in OBS](docs/screenshot.png)

## What it does

- **Audio settings, like a DAW's** (Sound Desk toolbar → the interface's name):
  - **Driver type:**
    - **Windows, shared** works beside your DAW (FL Studio, Ableton…), so both can use the interface at once;
    - **ASIO** is for OBS only, at the lowest latency;
    - **None**.
  - **Audio device:** your interface, listed with its number of inputs.
  - **Input config:** each pair of inputs is one stereo input or two mono inputs.
  - A track for each input, made automatically or with **Make tracks now**.
  - **Listen through:** OBS's monitoring device, or a pair of the interface's own outputs (ASIO, low latency).
- **Tracks from any input:**
  - the interface's inputs (**From: → Ext. In → In 1, In 2, In 3/4…**);
  - any Windows recording device;
  - desktop audio;
  - one app's sound;
  - a test tone.
- **Per track:**
  - a rack of effects: EQ, Compressor, Limiter, Reverb, Delay and Gain, plus **VST 2**, **VST 3** and OBS's own audio filters;
  - then fader, pan, mute, solo;
  - sends to up to 4 returns;
  - routing to the Master or up to 3 more outputs.
- **Outputs** are OBS audio sources (`Sound Desk · Master`, …) in OBS's Audio Mixer. Route them to OBS's tracks like a mic.
- **Feedback and double-sound guards:**
  - it won't Listen into a Desktop Audio capture of the same device;
  - it tells you when OBS already records the interface (it would go out twice), with a button to mute it in OBS.
- Open it from **Tools → Studio Mixer (Sound Desk)** or **Docks → Sound Desk**. Other plugins can open it too (see **For plugin authors** below).

## Presets

Three kinds, each with a **Presets** menu: pick a saved preset to load it, **Save as preset…**, **Remove**, **Open presets folder**.

| Preset | Where | Saves | Loading it |
|---|---|---|---|
| **Effect** | an effect's window (top right), or right-click an effect in the rack | that effect's settings, including a plug-in's own state | changes that effect's values; only presets of the same effect are offered |
| **Effects rack** | the rack's heading (**Effects · Track 1**) | every effect on the strip, in order, with on/off | replaces the strip's effects (it asks first) |
| **Desk** | the Sound Desk toolbar, **Desk presets** | the whole desk: tracks, returns and outs, names, colours, inputs, faders, pan, sends, routing, every rack | replaces the whole desk (it asks first). The outs stay the same sources in OBS's Audio Mixer, so their OBS filters, volume, tracks and monitoring are kept. The sound stops for a moment, so load it between services. |

Presets are JSON files in OBS's settings folder, so they survive reinstalls and uninstalls:

```
%APPDATA%\obs-studio\plugin_config\studio-mixer\presets\
    effects\<effect>\<name>.json    racks\<name>.json    desks\<name>.json
```

To use them on another PC, copy the files into the same folders there. A desk preset keeps its inputs. An input that isn't on the other PC shows as not connected until you pick another. Interface inputs (**In 1**, **In 2**…) use whichever interface Audio settings has. Effects that aren't installed there (a VST plug-in, say) are left out, and the message names them.

**Remote control:** obs-websocket requests to the vendor `studio-mixer` (`GetDesk`, `SetDesk`, `SavePreset`, `LoadPreset`, `ListPresets`, `RemovePreset`, `SetParam`, `SetStrip`). Stream Deck and similar tools can load presets this way. `tests/run-tests.ps1` uses them to test the plugin.

## First start and ASIO

On first start the console picks the interface it finds (the first recording device with more than two inputs, Windows shared) and makes a track for each input. If OBS already records that interface (often Mic/Aux), it doesn't make the tracks. The status line says why.

**ASIO notes:**
- OBS loads one ASIO driver at a time.
- Most drivers let only one program use the interface: while your DAW holds it, OBS can't, and the console says so.
- ASIO4ALL may be set to the laptop's own mic: the status line tells you when the interface has more inputs than the driver gives. Then:
  - turn the interface on in ASIO4ALL's settings;
  - or install the maker's own ASIO driver;
  - or use Windows, shared.

## Install

1. You need OBS Studio 31.1 or newer, from [obsproject.com](https://obsproject.com) or Steam. It's tested on 32.2.2.
2. Close OBS.
3. Download `StudioMixer-Setup-<version>.exe` from [Releases](https://github.com/flyhighbarney/church-studio-mixing-console/releases) and run it. Windows asks for admin rights, because the plugin goes to `C:\ProgramData\obs-studio\plugins\studio-mixer`.
4. Start OBS and open the Sound Desk.

Uninstall it from Settings → Apps. Versions 1.0 and 1.1 were called "Church Studio Mixing Console": the new setup upgrades them in place, and the desk and presets are kept.

**Without the installer** (a portable OBS, or if you'd rather copy files): download `StudioMixer-<version>-windows-x64.zip` from the same release and follow `INSTALL.txt` inside it.

- **Not supported:**
  - the ARM64 build of OBS (setup refuses it; the x64 OBS on an ARM PC works).
- **Unattended installs:** `/VERYSILENT /SUPPRESSMSGBOXES` installs even when OBS isn't there yet. `/NOOBSCHECK` skips the OBS check entirely.

## For plugin authors

Other OBS plugins can drive the Sound Desk through procs on OBS's global proc handler (`obs_get_proc_handler()`):

| Proc | Does |
|---|---|
| `studio_mixer_set_open(in bool open)` | shows or hides the Sound Desk |
| `studio_mixer_is_open(out bool open)` | whether it is shown |
| `studio_mixer_ensure_running()` | starts the desk without showing it |
| `studio_mixer_listen(in ptr source, in bool on, out bool listening)` | Listen (headphones) on a Sound Desk output |
| `studio_mixer_is_listening(in ptr source, out bool known, out bool listening)` | whether it is listened to |

Its outputs are OBS sources of the kind `studio_mixer_out`.

## Build

Windows, Visual Studio 2022 or newer, CMake 3.28 or newer. Based on [obs-plugintemplate](https://github.com/obsproject/obs-plugintemplate). The first configure downloads these into `.deps` and `build_x64`:
- OBS sources, obs-deps and Qt;
- Steinberg's VST 3 SDK 3.8.1 (MIT);
- the ASIO SDK 2.3.4, from download.steinberg.net, SHA-256 checked.

```
cmake --preset windows-x64
cmake --build --preset windows-x64 --config Release
```

To make the installer (needs Inno Setup 6), run `installer\build.ps1`. It writes the installer, the manual-install zip, a source zip and `SHA256SUMS.txt` to `installer\output\`.

To test it, run `tests\run-tests.ps1` with OBS closed. It copies the installed OBS into a temporary folder, installs the plugin there with the real setup, and checks:
- install, upgrade and uninstall;
- loading, clean closes and memory leaks;
- the audio path, against exact levels;
- effect, rack and desk presets;
- bad preset files;
- a restart.

Your own OBS and settings are never used.

## Licence

- The plugin's own code is GPL-2.0-or-later (`LICENSE`). Built with the ASIO SDK, which it uses under its GPLv3 option, the plugin as a whole is **GPLv3** (`LICENSE-GPL-3.0.txt`).
- The VST 3 SDK is MIT.
- The Onest font is under the SIL Open Font Licence (`data/fonts/Onest-OFL.txt`).
- ASIO is a trademark and software of Steinberg Media Technologies GmbH. VST is a registered trademark of Steinberg Media Technologies GmbH.
- Not affiliated with or endorsed by the OBS Project. OBS and OBS Studio are trademarks of Lain Bailey.
