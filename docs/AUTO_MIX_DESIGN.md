# Auto Mix: design (draft, 2026-11-24)

A helper that listens to each Sound Desk track and mixes it from presets you design: it puts in the EQ, Compressor, Limiter and a reverb send, then keeps the tone and the balance close to what each preset's graph asks for.

Status (2026-11-24): the EQ part is built as **Auto EQ** (`tools/automix/`, rules from the Sweetwater cheat sheets in `rules.json`), with track roles and the Analyzer in the plugin (1.3.0, unreleased). Fader balance, speech gain sharing, the compressor threshold and continuous mode are still design only.

## 1. Is it possible?

Yes. Each part is a known, published technique:

| Part | Known method | Where it comes from |
|---|---|---|
| Level balance between tracks | Loudness-based faders: move each fader so the track's short-term loudness sits at a set offset from an anchor track | Automatic mixing research (Perez Gonzalez and Reiss; De Man, Stables and Reiss, *Intelligent Music Production*, 2019) |
| Several speech mics (pastor, readers, announcements) | Gain sharing: each mic's gain falls by the dB difference between its level and the sum of all the mics, so the total stays the same and nobody is gated | Dugan automixer (1976 patent); built into Yamaha, Biamp and Shure desks |
| Tone (EQ) | Target-curve matching: measure the track's average spectrum, take the difference from the target curve, and fit EQ band gains to it | iZotope Neutron's Mix Assistant and sonible smart:EQ work this way; Barchiesi and Reiss (DAFx 2009) |
| Compressor | Set the threshold from the track's measured level so that the loud parts get the preset's gain reduction | Rule-based systems (De Man and Reiss 2013) |
| Limiter | A fixed ceiling from the preset (−1 dBTP on the Master). Nothing needs to adapt. | Standard practice |

What it can't do: fix a bad mic position, feedback or a bad source, or know what the music should feel like. It gives a consistent, sensible mix that a volunteer can trust; a good engineer will still beat it.

## 2. What "the icon" does

Each track gets an **icon**: a role such as Speech, Lead vocal, Choir, Keys, Guitar, Bass, Drums, Playback or Room. The icon picks the track's **role preset**. You choose the icon, so it's always right, even with bleed from other instruments. An optional classifier (YAMNet, PANNs) can *suggest* an icon, but on live mics full of bleed these models make mistakes, so they only suggest.

## 3. A role preset (what you design)

A JSON file per role, in `plugin_config/studio-mixer/automix/roles/`:

```json
{
  "role": "lead-vocal",
  "icon": "mic-vocal",
  "rack": ["eq8", "compressor", "limiter"],
  "target_curve": [[80, -18], [150, -6], [300, 0], [1000, 0], [3000, 1.5], [8000, -2], [14000, -8]],
  "eq": { "bands_hz": [100, 250, 500, 1200, 3000, 6000, 10000], "max_boost_db": 4, "max_cut_db": 8,
          "hpf_hz": 90, "speed_db_per_s": 0.5 },
  "compressor": { "ratio": 3, "attack_ms": 10, "release_ms": 120, "target_gr_db": 4 },
  "limiter": { "ceiling_db": -1 },
  "reverb_send_db": -14,
  "level": { "offset_lu": 0, "max_fader_db": 6, "min_fader_db": -30, "speed_db_per_s": 1.0 },
  "speech_group": false
}
```

- **`target_curve`** is the pre-decided graph: frequency against relative level, drawn as points and joined smoothly. You can also make one from a recording you like, the way Neutron's target library does ("make a target from this file").
- **`level.offset_lu`** is where the track sits against the anchor track (the lead vocal or the pastor = 0). Keys at −6 means 6 LU under the vocal.
- A **mix preset** says which track is the anchor, the Master's target loudness (−14 LUFS for YouTube) and its limiter ceiling.

## 4. How it is split, and why (the "faster" question)

```
  audio interface ─► Studio Mixer plugin (C++, inside OBS)
                       ├─ the tracks' audio and effects (already there)
                       └─ NEW Analyzer: per track, 10 times a second
                            1/3-octave spectrum, short-term loudness (LUFS),
                            peak, "is it active?"
                                 │  obs-websocket (vendor studio-mixer)
                                 ▼
                     Auto Mix script (Python, outside OBS)
                       reads GetAnalysis ─► rules ─► SetParam / SetStrip / SetDesk
```

