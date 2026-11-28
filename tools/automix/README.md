# Auto EQ

Listens to every track on the Sound Desk, then sets each track's EQ from the rules for its role: the high-pass, the cuts it needs, the boosts, and the rules between tracks. You stay in charge: it shows a plan first and changes nothing until you add `--apply`.

The rules follow Sweetwater's *Music Instrument Frequency Cheatsheet* and its *Instrument Pair EQ Cheat Sheet*. They are written as data in [rules.json](rules.json), so you can change them like a preset.

## Use it

1. Label each track: click the icon on its strip on the Sound Desk (Lead vocal, BGV, Acoustic guitar, Kick…). Tracks without a label are left alone.
2. In OBS: **Tools → WebSocket Server Settings**, turn the server on.
3. During a soundcheck, with everyone playing and singing:

```
python tools\automix\automix.py
```

It listens for 20 seconds, then prints the plan, one line per band with the reason. When you like it:

```
python tools\automix\automix.py --apply
```

The desk's own **Autopilot** and **Copilot** buttons run these tools with the Python the setup installs; nothing to set up. From a command line you need Python 3.10 or newer with numpy and scipy (`py -3 -m pip install numpy scipy`).

| Option | Does |
|---|---|
| `--learn 40` | listen longer (each track needs 8 s of sound) |
| `--apply` | set the EQs |
| `--pan` | also pan by role: lead vocal, speech, kick, bass and snare to the centre |
| `--voice "Sarah=female"` | a vocal's voice, instead of guessing it from the sound |
| `--password …` | the WebSocket password (or set `OBS_WEBSOCKET_PASSWORD`) |
| `--port 4455` | the WebSocket port |
| `--save soundcheck.json` | keep what was measured |
| `--offline soundcheck.json` | plan again from that file, without OBS (never applies) |
| `--rules my-rules.json` | another rulebook |
| `--targets my-targets.json` | match each track to how it sounded in a mix you made (`learn.py`), by cutting only (a high shelf may add up to 3 dB of air), with narrow cuts on resonances |
| `--mode eq` | Auto EQ only (the default): each track's first EQ |
| `--mode full` | Auto Mix, **full control** (same as `--chain`): every track's whole rack in one order (below), the shared vocal reverbs added if missing, leftovers removed |
| `--mode fix` | Auto Mix, **fix what is there**: retunes only the effects already on each rack and the sends to vocal reverbs that already exist; never adds, removes or moves anything, and lists what Full would add |
| `--targets learned.json` | with `--mode full|fix`: each part's effects are added **where it needs them**, judged against the learned mix's part of the same role: a compressor only if its loudness swings 2 dB more, Air only if it is 1.5 dB duller on top (8-16 kHz vs 1-4 kHz), saturation only if a low part carries 3 dB less (200 Hz-1 kHz vs 40-120 Hz); as strong as the gap. Full also sets the Master: an EQ toward the learned mix's tone, a glue compressor (VCA bus 2:1) and the limiter. The Copilot then puts each part at its learned level |
| `offline_autopilot.py` | the same Autopilot offline, through the desk's real effects (`dsp-render`): `--learn` targets from a finished mix's stems, `--scramble` undoes a mix first, `--reference` compares (balance and tone error, a mix and a reference excerpt to listen to) |
| `--mode build` | **Autopilot Build** (`buildmix.py`): Full's racks with every track gain staged to the zero level (-20 LUFS, drums -22, peaks under -3 dBFS), then the desk records every track for `--capture` seconds (the `CaptureTracks` request) and the mix is built inside, one part at a time: kick and bass together to -6 dBFS first, then each part in build order to its place, with room made for the lead (cuts at 1-5 kHz in what covers it) and for the kick (a bass cut at its fundamental), a buried part brought up (rules only, not learned levels), the bus kept under -3 dBFS. The faders and cuts go to the desk once; then the Master is set from the built mix. `--places-out` writes the built places for `copilot.py --places`. Needs numpy and scipy. Offline: `offline_autopilot.py --build`. The rules: Church Studio `audio-lab/automix/MIXING_RULES.md` |
| `--mode copilot` | the live co-pilot (`copilot.py`, below): keeps the levels on the rules while the band plays |
| `--style church-acoustic` | the mix style: `church-acoustic` (the default: the owner's own rules), `church-rock`, `rock`, `gospel-acoustic`, `pop`, `indie`. A style sets the level balance, the compressors, saturation, air, the vocal reverbs' decay and sends, the lead's delay, the low end and a few EQ moves per role (`styles.py`); the lead's room and the BGVs' hall and the -14 LUFS stream stay in every style. `copilot.py` and `simulate.py` take `--style` too. A style may bring its own tone targets (`styles.TARGETS`): `modern-worship` uses `targets-modern-worship.json` (vocals benchmarked on Elevation, the piano on an Elevation piano, the rest from a pro mix) whenever no `--targets` is given, and puts the keyboard and keys 3.5 LU over the guitars |

**The rack, in this order and never more** (`livechain.py`, `mixprofile.CHAIN_ORDER`); a slot is used only where the part needs it:

1. **Gain or Gate.** A Gate on kick, snare and toms (threshold from the measured peak). Otherwise a Gain only when the input is far from a good level (peak about −12 dBFS) and a compressor or saturation follows; the same amount comes off at that device's output, so the track's level (and the faders' rules) stay as they were.
2. **Subtractive EQ:** the cuts (high-pass, resonance cuts; for BGVs also the group EQ's cuts: high-pass 175 Hz, −2 dB at 3.5 kHz, −3 dB above 9 kHz).
3. **Compressor:** vocals by the owner's rules (BGVs steady, loud moments near +1.5 dB; the lead may rise +3 dB), character Opto for the lead and speech, VCA bus for BGVs; instruments by role (FET on bass and drums, VCA bus on guitars and keys).
4. **Additive EQ:** the boosts, after the compressor.
5. **Saturation:** bass (heard on small speakers), a little on the lead, kick and a DI'd keyboard.
6. **Air:** the vocals' clarity and the acoustic guitar's sparkle (it replaces the EQ's air shelf).

Instruments keep **their own reverb** after the chain. Vocals have **none on the track**: the lead (and speech) send to **Lead Room** (a Return with a Room-type Reverb, 1.0 s, −14 dB send) and the backing vocals to **BGV Hall** (a Hall-type Reverb, 2.2 s, −9 dB send); both returns are 100 % wet, 350 Hz to 7-8 kHz. The lead's faint delay stays on its delay return. All of these numbers are in `mixprofile.py`.

**What `--apply` changes:** with `--mode eq`, the first EQ Eight on each track with a role (it adds one at the start of the rack if there's none, and replaces its bands) and, with `--pan`, the pan. With `--mode full`, each track's rack: devices of the same type are reused and moved into place, missing ones added, managed leftovers removed (an old de-esser, a vocal's own reverb; hosted plug-ins and OBS filters stay), so running it again changes nothing more; plus the two vocal returns and the sends. With `--mode fix`, only settings of devices already there (a single EQ gets both the cuts and the boosts) and the sends to vocal returns already on the desk. It needs the plug-in build with the RemoveDevice, MoveDevice and AddReturn requests (2026-11-26). Desk presets are a good way to keep a copy of a desk you like before you try it.

**Turning it on and off.** Auto EQ runs once (at a soundcheck) and stops. The co-pilot (below) runs until you stop it: `copilot.py --apply` moves faders, Ctrl+C stops it, and without `--apply` it only shows what it would do. Neither has a button on the desk yet.

**Not live yet:** the backing vocals' duck under the lead (needs a sidechain) and one compressor across the whole BGV group (needs a group bus): the live chain uses one compressor per backing vocal with the same settings.

## How it decides

The Analyzer in the plugin measures each track's input before its effects: a 1/6-octave spectrum, its loudness (ITU-R BS.1770) and its peak. While a track plays, it keeps a long average of the spectrum. Auto EQ reads that average and applies the rules:

| Rule kind | What the Analyzer decides |
|---|---|
| **High-pass, body method** ("high-pass until it cuts into the body, then back off") | where the body starts; the high-pass goes a little under it, inside the rule's range (male vocal 120–150 Hz, female 175–200 Hz, electric guitar 120–180 Hz…) |
| **High-pass, fixed** | nothing: the acoustic at 82 Hz, the bass at 35 Hz (50 Hz with a kick on the desk) |
| **Cut if there's a bump** (proximity 200–250 Hz, resonance 450–550 Hz, harshness at 2 kHz, the kick's boxiness…) | whether the track has a bump there, where, and how big. No bump, no cut; a bigger bump, a bigger cut, within the rule's range |
| **Boost the peak** (the vocal's crispness at 4.5–5.5 kHz, the acoustic's attack at 2.5–4.5 kHz, the kick's click…) | the track's own peak in the range, or the rule's frequency when there's none. No boost where it already sticks out or has nothing |
| **Shelves and fixed bells** (the air shelf at 8 kHz, the keys' pull-back shelf) | nothing |
| **Lead vocal's sweet spot** | which of 100–300 Hz, around 2 kHz, or 3.5–4.5 kHz stands out most on the lead vocal (leaving out what its own EQ cuts). The BGVs and the choir get a 2–4 dB cut there |
| **Vocal warmth** | the lead vocal's spot between 400 Hz and 1 kHz. Piano, keys, organ, guitars and playback get a 1.5–3 dB cut there |
| **Kick and bass** | with both on the desk: the kick's own punch frequency (45-130 Hz, wherever this kick is tuned) gets a boost and the bass dips exactly there; the bass's weight (60-100 Hz) comes up and its high-pass goes up |
| **Nothing under 100 Hz except the drums** | nothing: every non-drum track gets a 48 dB/octave low cut at 100 Hz (`mixprofile.LOW_FLOOR`); a learned-target fit works on top of it. Set `"low_floor": {"hz": 0}` in a rulebook to turn it off |
| **Percussion to the front** | the first of acoustic, hi-hat, snare and piano gets a high shelf above the lead vocal's sweet spot and 1.5 dB less level |
| **Reverb and delay returns** (role *Reverb / delay return*) | nothing: a high-pass, a low-pass and a low-mid cut |

Two of the sheets' own cautions are built in:
- **A cut and a boost on the same spot:** the cut wins ("cut what you don't want rather than boosting").
- **The 4 kHz "piercing" cut** needs a clear spike, because 3.5–4.5 kHz is also a vocal sweet spot.

The EQ has 8 bands. If a track needs more, the high-pass and the pair rules keep their bands, then the biggest moves.

**Not done (yet):**
- **Compression and levels:** the sheet's multiband sidechain compression isn't automated, and neither are fader levels. Auto EQ only sets the EQ.
- **One pass:** `automix.py` runs once, at the soundcheck. The levels during the service are the co-pilot's job (below).

## The live co-pilot

`copilot.py` keeps the Sound Desk on the mixing rules while you mix, twice a second. It is a co-pilot: you stay in charge.

```
python tools\automix\copilot.py           shows what it would do, moves nothing
python tools\automix\copilot.py --apply   moves the faders (Ctrl+C stops it)
```

| What it does | How you steer it |
|---|---|
| **Leads:** the lead's own fader is never moved; everything is placed against it | Give a strip the role **Lead vocal** (right-click, Role). With none set, the loudest singer leads (two within 1.5 dB lead together), after 4 s of being loudest. |
| **Buses (like DCAs):** lead, BGV bus, drum bus (kick, snare, cajon, toms, cymbals), bass, guitar bus (electric and acoustic, not the bass), keyboard bus (piano, organ), keys bus (synths, pads). Rules on the levels the buses reach (measured loudness, not fader positions): the BGV bus 3 dB under the lead; the vocal bus (lead + BGVs) 2.5 dB over the instrument bus (2–3); the drum bus and the bass 2.5 dB over each other instrument bus, the others level with each other (so instruments panned left and right sound equally loud); tracks level with each other inside a bus | The numbers are in `mixprofile.py` (`LEVELS`). |
| **Your limit:** pull a fader down and that level becomes Auto's ceiling for that track | Push it back up past where Auto wanted it and the ceiling is lifted. |
| **A speaker on any mic:** a mic that is the only voice for 2 s is brought up to the lead's level while that lasts | It respects your limits. |
| **Stream master:** a limiter at the end of the Master, ceiling −3 dBFS, its gain moved slowly toward −14 LUFS (YouTube's level) | It adds the limiter once and then only moves its gain. |
| **Pans:** set once from the instrument count (3 or fewer: at most 50%, guitar right, keys left; backing vocals spread wider; stereo keys stay left/right) | Move a pan afterwards and it is yours. |

**Safety:**
- faders move at most 1.5 dB a second;
- a track that isn't playing is held, never pushed up;
- in suggest-only mode nothing is changed.

The Analyzer now also measures each output after its effects (the Master's loudness), which the stream master uses.

**DCAs:** the desk's DCA strips (Vocals, BGV, Instruments, Drums, Bass, Guitars, Keyboard, Keys) are your layer on top: the co-pilot works on the tracks' faders and never undoes a DCA move.

**Not yet:**
- **Limits are remembered only while it runs:** restarting the co-pilot forgets them.
- **No ducking device:** the kick-bass sidechain runs in the simulation only.
- **No strip marks:** the desk doesn't yet show that a limit is active.

## Mix a recording on the desk (stems)

The Sound Desk can play a multitrack recording: a **Stem** input plays a WAV file, and every stem plays from one transport (Play/Stop, back to the start, Loop, on the desk's toolbar), sample-locked. Add them with **Stems…** on the toolbar, or from a script:

```
python tools\automix\sendstems.py <folder of WAVs> --only <song stamp> --roles roles.json --replace --play
python tools\automix\sendstems.py --transport stop|play|start|state [--seek 30] [--loop on|off]
python tools\automix\sendstems.py --save my-desk.json     keeps the desk as you mixed it
```

Each track is named from its file (after a recorder's time stamp) and gets its role from `roles.json`, so the DCAs, the Analyzer, Auto EQ and the co-pilot work on the recording as on a live band. Files are read into memory (resampled to OBS's rate if needed). Requests: `LoadStems {tracks: [{file, name, role}], replace}` and `Stems {action: play|stop|start|seek|state, seconds, loop}`.

## Try it on recordings (no OBS)

`simulate.py` fakes the Sound Desk on audio files, one WAV per track. It needs numpy and scipy.
- **Measures** each file the way the plugin's Analyzer does (checked: the 1 kHz test tone reads -17.99 LUFS, where the plugin reads -18.0).
- **Runs Auto EQ** on them.
- **Filters the audio** through the planned EQ, with the same filter maths as the plugin's EQ Eight.
- **Measures again**, so you see each band's level before and after.

```
python tools\automix\simulate.py <folder of WAVs> --roles roles.json --render out
python tools\automix\simulate.py <folder> --roles roles.json --render out --auto-mix --target-from "A song I like.wav"
```

- `roles.json` maps each track's name (its file name, after a recorder's time stamp) to its role, for example `{"LEAD MIC": {"role": "lead-vocal", "voice": "female"}, "BASS DRUM": "kick"}`.
- `--render` writes the mix before and after Auto EQ, at the same loudness so they compare fairly.
- `--auto-mix` adds the rest of an automated mix from the `mix` section of `rules.json`:
  - faders by role, against the lead vocal's loudness;
  - a compressor per role, its threshold set so the loud parts get `gr_db`;
  - a reverb send through the reverb return's rules;
  - a pan spread;
  - a **master tonal balance**: the analyser measures the finished mix, and a master EQ of six broad bands pulls it toward a target curve, each band within its own limits;
  - a master limiter at -1 dBFS.
- `--target-from` takes that target curve from a finished song you like (its tonal balance, aligned on its overall level).
- **Stand-ins:** the compressor, reverb and limiter in the simulation are simple numpy versions, not the plugin's devices.
- **The numbers in `mix` are starting values,** not from the cheat sheets. Tune them by ear.

## The rules file

Each role has a `hpf`, optional `hpf_when` (a different high-pass when other roles are on the desk), `moves`, optional `voices` (male and female variants, picked from the sound or with `--voice`), `lpf`, `output_db`, `pan` and `advice`. Each move has a `kind` (above), `hz` (a range to search, or one value), `db` (a gain, or for a cut the smallest and largest), `q`, and a `why` that the plan prints. `if_present` / `unless_present` make a move depend on other roles. `pairs` are the rules between tracks. The `kinds` section of the file explains each kind.

The role ids are the plugin's (`speech`, `lead-vocal`, `bgv`, `choir`, `acoustic-guitar`, `electric-guitar`, `bass-guitar`, `kick`, `snare`, `hihat`, `tom`, `overheads`, `piano`, `keys`, `organ`, `sax`, `playback`, `fx-return`). A desk can also hold any other id through obs-websocket (`SetStrip` with `role`), with rules of your own for it.

## Tests

```
python tools\automix\test_engine.py
```

The tests use made-up spectra with known bumps, no OBS needed. `tests\run-tests.ps1` also checks it in OBS:
- the Analyzer reads the 1 kHz test tone at −18.0 LUFS;
- roles are saved;
- `AddDevice` works;
- `automix.py --apply` sets an EQ that really lowers the tone.

## Live-safe Auto Mix (2026-11-27)

The design is in [docs/AUTO_MIX_DESIGN.md](../../docs/AUTO_MIX_DESIGN.md) and the rules in [docs/MIXING_RULES.md](../../docs/MIXING_RULES.md). These tools need the desk's runs (`BeginRun`, `ApplyPlan`, `Heartbeat`, `EndRun`, `Undo`); every automatic write of the new tools goes through one, trimmed to the limits first (`limits.py`). They print `@progress {"kind", "text", "fraction", "state", "undo"}` lines for the desk's banner (`state`: listening, working, done, failed, needs-you; Sounds adds `"remember": "<singer>"`).

| Tool | Does |
|---|---|
| `runs.py` | the run helper: lease, 5 s heartbeat thread, one trimmed `ApplyPlan`, `Undo`, progress lines |
| `limits.py` | the live limits (§3.2), the request limits (§8b.2), the parameter whitelist (latency parameters never live) |
| `livefix.py` | the live fix (§3.1): `python livefix.py [--only Keys] [--dry-run]` listens 30 s before the racks, plans EQ Eight bands and compressor threshold/ratio/attack/release/output only, levels only down, judges old against new rack on the same audio (`rackmodel.py`), applies one 4 s ramped plan, checks 10 s (peaks under -3 dBFS, saturation under its limit) and rolls back with Undo. `--mode tweak` in `automix.py` runs it |
| `fixsched.py` | when the Copilot fixes by itself (§3.0): a problem holds 30 s loud, a track once in 5 minutes, nothing in the 20 s after the material changes, a track given up after two fixes that did not hold |
| `copilot.py --live-fix` | with `--apply`: the scheduler starts the live fix; `--tweak-now` runs it at once. The master ride (C7): the loud part of a 30 s window, 0.1 dB/s at most, never up in a quiet section, within 3 dB of where it was set, held while a fix listens; no limiter is added while the desk is live |
| `saturation.py` | role caps (lead 3 dB / 40 %, keys and piano 4 / 60, bass 8 / 100, kick 5 / 100; drums follow the kick; never BGVs, choir, speech, rooms) that override the styles and the need rule; distortion limits per role; `settle` lowers the drive 1 dB at a time until the desk's meter is under the limit |
| `sounds.py` | Sounds...: `--strip NAME --word boxy\|phone\|muddy\|harsh\|dull\|boomy\|wet\|dry\|buried\|loud --amount bit\|clearly`; `--remember` stores the last box fix for its singer. `automix.py --mode sounds` runs it |
| `detectors.py` | 1/24-octave scan, pitch groups (at least 3, and most of them), narrow (at most 1/4 octave) against broad, the bleed rule, the strict room rule, 40 s, "not sure" answers |
| `singers.py` | corrections per singer, stamped (singer, channel, mic, room, date), stored only on request, applied only if the resonance is still there net of the rack |
| `stagedmix.py` | Mix from scratch as one staged `ApplyPlan` (kick and bass, drums, guitars, keys, lead, BGVs, a second apart); Build's T9 box cuts (6 dB or more, 9 dB cap) |
| `glitch_check.py` | `--wav out.wav` finds steps and 5 ms dips in a recording of an out; `--run` drives the desk through the scripted changes |
| `engine.fit_to_target` | the register corridor (T10), computed at run time from the singer's pitch: a reference more than 3 semitones away leaves the low end under 2.5 x the pitch unmatched, no cut deeper than 3 dB at or under 300 Hz, a high-pass only to 120 Hz, and 1.2-5 kHz never boosted |

Tests: each `test_*.py` runs alone (`python test_livefix.py`); `fakedesk.py` is the fake desk they share. The live parts (a real desk, the glitch run) are exercised on the rig only.

## Live-safe protocol (client side)

- Build opens its run first (`BeginRun`, so the live gate answers before anything changes); rack structure then goes with the run's token (`AddDevice` with `params` and `on`, `MoveDevice`, `RemoveDevice`, `SetParams`, `SetStrip`), then the staged plan, then `EndRun` (reply `pending: N`: the desk finishes the staged items). A build run keeps volume, pan, send and on (BuildLive refuses only latency parameters); a plan that loses items is not reported as Done. The Copilot is turned off during Build and back on after it.
- The Copilot's own writes outside a plan carry `"origin": "copilot"`; it never adds the master limiter while live.
- Heartbeat: only an explicit refusal revokes; transport errors and busy replies are retried, two misses in a row revoke.
- `--dry-run` never takes a lease. Bad arguments (missing targets file, bad style, non-positive seconds or interval) print a failed `@progress` line and exit 2.
- Sounds' Buried / Too loud offsets (`place-offsets.json`) are read by the Copilot and re-read when the file changes.
- `test_livesafe.py` covers all of this against `fakedesk.py`, which now models tokens, origin, EndRun pending and the live confirmation.

## The Autopilot (engineer) and the Copilot (assistant)

`copilot.py --role autopilot|assist` (default autopilot). The desk has a track bot on every track (the engine behind
`SetCopilot` / `GetCopilot`); `mixbot.py` is the one mix bot above them. Autopilot: `MixBot.decide()` turns the reports,
the style's places, Sounds' offsets and your fader moves into one set of orders (a place and a fade time per track,
paired moves sharing one time), sent in a single `SetCopilot` with `profile` and `phase`; the tone layer nudges EQ
(0.5 dB) and thresholds (1 dB) with `--live-fix`. Assist: no places and no tone layer, only "needs you" lines. Tests:
`test_mixbot.py` (every "sticks together" rule), `test_nudge.py` (nudge limits, scheduler, the 6 dB floor),
`test_service.py` (a whole service against `fakedesk.FakeEngine`: range, fade times, parallel fades, your hand).

**Your fader, the gap and the commands (fix list 2).** The desk keeps a fader move of yours as your offset on top of the
fader it started with, so the mix bot never changes that part's place for it: it only marks the part "adopted" (no floor,
no paired ease, nothing said about its level) until the next real gap (the music stopped for 8 s, silence or speech
only; a chorus entry is only "settling" for 20 s and blocks tone steps, nothing else). At that gap one `rebase` goes to
the desk for each adopted part: the desk takes your fader as its new base and eases the part back to the sound you chose.
A pair of moves shares one fade time inside every member's `[1 s, cap]` (the desk's `fade_s` is one-shot) and a pair's
eases count in "one big fade per bus". "Needs you" lines keep their own keys (`over:` / `under:` / `floor:`) and stay while
true; the chip shows the first and "(and N more)". The runner reads one-line commands on stdin, so the desk never restarts it
for small things (its adopted parts, tone snapshot, drift budgets and give-ups are kept): `tweak-now`, `style <name>`,
`targets <path>`, `targets -` (back to the style's own). A pass that raises is a failed `@progress` line and the runner keeps
going; three in a row stop it. Non-finite levels in any report are ignored.

## Labels, presets, the start-up order, hands off, speed (2026-11-27)

- **Roles** `aux` and `presentation` are hands off (rule O10): no rules, no rack, no place, no bus, never ridden, cut or boosted.
  The runner sends them as `hands_off: true`; an AUX fader that is not at 0 dB is not moved, it says
  `Needs you: <track> is not at 0 dB` once.
- **`presets.py`**: `role_preset(role, style)` is the starting rack of a role (the same device list `apply_chains` applies):
  Gain 0, the role's low-cut floor, the rulebook's fixed bands and the style's extra EQ (no boost over +3 dB), compressor
  threshold -18 dB, saturation inside its caps, gentle air, no gate. `start_faders(roles)` is the volume side of rule G7.
- **`automix.py --mode start --apply [--learn 20]`** (`startup.py`; never while OBS is live): presets on the empty racks (a rack
  with devices is never replaced), safe levels (AUX at 0, drums and bass at -6 dB first, the rest at
  `-6 + (place - the loudest drums/bass place)`), listen, gain stage (rules G1-G5), all faders up together in 0.5 dB fades until
  the master is within 0.5 LU of the stream loudness (never over +3 dB on a fader, never past the -3 dB master peak, at most
  12 dB), the master chain. One run, one Undo, progress lines of kind `build`. Unlabelled tracks are counted.
- **`automix.py --mode preset --track NAME|ID --apply [--replace]`**: one track's starting rack and G7 fader (AUX / presentation:
  the fader to 0 dB). Refused while live (`label only: no effects change while OBS is live`). A track that already has effects is
  refused (`this track already has effects: use Replace`) unless `--replace`: then the old devices are removed and the new ones
  added tokened in one run, so ONE Undo puts the old effects back; any failure rolls the run back with Undo.
- **The runner** reads `GetCopilot` every pass and `GetDesk` / `GetAnalysis` every 2.5 s, or at once when `structure_rev` or a
  `touched` counter changed or a fix just ended (`copilot.REFRESH_S`). The mix bot orders nothing until every playing managed track
  is `warm`. The Copilot (`--role assist`) holds the set levels (the engine does it) and says `Copilot: holding your levels`,
  `Copilot: eased <TRACK> (too loud)` and `Needs you: ...`.
- **The tone layer**: the `Done:` text and the Undo label name the applied step (`KEYS MAIN: -0.5 dB at 1000 Hz`); a track whose
  last two plans found nothing rests 10 minutes (`fixsched.REST_S`); "listening to the band" is said once, then every 10 s.
  `plan_fix` plans the tracks on worker threads, shares renders, scans and spectra, and takes 3.9 s for the Easter stems
  (18.3 s before) with the same decisions: `python golden_plan.py` compares against `golden/plan_easter.json` (made from the
  original code); `test_speed.py` prints every number.
