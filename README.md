# Studio Mixer

**A real mixing desk inside OBS Studio, with an Autopilot that mixes your band for you.** Free and open source, for Windows.

Studio Mixer adds the **Sound Desk** to OBS: every input of your audio interface becomes a track, with effects, faders, sends and outputs, like a small DAW mixer. Label your tracks, press **Autopilot**, and it gain-stages the band, builds an effects rack for every voice and instrument, balances the mix and keeps the stream at YouTube's loudness. It was made for small churches, where one volunteer runs the sound on Sunday.

[![Watch the 72-second film: real church audio, before and after Autopilot](docs/promo-poster.jpg)](https://github.com/flyhighbarney/studio-mixer/releases/download/v1.3.0/sound-desk-promo.mp4)

*Watch the 72-second film. Every screen in it is the real software, and every sound is a real church service recording, before and after one Autopilot run.*

## Install in three steps

1. **Get OBS Studio** (free) from [obsproject.com](https://obsproject.com/download) or Steam, if you don't have it. Studio Mixer works with OBS 31.1 or newer and is tested on **OBS 32.2.2 and 33.0.3**.
2. **Close OBS**, then download **`StudioMixer-Setup-1.3.1.exe`** from [Releases](https://github.com/flyhighbarney/studio-mixer/releases/latest) and run it. Windows asks for admin rights, because OBS plugins live in `C:\ProgramData\obs-studio\plugins`. If OBS isn't installed yet, the setup says so and offers the download page.
3. **Start OBS** and open **Tools → Studio Mixer (Sound Desk)**.

That's all. Auto Mix's Python and its maths libraries come inside the setup, so there is nothing else to install.

To remove it: Settings → Apps → Studio Mixer. Your presets stay in `%APPDATA%\obs-studio\plugin_config\studio-mixer\`.

**Portable OBS, or prefer copying files?** Download `StudioMixer-1.3.1-windows-x64.zip` from the same release and follow `INSTALL.txt` inside.

## Your first two minutes

1. **Pick your interface.** In the Sound Desk toolbar, open the audio settings (it shows your interface's name, or "Audio settings"). Choose **Windows, shared** (works beside a DAW) or **ASIO** (lowest latency, OBS only). A track appears for each input.
2. **Label every track.** Click the icon on a strip (Lead vocal, BGV, Acoustic guitar, Kick, Piano…). Names like "Kick" or "Keys" are recognised: click the tick to accept the suggestion. Labels tell Auto Mix what each track is. A track with no label is left alone.
3. **Turn on OBS's WebSocket server**, once. Auto Mix talks to the desk through it. If it's off, the desk says so and shows a **Turn it on…** button that opens OBS's WebSocket Server Settings: tick *Enable WebSocket server*, click OK.
4. **Press Autopilot** while the band plays (or play a recording through **Stems…**). It listens for about a minute, then sets the desk up. Your stream's audio comes from **Sound Desk · Master** in OBS's Audio Mixer.

## What Auto Mix does

The section bar has an **Auto** switch with three positions:

| | What it does |
|---|---|
| **Off** | Your faders are all yours. |
| **Copilot** | The assistant next to you. It catches a sudden jump (a shout, a dropped mic), lifts a voice that is alone (a prayer, an announcement) to the lead's level, and gives the level back to your fader. It never mixes. |
| **Autopilot** | The sound engineer. On a desk with no effects yet, it **sets the desk up**: every track gain-staged on its loud part, kick and bass set to peak together at −6 dBFS, a starting rack for each part (EQ, compressor, de-esser, saturation, air, as each needs), shared vocal reverbs, a place in the stereo for every part, and the Master with a glue compressor and a limiter at −3 dBFS, aimed at −14 LUFS. Then it **holds the mix** with small, slow moves while the service goes on. |

The rules it follows, with the reason and source of each, are in [docs/MIXING_RULES.md](docs/MIXING_RULES.md). Other guarantees:

- **Every move is visible.** Auto's own gain shows under each fader (A+1.5, A−2.4); your faders never move under you.
- **You win.** Pull a fader down and it becomes Auto's ceiling until you push it back up.
- **Live-safe.** While OBS is streaming *or recording*, Autopilot never adds or removes effects: it only rides levels. Set the desk up at soundcheck, before you go live.
- **Undo.** Every Auto change is listed in the activity list and can be undone.
- **Styles.** Church acoustic (the default), Modern worship, Gospel acoustic, Church rock, Rock, Pop, Indie. Each style sets the balance, compression, reverb and tone Auto aims for ([docs/STYLES.md](docs/STYLES.md)). You can also teach it a mix you like.

## Everything else on the desk

- **Audio settings, like a DAW's:**
  - **Driver type:** **Windows, shared** works beside your DAW (FL Studio, Ableton…), so both can use the interface at once; **ASIO** is for OBS only, at the lowest latency; or **None**.
  - **Audio device:** your interface, listed with its number of inputs.
  - **Input config:** each pair of inputs is one stereo input or two mono inputs.
  - **Listen through:** OBS's monitoring device, or a pair of the interface's own outputs (ASIO, low latency).
- **Tracks from any input:** the interface's inputs (**From: → Ext. In → In 1, In 2, In 3/4…**), any Windows recording device, desktop audio, one app's sound, a test tone, or **Stems…** (WAV files that play in sync, to rehearse or demonstrate without the band).
- **Per track:** a rack of up to 16 effects, then fader, pan, mute, solo, sends to up to 4 returns, and routing to the Master or up to 3 more outputs.
- **Built-in effects:** EQ (8 bands, Analog character), Compressor (Clean, VCA bus, FET, Opto, Vari-mu), Limiter (true peak), Reverb (Room, Hall, Plate, Chamber, Drum), Delay (Digital, Tape), Gain, Air, Saturation, Dynamic EQ, De-esser, Gate, Imager, Resonance (turns ringing peaks down as they happen), Tape and Denoise. Plus **VST 2**, **VST 3** and OBS's own audio filters.
- **DCAs:** made by themselves from the labels (Vocals, BGV, Instruments, Drums, Bass, Guitars, Keyboard, Keys). A DCA fader adds to its tracks without moving them; its mute mutes them all.
- **Outputs** are OBS audio sources (`Sound Desk · Master`, …) in OBS's Audio Mixer. Route them to OBS's tracks like a mic.
- **Guards:** it won't Listen into a Desktop Audio capture of the same device, and it tells you when OBS already records the interface (it would go out twice), with a button to mute it in OBS.
- **Sizes and views:** Small, Compact or Expanded strips; Tracks, DCAs or Returns; the Effects panel beside the strips. Open the desk from **Tools → Studio Mixer (Sound Desk)** or **Docks → Sound Desk**.

## Presets

Three kinds, each with a **Presets** menu: pick a saved preset to load it, **Save as preset…**, **Remove**, **Open presets folder**.

| Preset | Where | Saves | Loading it |
|---|---|---|---|
| **Effect** | an effect's window (top right), or right-click an effect in the rack | that effect's settings, including a plug-in's own state | changes that effect's values; only presets of the same effect are offered |
| **Effects rack** | the rack's heading (**Effects · Track 1**) | every effect on the strip, in order, with on/off | replaces the strip's effects (it asks first) |
| **Desk** | the Sound Desk toolbar, **Desk presets** | the whole desk: tracks, returns and outs, names, labels, colours, inputs, faders, pan, sends, routing, every rack | replaces the whole desk (it asks first). The outs stay the same sources in OBS's Audio Mixer, so their OBS filters, volume, tracks and monitoring are kept. The sound stops for a moment, so load it between services. |

A labelled track can also **remember your sound**: right-click it, *Remember my sound for Lead vocal*, and every track you label Lead vocal starts from that rack.

Presets are JSON files in OBS's settings folder, so they survive reinstalls and uninstalls:

```
%APPDATA%\obs-studio\plugin_config\studio-mixer\presets\
    effects\<effect>\<name>.json    racks\<name>.json    desks\<name>.json
```

To use them on another PC, copy the files into the same folders there. An input that isn't on the other PC shows as not connected until you pick another. Effects that aren't installed there (a VST plug-in, say) are left out, and the message names them.

## First start and ASIO

On first start the desk picks the interface it finds (the first recording device with more than two inputs, Windows shared) and makes a track for each input. If OBS already records that interface (often Mic/Aux), it doesn't make the tracks, and the status line says why.

- OBS loads one ASIO driver at a time.
- Most drivers let only one program use the interface: while your DAW holds it, OBS can't, and the desk says so.
- ASIO4ALL may be set to the laptop's own mic: the status line tells you when the interface has more inputs than the driver gives. Turn the interface on in ASIO4ALL's settings, install the maker's own ASIO driver, or use Windows, shared.

## Questions

- **Does it change my OBS?** No. It adds the Sound Desk and its outputs; OBS's own mixer, scenes and settings are untouched. Uninstalling removes the plugin and keeps your presets.
- **Do I need Python?** No, the setup brings its own (Python 3.12 with numpy and scipy, inside the plugin folder). If you'd rather use your own, set `AutomixPython` under `[StudioMixer]` in OBS's `user.ini`.
- **Mac or Linux?** Not yet: Windows x64 only. The ARM64 build of OBS isn't supported (the x64 OBS on an ARM PC works).
- **Unattended installs:** `/VERYSILENT /SUPPRESSMSGBOXES` installs even when OBS isn't there yet; `/NOOBSCHECK` skips the OBS check.
- **Versions 1.0 and 1.1** were called "Church Studio Mixing Console": the setup upgrades them in place, and the desk and presets are kept.

## For developers

**Remote control:** obs-websocket requests to the vendor `studio-mixer`: `GetDesk`, `SetDesk`, `SavePreset`, `LoadPreset`, `ListPresets`, `RemovePreset`, `SetParam`, `SetParams`, `SetStrip` (also a track's `role` and a strip's `name`), `AddDevice`, `RemoveDevice`, `MoveDevice`, `AddReturn`, `GetAnalysis`, `SetDca`, `LoadStems`, `Stems`, and the run requests Auto Mix uses (`BeginRun`, `Heartbeat`, `ApplyPlan`, `EndRun`, `Undo`, `GetUndo`, `SetCopilot`, `GetCopilot`, `CaptureTracks`). Stream Deck and similar tools can load presets this way.

**The Analyzer** measures each track before its effects (a 1/6-octave spectrum, BS.1770 loudness, peak, a long average while it plays) and each output after its rack. It runs only while something asks, through `GetAnalysis`.

**Auto Mix** is Python in [tools/automix](tools/automix/README.md), installed beside the plugin as `data/automix`. The design is in [docs/AUTO_MIX_DESIGN.md](docs/AUTO_MIX_DESIGN.md).

**Procs** other OBS plugins can call on OBS's global proc handler (`obs_get_proc_handler()`):

| Proc | Does |
|---|---|
| `studio_mixer_set_open(in bool open)` | shows or hides the Sound Desk |
| `studio_mixer_is_open(out bool open)` | whether it is shown |
| `studio_mixer_ensure_running()` | starts the desk without showing it |
| `studio_mixer_listen(in ptr source, in bool on, out bool listening)` | Listen (headphones) on a Sound Desk output |
| `studio_mixer_is_listening(in ptr source, out bool known, out bool listening)` | whether it is listened to |

Its outputs are OBS sources of the kind `studio_mixer_out`.

### Build

Windows, Visual Studio 2022 or newer, CMake 3.28 or newer. Based on [obs-plugintemplate](https://github.com/obsproject/obs-plugintemplate). The first configure downloads OBS sources, obs-deps and Qt, Steinberg's VST 3 SDK 3.8.1 (MIT) and the ASIO SDK 2.3.4 (SHA-256 checked) into `.deps` and `build_x64`.

```
cmake --preset windows-x64
cmake --build --preset windows-x64 --config Release
```

`installer\build.ps1` (needs Inno Setup 6 and Python 3.12) makes the setup, the manual-install zip, a source zip and `SHA256SUMS.txt` in `installer\output\`. It fetches the official Python 3.12.10 embeddable package and the numpy and scipy wheels once into `installer\vendor\` and checks them against the hashes pinned in `installer\stage-python.py`.

### Tests

- `tests\run-tests.ps1 -Setup <setup.exe> [-ObsDir <an OBS folder>]`, with OBS closed: copies OBS into a temporary folder, installs the plugin there with the real setup, and checks install, upgrade and uninstall, loading, clean closes and memory leaks, the audio path against exact levels, presets, bad files, Auto Mix, DCAs and a restart. Your own OBS and settings are never used. 1.3.1: 54 passed, 0 failed, 2 skipped on OBS 32.2.2 and on 33.0.3.
- `bash tests/dsp/build.sh`, then `dsp-test.exe`: every effect offline.
- `python tools/automix/test_*.py`: the Auto Mix tools against a simulated desk.

## Licence

- **Studio Mixer's own code is GPL-2.0-or-later (`LICENSE`); built with the ASIO SDK, the plugin you install is GPLv3 (`LICENSE-GPL-3.0.txt`).** GitHub shows GPL-2.0 because it reads only `LICENSE`.
- The setup includes Python 3.12 (PSF License), numpy and scipy (BSD 3-Clause); each keeps its licence files inside `data/python`.
- The VST 3 SDK is MIT. The Onest font is under the SIL Open Font Licence (`data/fonts/Onest-OFL.txt`).
- The effects are original designs from published DSP; no code from any commercial plug-in.
- The promo film's illustrations are [Ouch! illustrations by Icons8](https://icons8.com/illustrations).
- ASIO is a trademark and software of Steinberg Media Technologies GmbH. VST is a registered trademark of Steinberg Media Technologies GmbH.
- Not affiliated with or endorsed by the OBS Project. OBS and OBS Studio are trademarks of Lain Bailey.
