# Mixing rules

This is the rulebook Auto Mix mixes by. It is where the owner teaches and Claude learns. Every rule says who it came from and where it lives in the code.

**Started:** 2026-11-27, when the owner asked for one rulebook ("document everything in a document of rule sets of mixing, so you will learn mixing with me").

**How a rule gets here:**
- The owner teaches a rule, or a measurement on a real mix shows one.
- Claude asks why, writes the reason down, puts the rule in the code and adds it here, with an ID and the date.
- A rule that is replaced stays in the history at the end, marked superseded, so the reason isn't lost.
- Where a style changes a number, [STYLES.md](STYLES.md) has the style's value. This file has the rule and the default (church acoustic).

**Sources:**
- **Owner:** taught by the owner, with the date.
- **Measured:** measured on a real mix (the owner's own, or a pro mix's stems).
- **Research:** from public mixing guides, listed in [STYLES.md](STYLES.md).

**Code:** `studio-mixer/tools/automix/`. The numbers are in `mixprofile.py` and `buildmix.py` (`RULES`).

## Contents

- [The order of work](#the-order-of-work)
- [G: Gain staging](#g-gain-staging)
- [H: Headroom](#h-headroom)
- [B: Building the mix](#b-building-the-mix)
- [E: Ears](#e-ears)
- [L: Levels and balance](#l-levels-and-balance)
- [T: Tone and EQ](#t-tone-and-eq)
- [D: Dynamics](#d-dynamics)
- [S: Space](#s-space)
- [M: The master and the stream](#m-the-master-and-the-stream)
- [O: Working with the operator](#o-working-with-the-operator)
- [P: Principles](#p-principles)
- [Open questions](#open-questions)
- [History](#history)

## The order of work

An engineer works in this order, and so does Autopilot Build:

1. **Gain staging (G):** every track to the zero level, with every fader at 0 dB.
2. **The rack (T, D):** each track gets only the effects it needs, in a fixed order:
   1. gain or gate
   2. subtractive EQ
   3. compressor
   4. additive EQ
   5. saturation
   6. air
3. **The build (B, E, H):** kick and bass first, to -6 dBFS, then one part at a time, listening at each step.
4. **Space (S):** the shared vocal reverbs and the lead's delay.
5. **The master (M):** tonal EQ, a glue compressor, then the limiter to the stream's loudness.
6. **Live (O):** the Copilot holds the balance while the band plays, and the operator's hand wins.

Autopilot's three modes follow it:
- **Full:** sets 1, 2, 4 and 5, and puts every part at its place all at once.
- **Fix:** retunes only what is already on each rack.
- **Build** (Autopilot, Build the mix): does 1 to 5 in order, building step 3 inside. The desk records every track and the Autopilot brings each part up one at a time in its own virtual mix, while the operator keeps hearing the desk as it was. What it built goes to the desk once, at the end.

## G: Gain staging

| ID | Rule | Source | Code |
|---|---|---|---|
| G1 | **Gain stage first, every track.** Before any mixing, each track's input goes to the zero level, and every fader starts at 0 dB. Then the mix starts balanced, the faders have room, and every effect sees the level it was designed for (a compressor's threshold, a saturator's drive). | Owner, 2026-11-27 | `livechain.gain_slot`: a Gain on any track more than 1 dB off (was 6 dB) |
| G2 | **The zero level is 0 VU: about -18 dBFS RMS, which reads about -20 LUFS.** Drums aim 2 dB lower (-22 LUFS), because their hits sit 15-20 dB over their average. | Research, standard practice | `GAIN_STAGE["target_lufs"]`, `drum_target_lufs`; `buildmix.RULES["zero_level_lufs"]` |
| G3 | **A track's peaks stay under -3 dBFS after gain staging.** A very transient part (a tambourine, a picked mandolin) may stay under zero because of its peaks. That is right: the peaks win. | Owner's headroom rule (H) applied per track | `GAIN_STAGE["peak_ceiling_db"] = -3` |
| G4 | **Gain is set on the loud part, the way a live engineer does it.** At soundcheck the gain is set on the chorus, so the loudest part sits at the zero level with headroom; the verse and the intro simply come out quieter, and the faders (and the Copilot) ride them. So the input's loudness is the loudest quarter of its 400 ms readings while it plays (silence, rests and the quiet intro left out), once it has played 8 s. | Owner, 2026-11-27 ("think in live song mixing perspective"); before that the average over the time a part played (2026-11-26) | `livechain.loud_loudness`, `GAIN_STAGE["loud_share"]`, `automix.plan_chains` |
| G5 | **A gain never goes up for a quiet section.** Each Autopilot run remembers every track's loudest part heard this service (6 hours). A later run that only hears a quieter part (a verse, the intro, a loop point) keeps the gain from the loud part, as an engineer keeps the soundcheck gain through the service. | Live on Easter, 2026-11-27: a rerun on the loop's quiet part gave the vocals +6 to +8 dB, and they sat 3-9 dB over zero after the racks | `automix.loud_memory` (`%LOCALAPPDATA%\studio-mixer\loud-levels.json`), `GAIN_STAGE["loud_keep_h"]` |
| G6 | **Every rack is level-matched.** A live engineer switches a compressor in and out and sets its output so both sound as loud. After the racks go on, each track's input and rack output are read together for 10 s; a rack that makes its part more than 1 dB louder than its Gain asked has its compressor output (else its Gain) turned down by the difference. Only down: a quieter rack is the fader's job. | Live on Easter, 2026-11-27: the vocal racks added 3-6 dB (the compressor's auto make-up, the EQ's given-back level, saturation, Air), so the vocals sat 3-5 dB over zero | `automix.level_match`, `livechain.rack_excess_db`, `GAIN_STAGE["rack_over_db"]` |
| G8 | **Toms are gain staged by their hits.** A tom's gain brings its hits to -12 dBFS and never adds more than 6 dB: by loudness a mostly-silent tom mic hears the kit's bleed (-50 LUFS) and got +21.6 dB, so its fills came in so hot that the owner pulled the toms 11-14 dB down by hand. | Claude as the engineer, 2026-11-28 (the owner's hand moves on the rig) | `GAIN_STAGE["burst_roles"]`, `livechain.gain_slot` |
| G7 | **The start-up order (the volume side):** every track gain staged to the zero level first (G1); safe faders while the presets go on; then, measured: **the kick and bass together peaking at -6 dBFS** after gain staging and their faders (rule H2; the owner, 2026-11-28: "I meant the peak they reach, not the fader"), every other part set around them by its place (B7); the faders are NOT lifted together after that (it would push the kick and bass past -6): **the master's gain into its limiter takes the stream to -14 LUFS**, the ceiling -3 dBFS (M6). | Owner, 2026-11-27; corrected 2026-11-28 | `startup.balance_targets` (`ANCHOR_PEAK_DB`), `master_gain_to_aim` |

## H: Headroom

| ID | Rule | Source | Code |
|---|---|---|---|
| H1 | **Headroom is kept on purpose.** A mix that fills the bus has nowhere to go: the master's compressor and limiter then squash it. | Owner, 2026-11-27 | `buildmix.py` |
| H2 | **Kick and bass first, together peaking at -6 dBFS on the mix bus.** That level sets the whole mix's level: everything else is added under the headroom it leaves. This is the Planetshakers way. | Owner, 2026-11-27 | `buildmix.RULES["anchor_peak_db"] = -6` |
| H3 | **The full mix bus never peaks over -3 dBFS before the master.** If adding a part pushes it over, every fader comes down by the same amount, so the balance stays. | Owner's headroom rule; -3 chosen by Claude to leave the master 3 dB | `buildmix.RULES["bus_ceiling_db"] = -3` |
| H4 | **Without a kick track** (one drum-kit stem), the kit carries the kick: kit and bass to -6 dBFS. A tambourine or hi-hat is never part of the anchor. | Claude, 2026-11-27 (Just A Dream has one kit stem) | `buildmix.build`, anchor fallback |

## B: Building the mix

| ID | Rule | Source | Code |
|---|---|---|---|
| B1 | **Build one part at a time, not everything at once.** An engineer brings each part up against what is already playing and hears what it does. The Autopilot does the same in its own virtual mix. | Owner, 2026-11-27 | `buildmix.build`, `automix.py --mode build` |
| B2 | **Build inside, never outside.** The operator hears the desk as it is the whole time. The Autopilot records every track (the desk's recorder, `CaptureTracks`) and builds from the recording. Only the result is applied, once. | Owner, 2026-11-27 | `analysis/analyzer.cpp` recorder; `automix.build_live` |
| B3 | **Build order:**<ol><li>kick and bass (the anchor)</li><li>the rest of the drums</li><li>guitars</li><li>piano and organ</li><li>pads and synths</li><li>the lead</li><li>the BGVs</li><li>the rest</li></ol> | Standard practice (S8: build from drums and bass up) | `buildmix.ORDER` |
| B4 | **Each part goes to its place against the lead.** The place comes from a learned mix where there is one, otherwise from the style's rules (L). Before the lead is in, the anchor fixes where the lead will sit. | Claude, 2026-11-27 | `buildmix.build` |
| B5 | **The Copilot keeps the built mix.** It holds each track where Build put it, not where the rules alone would. | Claude, 2026-11-27 | `copilot.py --places`; the desk passes `build-places.json` |
| B6 | **The faders are set on the loud part.** A part the recording caught in a quieter section (a verse, a loop's quiet part) is built as it will be at its loud part (its loudest input this service plus its Gain), so the chorus lands at the headroom and the quiet sections come out quieter for the Copilot to ride. Only up, at most 12 dB. | Live on Easter, 2026-11-27: a recording on the quiet part pushed the lead's fader to +7.9, and the chorus would have come in about 10 dB hot | `buildmix.at_loud_part`, `automix.build_live` |
| B7 | **The start balances by measurement.** After gain staging, the start listens 10 s and sets each part's fader so it sits at its place against the lead, measured the way the track bots measure (the level after its rack, on the loud part). The kick, cajon and bass stay the anchor; toms that did not play are set once against the kick. The drum kit is then held, not ridden (L12), so a held part is lowered freely but raised at most 3 dB (rig run 10: the snare read 9-20 dB low in a soft passage). Then all faders come up together. Before this, the safe faders and the riding places disagreed by up to 10 dB and the bots pulled the BGVs down 5-10 dB right after the 30 s hold. | Claude, 2026-11-28 (rig runs 3-8) | `startup.balance_targets`, `listen_levels` |

## E: Ears

These are what the Autopilot listens for at each step of the build.

| ID | Rule | Source | Code |
|---|---|---|---|
| E1 | **The lead must be heard: make room for it.** When the lead comes in, any instrument that covers the lead's presence (1-5 kHz) to within 6 dB gets a cut there. The cut goes into the instrument's subtractive EQ, about an octave wide, at most 3 dB. | Owner's principle P3 and the BGV guide's room for the lead's words | `buildmix.RULES` `mask_window_db`, `carve_most_db`, `carve_q` |
| E2 | **Kick and bass share the low end.** If the bass comes within 3 dB of the kick at the kick's fundamental (40-100 Hz), the bass gets a small cut there (up to 2 dB). The kick keeps its punch. | Standard practice | `buildmix.RULES` `kick_fund_hz`, `bass_carve_db` |
| E3 | **A buried part is brought up.** A part that can't be found in the mix is raised up to 3 dB until it wins at least a quarter of its own bands. This applies only when its place came from the style's rules. A learned level is kept, because the producer tucked that part on purpose. Pads, hi-hat, overheads and toms may sit under. **BGVs are never lifted:** they blend with each other and the lead by design, and their group level is L2 (live on Easter, 2026-11-27, the lift put the BGV group over the lead). | Owner, 2026-11-25 (the piano was masked, so it was brought up) | `buildmix.audible_share`, `RULES["audible_share"]` |
| E4 | **Effects only where needed.** Each effect is added only where a part needs it, judged against the same kind of part in a reference mix:<ul><li>a compressor if the part's loudness swings 2 dB more</li><li>Air if it is 1.5 dB duller on top</li><li>saturation if a low part carries 3 dB less</li></ul>Each effect is as strong as the gap. | Owner, 2026-11-27 ("effects based on the need, not generic") | `livechain.need`, `NEED`, `track_stats` |

## L: Levels and balance

Default style, church acoustic (the owner's mix). The other styles change these numbers ([STYLES.md](STYLES.md)).

| ID | Rule | Source | Code |
|---|---|---|---|
| L1 | **Compare groups, not each track with the lead.** The buses are like DCAs:<ul><li>lead</li><li>BGVs</li><li>drums</li><li>bass</li><li>guitars</li><li>piano and organ</li><li>synths and pads</li><li>other</li></ul> | Owner, 2026-11-25 | `mixprofile.BUSES`, `track_levels` |
| L2 | **BGVs almost as loud as the lead in church:** the BGV group sits 2.5 dB under the lead. Then the harmonies are present and the people singing are heard. The lead stands out by its own frequencies, not by level. | Owner, 2026-11-25 | `LEVELS["bgv_vs_lead"]`, `lead_lift_db` |
| L3 | **The vocals over the band:** the vocal bus sits 1 dB over the instrument bus. | Owner's mix, measured | `LEVELS["vocals_over_instruments"]` |
| L4 | **The lead 1 dB over everything.** | Owner, 2026-11-25 | `LEVELS["lead_lift_db"]` |
| L5 | **Drums and bass 2.5 dB over each of the other instrument buses.** | Owner's mix | `LEVELS["drums_bass_over_others"]` |
| L6 | **Guitars against keys: no fixed rule** in church acoustic. Balance them by how the whole mix sounds. **Modern worship: the piano and pads 3.5 LU over the guitars** (the pro mix: piano -8.2, acoustic guitar -11.7); the instrument buses keep their total. | Owner, 2026-11-25; Modern worship: owner, 2026-11-27 ("guitar is the loudest instrument in K72 headphone and I can barely hear the piano") | `BUS_OFFSETS = {}` (simulator); the style's `LEVELS["bus_over"]` (`track_levels`, what Build and the Copilot use) |
| L7 | **Inside a bus, tracks level with each other.** In the drums: kick, snare and cajon level; toms -4, overheads -6, hi-hat -7. | Owner's mix | `DRUM_PARTS` |
| L8 | **Compare each part on its own range** (heard levels): guitars at 4-20 kHz, piano and organ at 300 Hz-3 kHz, vocals at 1-5 kHz, and so on. | Owner, 2026-11-25 | `PERCEIVED_BANDS` |
| L9 | **A learned mix's levels win over the style's rules** for the roles it has. | Claude, 2026-11-27 | `--targets` (`level_lu`) |
| L10 | **An instrument that sits over -6 dB on the strip's peak meter, when nobody meant it, is a mistake and is eased down** (with the human fade, and said in the status line). **Voices and speech are exempt** (the microphones are the main part of a church mix). **A fader the operator raised is intended** and is left. | Owner, 2026-11-27 | `design/TRACK_LABELS_PLAN.md` §0.1 item 1 |
| L11 | **A second lead sits 4 dB under the main lead, in the centre**, so the two leads' harmonies overlap. When two or more tracks are labelled Lead vocal, the louder over the first 10 s of singing is kept as the main lead; the others are second leads, 4 dB under it (owner, 2026-11-28; first 2), ridden like a vocal. | Owner, 2026-11-27 | `LEVELS["second_lead_under_lead"]`, `copilot.pick_main_lead`, `SECOND_LEAD` |
| L12 | **The drum kit is set once and held, never ridden.** Toms first (a fill after silence looked like a surge: 44 catches in 20 min); then the whole kit (riding the snare and hi-hat with the arrangement made them pump: the snare 10 reversals of up to 6 dB in 20 min). The start balances the kit (B7); the bass, voices and other instruments are still ridden. | Claude as the engineer, 2026-11-27/28 (rig runs 1 and 9) | `mixbot.NOT_RIDDEN` |

## T: Tone and EQ

| ID | Rule | Source | Code |
|---|---|---|---|
| T1 | **Learn the sound, not the settings.** Judge each part by what it sounds like at every frequency after processing. Another recording needs other moves to reach the same sound. | Owner, 2026-11-25 | learned shapes; `engine.fit_to_target` |
| T2 | **Nothing under 100 Hz except the low end.** Every track but the drums and the bass gets a 48 dB/octave low cut at 100 Hz. | Owner, 2026-11-25 | `LOW_FLOOR` |
| T3 | **Kick and bass always give a good 50-100 Hz:** the mix's 50-100 Hz band at least 3 dB over its 100 Hz-10 kHz. | Owner, 2026-11-25 | `LOW_END` |
| T4 | **Vocal clarity by cutting:** cut the nasal and resonant frequencies, then add air with a high shelf. Don't boost the presence. | Owner, 2026-11-25 | the vocal targets, `AIR` |
| T5 | **BGVs:**<ul><li>high-pass at 175 Hz</li><li>a wide -2 dB at 3.5 kHz, room for the lead's words</li><li>-3 dB from 9 kHz up: darker, further back</li></ul> | BGV guide, owner-approved | `BGV_GROUP` |
| T6 | **Guitar: just the sparkle**, not a big full sound. | Owner, 2026-11-25 | the guitar targets |
| T7 | **Never cut a part's home bands:**<ul><li>kick and cajon below 200 Hz</li><li>bass below 150 Hz</li><li>snare at 150-300 Hz</li><li>toms at 80-250 Hz</li></ul> | Standard practice | `SPACE_PROTECT` |
| T8 | **Fix a poor source** (a toy-sounding piano is warmed and shaped). That fixes the source; it doesn't make a rule for the instrument. | Owner, 2026-11-25 | — |
| T9 | **Take out the box.** A vocal that sounds a little "in a box" has a fixed resonance in 500-800 Hz: a peak that stays whatever note is sung (the room or the mic), unlike the voice's harmonics, which move. Cut it narrow (Q about 4), about 3 dB, and never lift that zone on a vocal. If there is no narrow peak but a broad build-up over the voice's own tone curve, cut wide instead (Q about 1.4), about 3 dB, at its centre. Easter 2026-10-18 (found with a 1/24-octave scan):<ul><li>**The lead**: narrow, **655 Hz**, +9.3 dB over its neighbours in the raw stem (Elevation's lead about +0.6)</li><li>**A BGV**: narrow, **655 Hz**, +6.6 dB. The same frequency on two mics, so it's the stage or the room</li><li>**The pastor**: no narrow peak; a broad build-up centred at **520 Hz**, +7.2 dB over his own tone curve: cut wide</li></ul>For the BGV and the pastor the owner then chose the full Elevation EQ match instead of the box cut alone (2026-11-27). The match takes 7-11 dB out of 500 Hz, which covers the box. | Owner, 2026-11-27, A/B against Elevation's "Alleluia": "a little bit the sound like I'm in the box… about 3 dB"; "apply the same to the others" | a lab tool (fixed resonances); the vocal match recipe, a lab tool |
| T10 | **Match a reference's colour, never its register.** When a reference vocal is sung higher than our singer, its lean low end is the voice, not the EQ. Keep our singer's chest: no cut deeper than 3 dB below 300 Hz, beyond a rumble high-pass at about 100 Hz. A match never boosts 1.2-5 kHz either (T4): heavy compression doesn't excuse a presence boost. Otherwise the voice goes thin and pushed at 2-3 kHz, the **telephone** sound. | Owner, 2026-11-27: "the lead sounds boxy or like a phone call". The Elevation match had cut his 160-250 Hz by 6-14 dB (the lead's notes sit around 190 Hz, Elevation's around 300) and lifted 1.8-3.6 kHz by 2-4 dB | a lab tool (the lead's curve limits) |
| T11 | **Modern worship's tone benchmarks:** the lead vocal sounds like Elevation's ("Alleluia" vocal stem), the BGVs the same 3 dB darker from 5 kHz up (T5's rule), the piano like an Elevation piano playthrough ("Thank God I'm Free"). The colour is matched, never the register (T10, the notches too). Learned from the references' sound per frequency; "Learn from a mix…" still wins. | Owner, 2026-11-27: "these settings like Elevation and piano benchmark are for modern worship preset" | `tools/automix/targets-modern-worship.json` (a lab tool), `styles.TARGETS` |
| T12 | **Nothing under 100 Hz except the kick and the bass.** Every other part (the drums included: overheads, toms, snare) gets a 48 dB/oct high-pass at 100 Hz; the hi-hat at 350 Hz. The kick, cajon and bass keep their lows: a learned high-pass on them (89 Hz on the bass, from a pro mix's target) is left out for a 30 Hz subsonic cut. | Owner, 2026-11-27 | `LOW_FLOOR` (`per_role`), `engine.enforce_floor`, `engine.keep_lows` |
| T13 | **Every part has its home band, where it is the king.** The piano is the king at 1 kHz: it is never cut there and gets +1.5 dB; the guitars and the vocals are never boosted there and get -2 dB (a deeper cut already there stays). For space and headroom. More kings are added as the owner names them. | Owner, 2026-11-27 ("piano is the only king in 1K") | `FREQUENCY_KINGS`, `engine.enforce_kings`, `engine.king_limits` (the tone layer) |
| T14 | **Cut each part's top ringing frequencies 3-6 dB.** The whole usable range (100 Hz-10 kHz; the hi-hat from 350 Hz) is searched for the most prominent narrow peaks (2 dB or more over their neighbours), at least a third of an octave apart, each cut by its bump plus 1 dB, 3 to 6 dB, Q 4: three for an instrument. Never in what makes the part itself: the kick's 40-90 Hz, the bass's 40-130 Hz, the toms' note, the snare's body and fat (150-450 Hz; its other ring cuts at most 3 dB: the owner, 2026-11-28, "the snare sounds thin": a -6 dB cut at 445 Hz had taken 10 dB out of its 250-500 Hz), the leads' 2.5-4 kHz, a king's home band. A voice's warm body (400 Hz-1 kHz) at most 4 dB. **Vocals:** the owner's honk (900 Hz-1.1 kHz) is always cut at least 3 dB, plus at most one more fixed cut; the rings that move with the notes are the desk's **Resonance** effect's (after the cut EQ, before the compressor: down up to 4 dB, only while a peak rings, 250 Hz-8 kHz). | Owner, 2026-11-27/28 ("cut out their top three ringing resonant frequencies... every instrument as well"); the protected bands and the vocal Resonance: Claude as the engineer, agreed by the owner | `engine.resonance_cuts`, `RESONANCE`, `RING_PROTECTED`, `VOCAL_RESONANCE` |
| T15 | **Rich EQ on two EQs, and character that never fights the benchmark.** Each rack has a cut EQ and a boost EQ, 8 bands each. A part fitted to a benchmark also gets its role's character moves (punch, click, crispness, air, warmth, box), measured on its own sound, but a boost where the benchmark wants less (or a cut where it wants more) by over 1 dB is left out, and so is a ring cut (the vocal honk excepted). The home bands are folded into the benchmark curve before the one fit; nearby bells or shelves of one kind merge. Instruments may lift their bands from 2 kHz up by 3 dB where the reference is brighter (cuts first). | Owner, 2026-11-28 ("the EQs are flat, one band 3 dB down... utilize at least 5 bands... character, flavour, space"); Claude (A/B against the benchmark) | `engine.fit_bands`, `benchmark_gap`, `with_home_bands`, `INSTRUMENT_PRESENCE_DB` |
| T16 | **The kick's weight is low, the toms keep their body.** The kick's punch is boosted at 45-80 Hz (never higher: a kick boosted at 100-130 Hz sounds like a tom); its tom-like tone at 120-250 Hz is cut 2-4 dB when it sticks out; the click at 3-6 kHz. The toms' floor is 60 Hz (a floor tom's note is 80-120 Hz), their note +3 dB, the stick attack +4 dB, the box at 300-600 Hz cut. | Owner, 2026-11-28 ("toms sound cheap and kick sounds tom") | `rules.json` kick, tom; `LOW_FLOOR.per_role` |

## D: Dynamics

| ID | Rule | Source | Code |
|---|---|---|---|
| D1 | **BGVs are consistent:** no dynamics wanted. | Owner, 2026-11-25 | `VOCAL_COMP` |
| D2 | **The lead is consistent but may rise up to 3 dB** when the song asks for it (4 dB is too much). | Owner, 2026-11-25 | `VOCAL_COMP`, the styles' "lead may rise" |
| D3 | **The kick punches first:** its compressor attack is about 30 ms. The bass ducks 4 dB on each kick hit. | Owner's rules | `mixrules.duck` (simulator only) |
| D4 | **No make-up gain on instruments:** a level change is a real level change, and the Copilot balances after the rack. | Measured, 2026-11-26 (the presets sounded wrong) | `livechain` |

## S: Space

| ID | Rule | Source | Code |
|---|---|---|---|
| S1 | **Shared vocal reverbs:** the lead goes to a Room, the BGVs to a Hall. Instruments keep their own reverb. | Owner, 2026-11-26 | `VOCAL_REVERB` |
| S2 | **Reverb for glue, width and depth.** Cut a reverb's low and high ends to place a part: the more cut, the further away it sounds. | Owner, 2026-11-25 | the reverb returns' lo/hi cut |
| S3 | **A faint delay on the lead** (barely audible is right). It fills the lead out and gives it character. | Owner, 2026-11-25 | `LEAD_DELAY` |
| S4 | **Pans give every part its own space.** Lead, kick, bass, snare and cajon are always in the centre. Positions are not fixed. The Autopilot's start sets them (step "panning"); a pan you set is kept. | Owner, 2026-11-25; the start's pan step 2026-11-27 | `decide_pans`, `startup.pan_items` |
| S5 | **A full kit, as the drummer sits:** the hi-hat hard left and the overhead hard right (two overheads hard left and right); the toms from high (left) to floor (right); kick and snare in the centre. | Owner, 2026-11-27 | `kit_pans`, `HIHAT_PAN`, `OVERHEAD_PAN`, `TOM_PANS` |
| S6 | **The backing vocals never past 50%** left or right, each its own place, so they blend near the lead. A second lead is in the centre (L11). The acoustic goes left of the electric. | Owner, 2026-11-27 | `BGV_PANS`, `decide_pans` |
| S7 | **The drums get a little space:** one shared short Drum room (0.9 s, 10 ms predelay, 300 Hz-7 kHz). Snare and toms send the most, the overheads a little; the kick and hi-hat stay dry. On a full desk (4 returns) an unused return becomes the Drum room. | Owner, 2026-11-27 ("the drums need to sound a little more spacious") | `DRUM_ROOM`, `automix.drum_room` |
| S8 | **No reverb may clash with another part.** Every reverb is cut at both ends (returns 300-350 Hz to 7-8 kHz). An instrument's own reverb is at most 1.2 s and 25% wet, cut under 300 Hz and over 8 kHz, and never on the kick, bass, hi-hat or cajon. | Owner, 2026-11-27 ("too long reverb on the acoustic will clash with other instruments in the same frequency") | `INSTRUMENT_REVERB_LIMITS`, `limit_instrument_reverb` |

## M: The master and the stream

| ID | Rule | Source | Code |
|---|---|---|---|
| M1 | **The stream at -14 LUFS** (YouTube's level), with the limiter's ceiling at -3 dBFS. A louder stream would only be turned down and lose its dynamics. | Research (S9), owner | `STREAM` |
| M2 | **The master chain:** an EQ toward the learned mix's tone, a glue compressor (VCA bus, 2:1, a dB or two), then the limiter last. | Claude, 2026-11-27 | `automix.master_chain` |
| M3 | **Set the master from the mix as built.** Build listens again after its faders are applied, then sets the master. | Claude, 2026-11-27 | `automix.py --mode build` |
| M4 | **It must translate:** to the owner's AKG K72 (light in the bass), AirPods Pro (don't make the top too bright) and a laptop speaker. | Owner, 2026-11-25 | `simulate` translation check |
| M5 | **Set the stream level and leave it.** The master's ride judges the loud part over up to 4 minutes of playing, measured before its own gain (so it never chases its own moves), holds within 1 LU of -14 LUFS, and moves at most 0.1 dB/s within 3 dB of where it was set. Rig run 11 before this: the stream gain swung +2 to +8 dB with the verses and choruses; in a 12-minute closed-loop test the old ride swung 5.8 dB, the new one under 1 dB. | Claude as the engineer, 2026-11-28 | `copilot.MasterRide` (`KEEP_S`, `DEADBAND_LU`) |
| M6 | **The start gives the loudness to the master.** With the kick and bass set by their peaks (G7, H2), the master's loud part is measured for 8 s and the master limiter's gain moves (1 dB steps) so it sits at -14 LUFS. Without peak data the old fader lift remains, aimed from the same 8 s loud part; a Master ending in its limiter holds the ceiling itself. | Claude as the engineer, 2026-11-28 (rig runs 11-12: the lift was 0 dB and the stream sat 3-4 dB under the aim) | `startup.master_loud`, `master_has_limiter` |

## O: Working with the operator

| ID | Rule | Source | Code |
|---|---|---|---|
| O1 | **The Autopilot is the sound engineer; the Copilot is the assistant.** You choose one: Off, Copilot or Autopilot. The Autopilot stays on until you switch it off and keeps the style's benchmarks like an engineer in the middle of a song: small rides, never faders down, never deep mixing. The Copilot never mixes: it catches only what you can't get to in time (a sudden jump, someone speaking alone, the stream about to clip) and gives it back to your fader. Your hand wins in both: a fader you move is kept as you set it. | Owner, 2026-11-27 (replaces "Copilot, not autopilot, while live") | `AUTOPILOT_ENGINEER_PLAN.md`; the engine's engineer and assist profiles |
| O2 | **The Copilot reacts within 50 ms.** It runs in the desk (C++), every 21 ms. | Owner, 2026-11-26 | `copilot-core.hpp` |
| O3 | **A speaker alone on any mic goes to the lead's level** while that lasts. | Owner | `solo_voice` |
| O4 | **The Autopilot's options are only how it starts** (take over what's there; at rehearsal, set up the desk first). Once started it keeps working until switched off. | Owner, 2026-11-27 (replaces "a one-time job") | the Auto switch; `copilot.py --role autopilot` |
| O5 | **After any start, the Autopilot keeps working on what the start set:** the new effects, Build's places, the style and the benchmarks. Stopping a start-from-scratch run undoes it and goes back to the mode you were in. | Owner, 2026-11-27 | `AutoMixBar` |
| O6 | **Build's places are used only where they were built:** on the same tracks with the same roles, and in the same style. Another song's or another style's places are ignored, and the Copilot says so. Full clears them. A new Build is picked up as soon as it is written. | Owner, 2026-11-27 ("no stale memory") | `copilot.follow_build`; the places file's `desk` and `style` stamp |
| O7 | **A change of style or benchmark is passed to the running Autopilot** (it keeps what it learned in this service: your levels, the tone layer's limits). Only a change of mode, or a start from scratch, restarts it. | Owner, 2026-11-27; review 2026-11-27 | the runner's stdin commands |
| O8 | **Every automatic level move fades like a hand on a fader.** It may go big on vocals (-10 to -5 dB is fine), but no move takes less than 1 s, and **big changes fade in slower, within fixed times**: **at most 2 s up to 4 dB, at most 3 s up to 8 dB**, eased in and out, on every track. A move is an automation: it is set to fade and the Autopilot goes on to the next track. Only a surge (a shout, feedback) is caught faster, for safety. | Owner, 2026-11-27: "from -10 dB to -5 dB should take at least 1 second, like what a human would do"; "any big changes should take a fade in slow"; "take at most 2 seconds up to 4 dB, and at most 3 seconds up to 8 dB" | the engine's human fade (design/AUTOPILOT_ENGINEER_PLAN.md §3.3a) |
| O9 | **One mix bot, a bot on every track.** The mix bot hears the whole mix and decides (the lead on top, paired moves inside a bus, the band against the voices, the stream not jumping); each track bot runs its orders as fades by itself and guards its own track at once. Several fades run at the same time. | Owner's idea, 2026-11-27 | `mixbot.py`; `copilot-core.hpp` |
| O10 | **AUX and presentation audio (ProPresenter and the like) stay at 0 dB.** Their fader is held at its default 0 dB and no bot rides, cuts or boosts them, whether the Copilot or the Autopilot is on. | Owner, 2026-11-27 | the "aux" and "presentation" roles |
| O11 | **The Copilot keeps the set levels.** Each track is held within about 2 dB of the level the user (or the preset) set, and anything going over the loudness meter is caught. It never touches EQ or effects. | Owner, 2026-11-27 | `design/TRACK_LABELS_PLAN.md` §0.3 |

### How the Autopilot and the Copilot work together

**The Autopilot sets the desk once and takes its time.** It listens for 30 s and sets every rack. In Build it also records 20 s and builds the balance one part at a time, then listens 10 s more for the Master. That's about a minute, because it must hear the music.

**The Copilot keeps that mix while the band plays.** It is fast and never stops.

- **Where it runs:** inside the desk (C++), on every audio block of 1024 samples, which is every 21 ms.
- **What it hears:** each track's loudness after its rack and before the fader. It keeps two averages: a fast one (50 ms) and a slow one (10 s).
- **The reference:** the lead. That is the track marked Lead vocal, or else the loudest singer.
- **Each track's place:** a level against the lead (LU). It is taken from the first of these that applies:
  1. Build's places, if they were built on this desk and in this style (O6);
  2. the learned mix's level for the track's role;
  3. the style's rules (L).
- **Riding:** when a track's slow level is more than 1 dB from its place, the Copilot moves that track's automatic gain at 1.5 dB per second until it is within 0.2 dB. A track that isn't playing is held, never pushed up.
- **The surge guard:** a track that jumps more than 6 dB over its place is pulled back within the same block (under 50 ms).
- **A speaker alone on a mic** for 2 s goes to the lead's level (O3).
- **Your fader stays yours:** the automatic gain is added on top of it, and the strip shows "A±x". Switch the Copilot off and its gains fold into the faders, so the mix stays as it is.
- **Its Python side** only sends these rules when they change, and keeps the stream master at -14 LUFS through the limiter's gain, every half second.

## P: Principles

1. **The result is what counts, not the knobs** (T1).
2. **It's church, not a record:** the people singing are heard, so the harmonies are present (L2).
3. **Masked means brought up** (E3), or made room for (E1).
4. **Ask the owner why before turning a choice into a rule.**
5. **Never copy a plug-in's or a DAW's code:** the devices are clean-room, built from the sound alone.

## Open questions

- **Parts that share a role** (two rhythm guitars, a mandolin among acoustic guitars) can't get a hierarchy yet. They need a feature or texture role per part.
- **The drums' level rule** for the owner's church mix has not been answered.
- **BGVs in quiet passages:** the Copilot lifts them, because it holds a constant place. Should a vocal's lift be smaller?
- **The build has not been listened to by the owner yet.** Each Ears rule (E1-E3) needs the owner's verdict.

## History

- **2026-11-27 (full band, the 25 May 2024 stems):**
  - The kit, guitar and BGV pans, set by the start (S4-S6); the second lead (L11); toms never ridden (L12).
  - The Drum room (S7) and no clashing reverbs (S8).
  - The hi-hat high-pass now 350-500 Hz at 48 dB/oct (`rules.json`; the old 12 dB/oct cut at 283 Hz left +26 dB of bleed).
  - The EQ rules for space and headroom: nothing under 100 Hz but the kick and bass (T12), the piano the king at 1 kHz (T13), ringing frequencies cut 3-6 dB (T14).
  - 2026-11-28: the top-3 ring cuts anywhere with protected bands and the Resonance effect on vocals (T14); toms gain staged by their hits (G8); the second lead 4 dB under (L11); the kick and bass by their PEAK at -6 dBFS, not their faders (G7 corrected by the owner; H2), the master's gain takes the loudness; the stream level set on the loud part and held (M5, M6); the start balances by measurement (B7); rich EQ on two EQs with character that never fights the benchmark (T15); the kick's weight low and the toms' body kept (T16); one stream limiter on the Master.
- **2026-11-27:**
  - The box cut on vocals: T9 (from the owner's A/B against Elevation).
  - Match the colour, never the register: T10 (the lead sounded like a phone call).
  - Live gain staging: the gain is set on the loud part (G4) and never raised for a quiet section (G5); the racks are level-matched (G6); the faders are set on the loud part (B6).
  - Gain staging first for every track: G1 (was only when 6 dB off); G3 is the per-track peak ceiling, now -3 (was -6).
  - Kick and bass to -6 dBFS (H2), the -3 dBFS bus ceiling (H3) and the one-by-one virtual build (B1-B5) added.
  - The rulebook started.
- **2026-11-26:** effects only where needed (E4); the rack's order; the shared vocal reverbs (S1); no make-up gain on instruments (D4).
- **2026-11-25:** the owner's stems mix and principles (L2-L8, T1-T8, D1-D2, S2-S4).
- **Superseded:**
  - the first per-track hierarchy (BGVs -6 each, instruments 2 under the BGVs);
  - "BGV group and band each 5 under the lead", then 2 under;
  - the guitars 4 dB under the keyboard (withdrawn 2026-11-25, now L6);
  - a Gain only when 6 dB off (2026-11-26, now G1);
  - gain from the average over the time a part played (2026-11-26, now G4).