- **The sound never goes through Python.** Measuring has to look at every sample, so it lives in C++ in the plugin, which already has the audio (an FFT per track every 100 ms costs well under 1% of one core). Python would need its own copy of the audio, and ASIO lets only one program open the interface.
- **The decisions are slow** (a few per second, with moves of at most a dB a second), so Python is plenty fast for them. It is quick to change and easy to experiment with. It talks through obs-websocket, which the mixer already answers (`GetDesk`, `SetDesk`, `SetParam`, `SetStrip`, presets).
- Once the rules settle, the same loop can move into the plugin as an **Auto** button, so nothing outside OBS is needed. C++ there is "faster" only in the sense of one less moving part.

## 5. The loop (2 to 10 times a second)

1. **Listen** (a soundcheck, or the first minute): while a track is active (above its gate), average its spectrum and loudness. Nothing changes until there are about 10 seconds of active sound, the way smart:EQ waits for 6 seconds.
2. **Rack:** if the track's rack lacks the preset's devices, put them in once (one `SetDesk` or rack-preset load, between songs, because a desk load briefly stops the sound).
3. **EQ:** difference = target curve − measured spectrum, both set to the same loudness, smoothed over 1/3 octave. Fit the EQ Eight band gains to it by least squares, clamp them to the preset's limits, and move each band at most `speed_db_per_s`.
4. **Compressor:** threshold = the level of the loud parts (95th percentile of short-term level) minus what gives `target_gr_db` at the preset's ratio. Ratio, attack and release come straight from the preset.
5. **Faders:** for each active track, error = (track loudness − anchor loudness) − `offset_lu`. Move the fader against the error, with a ±1 LU dead band and the speed limit. **A track that is silent is held, never pushed up** (the classic auto-mix mistake that raises a mic until it rings).
6. **Speech mics** (`speech_group: true`): Dugan gain sharing between them, every 20 ms, inside the plugin (it must be quick and smooth).
7. **Master:** the limiter at −1 dBTP; the Master fader moves slowly toward the mix preset's integrated loudness.

## 6. Safety

- **Hands win:** touching a fader, EQ or compressor on the desk freezes Auto Mix for that track until you hand it back.
- **Freeze** for the whole desk (a button and a websocket request), for example during the sermon or a quiet moment.
- **Suggest-only mode:** it shows what it would change and changes nothing. Use this first.
- Every limit is in the preset: the most boost and cut, the speeds and the fader range.
- A log of every change it made, so a mix can be checked afterwards.
- It sets the **stream mix only**. If the same desk also feeds the room speakers, the boost limits must stay small (feedback).

## 7. Build order

| Step | What | Where | Size |
|---|---|---|---|
| 1 | Track icon and role in the desk (saved in desk presets); the Analyzer; `GetAnalysis` and `SetAuto` / freeze requests | plugin (C++) | medium |
| 2 | Python script: read presets, fader balance, suggest-only mode, log | `tools/automix/` | small |
| 3 | Auto EQ fit and the compressor threshold | Python | medium |
| 4 | Speech gain sharing | plugin (C++) | small |
| 5 | Preset editor: draw the target curve, make one from a recording | HTML page or plugin window | medium |
| 6 | Move the loop into the plugin as an Auto button; optional icon suggestions from a classifier | plugin | medium |

Steps 1 and 2 already give automatic balance in suggest-only mode, which is the quickest way to see whether it helps.

## 8. Tests

The test kit (`tests/run-tests.ps1`) already drives the desk through obs-websocket and measures OBS's meters. New cases: test tones and pink noise with known spectra (the EQ fit must land within ±1 dB of the target), a silent track never moves, two speech mics share gain (the total stays within 1 dB), and touching a control freezes Auto Mix for that track.

## 9. Automating it all: scenarios, the rule profile, learning from tweaks (2026-11-24)

The owner's tweaks so far, in order, are the rule foundation (`tools/automix/mixrules.py`):
- **Corridors:** every part, each bus and the master stays between a lower and an upper line.
- **Leads:** the loudest singer leads (two can lead); leads are centred.
- **Groups:** the BGV group and the band each sit a set amount under the lead. First 5 under; then, by ear, the lead came down, so level with the lead. BGVs stand with the band.
- **Inside the band:** drums and bass, then the keys 1–2 dB under them, then the guitars.
- **Kick and bass:** the kick punches first; the bass ducks after it.
- **Panning:** decided by how many instruments there are (50% at most with three or fewer), BGVs spread for width, stereo sources kept stereo.
- **Never cut:** a part's home or the low end's punch.

Making that run by itself takes four pieces.

### 9.1 Scenarios: the rules depend on what is on stage

A **scenario** is detected, not chosen. Each one carries its own parameter set in one **profile** file (`profiles/<church>.json`), so a tweak changes a number, not code:

| Scenario | How it is recognised | What changes |
|---|---|---|
| **Full band** (more than 3 instruments, kick and bass) | the roles of the tracks that are playing | BGV group under the lead, band 2 under the BGVs; pans out to 60%; kick-bass ducking on |
| **Small band** (3 instruments or fewer) | the same | BGVs stand with the band; pans at most 50%; BGVs spread wider for width |
| **One lead / two leads** | the singing-level rule (9.2) | one or two centred voices; the other singers become the BGV group |
| **Speech** (sermon, announcements, prayer) | a voice with speech rhythm and no music playing, or the OBS scene ("Sermon") | the talker is the only lead; music under it (−15 LU) or off; no reverb on the voice |
| **Worship under speech** (pad under prayer) | speech and soft keys together | keys −12 LU under the voice, low-mid dip in the keys where the voice lives |
| **Instrumental** (walk-in, offering) | no singing for 20 s | the band's own balance; the lead's level becomes the band's reference |

Scenarios change during a service. A change needs 4–8 seconds of agreement (hysteresis), and levels then move at most 1–2 dB a second. OBS scene changes are a strong hint: the app already knows when "Sermon" goes live.

### 9.2 Soundcheck: what makes the detection honest

"The loudest singer leads" only works when a louder level means singing louder, not a hotter preamp. On one recorded service, three singers measured within 1.3 dB because the mics weren't trimmed alike. A 2-minute **soundcheck routine** on the Sound Desk fixes that:

1. **Each singer sings one line alone.** The desk sets their trim so that singing at the same effort reads the same level, and stores that singer's voice (their own corridor). This becomes the people library (each regular singer's own voice).
2. **Each instrument plays alone.** Trim, its own sound, and whether it is stereo (two inputs).
3. **The whole band plays 30 seconds.** Bleed per mic, so singing can be told apart from bleed later.

### 9.3 The live loop (in the Sound Desk)

The Analyzer is already in the plugin (`GetAnalysis`). The loop:
1. **Every 0.5 s:** read the Analyzer.
2. **Find the scenario** and who is singing.
3. **Work out the targets:** group levels, each track's corridor, pans.
4. **Move faders and EQ bands slowly** toward them, through the same requests (`SetStrip`, `SetParam`, `AddDevice`).

The guards from section 6 still apply:
- **hands win:** a control you touch freezes Auto Mix for that track;
- **Freeze** for the whole desk;
- **never push up a mic that isn't singing;**
- **limits on boosts** and on how fast anything moves.

The plugin still needs:
- **a ducking device** (the kick-bass sidechain);
- **group buses** (outs used as the vocal bus and the music bus);
- **the soundcheck page;**
- **the loop**, first in Python beside OBS, later inside the plugin as an Auto button.

### 9.4 Learning from tweaks

Every correction the owner makes becomes a parameter of the profile, with a **scope**:
- this song only;
- this scenario (small band, speech…);
- always.

On the Sound Desk, when a fader or EQ is moved by hand while Auto Mix runs, the difference from what Auto Mix wanted is logged with the scenario. When the same correction repeats (for example, the lead pulled down about 5 dB in three small-band songs), the system **proposes** the rule change ("Small band: lead level with the groups instead of 5 dB over them?"). It changes the profile only when the owner says yes. The mixer page does the same offline: mix by ear, save, and `learn.py` measures the *result* (never the knob settings), as the owner asked.

### 9.5 A co-pilot, not an autopilot (owner, 2026-11-24)

Automation can be wrong, so the operator's hand always wins and shapes what Auto does afterwards:

| Control | Behaviour | In the simulation now |
|---|---|---|
| **Assign the lead** | A Lead switch per strip; it overrides the "loudest singer" detection | `"lead": true` in roles.json |
| **Your setting caps Auto** | Pull a track or a group (say the BGVs) down to −5 LU against the lead, and Auto never goes louder than that until you push it back up past it; then the cap is lifted | `"max_lu"` per track, `"_limits": {"bgv": -5}` per group (`mixrules.user_cap`) |
| **A speaker on any mic** | When one mic is the only voice for 2 s or more (someone speaking on a BGV mic, nobody singing), it is raised smoothly to the lead's level while that lasts, then returns. Your caps still hold. | `mixrules.solo_voice`, `promote` |
| **Stream master loud, up to −3** | The live-stream output is driven to −14 LUFS (YouTube's level) with the limiter's ceiling at −3 dBFS, keeping the punch | `mix-stream.wav` (on a recorded service: −14.1 LUFS, peaks −3.0 dBFS, crest 7.5 dB) |

**Built (2026-11-24, uncommitted):** `tools/automix/copilot.py` runs this live beside OBS: the Role menu's Lead vocal, the hierarchy and group levels, your limits, the speaker rule and the stream master (a limiter at −3 dBFS on the Master, gain toward −14 LUFS), suggest-only by default. The Analyzer now also reports the outs (`GetAnalysis` → `outs`). The rule numbers moved into `mixprofile.py` (no numpy), shared with the simulator.

On the Sound Desk these become the strip's Lead switch, the fader itself (a fader moved down while Auto runs sets the cap; moved up past Auto's level, it clears it, with a small mark on the strip showing an active cap), and the Master's "Stream" setting.

### 9.6 Build order from here

| Step | What | Where |
|---|---|---|
| A | Profile file with scenarios and scopes; `mixrules.py` reads it (today the numbers are in code and `rules.json`) | `tools/automix/` |
| B | Scenario detection: band size, leads, speech and instrumental, with hysteresis; OBS scene hints | Python first |
| C | Soundcheck page: trims, people library, stereo detection | plugin + page |
| D | Live loop in suggest-only mode, then apply, with the guards | Python beside OBS |
| E | Ducking device and group buses in the plugin | plugin (C++) |
| F | Tweak logging and rule proposals | plugin + Python |
| G | The loop inside the plugin as an Auto button | plugin (C++) |

Steps A and B can be checked offline on recorded services (`simulate.py`) before anything touches a live service.

## Sources

- De Man, Reiss and Stables, [Ten Years of Automatic Mixing](https://www.open-access.bcu.ac.uk/4968/1/WIMP2017_DeManEtAl.pdf) (WIMP 2017)
- De Man and Reiss, [A Knowledge-Engineered Autonomous Mixing System](https://www.academia.edu/31481042/A_Knowledge_Engineered_Autonomous_Mixing_System) (AES 2013)
- De Man, Stables and Reiss, [Intelligent Music Production](https://www.routledge.com/Intelligent-Music-Production/DeMan-Stables-Reiss/p/book/9781138055193) (Routledge, 2019)
- [Automixer](https://en.wikipedia.org/wiki/Automixer) (Wikipedia: Dugan's rule); [Biamp: gain sharing vs gating](https://support.biamp.com/Tesira/Programming/Gain_Sharing_vs._Gating_Automixer); [Yamaha: automixer theory](https://manual.yamaha.com/pa/mixers/RIVAGE_PM_series/en-US/5462888203.html)
- [iZotope Neutron 4 Assistant](https://s3.amazonaws.com/izotopedownloads/docs/neutron4/en/assistant/index.html); [Sound On Sound on Neutron 3](https://www.soundonsound.com/reviews/izotope-neutron-3-advanced)
- [Automatic EQ for instrument tracks with CNNs](https://arxiv.org/html/2407.16691v1) (2024); [DAFx 2024 paper 27](https://dafx.de/paper-archive/2024/papers/DAFx24_paper_27.pdf)
- [PANNs on embedded hardware](https://arxiv.org/pdf/2306.09106) (classifier latency)
