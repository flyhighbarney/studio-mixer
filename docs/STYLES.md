# Auto Mix styles

Owner request, 2026-11-26: style presets so the autopilot sets EQ, compression, reverb and levels in a style's direction: rock, church rock, church acoustic, gospel acoustic, pop and indie. Church acoustic is the owner's own mix and rules, as taught on 2026-11-24 and 25.

**Code:** `studio-mixer/tools/automix/styles.py`.

**Use:** `automix.py --style church-rock --mode full|fix|copilot`, `copilot.py --style …` and `simulate.py --style …`.

**Default:** `church-acoustic`.

**The rules themselves** (gain staging, headroom, the build, levels, tone, dynamics, space) are in [MIXING_RULES.md](MIXING_RULES.md). This file has only what each style changes.

## How a style works

Church acoustic changes nothing. Each other style is a set of changes on top of it:

- the level balance (`LEVELS`, the copilot's `GROUP_LEVELS`)
- the vocal and instrument compressors
- saturation and Air
- decay and send of the shared vocal reverbs
- the lead's delay
- the low-end target
- a few extra EQ bands per role. Cuts go into the subtractive EQ and boosts into the additive EQ, still within EQ Eight's eight bands.

Two rules stay the same in every style:

- **Reverb types:** the lead's shared reverb is a Room and the BGVs' a Hall. Each style changes only their decay and send.
- **Stream loudness:** the master stays at -14 LUFS. YouTube turns louder streams down, so a louder master would only lose dynamics.

A learned target, such as the owner's desk, still shapes each track's EQ. The style's bands add on top of it.

## The styles

| | Church acoustic | Church rock | Rock | Gospel acoustic | Pop | Indie |
|---|---|---|---|---|---|---|
| BGV bus vs lead (after the lead's lift) | -2.5 | -5.0 | -6.0 | -1.5 | -8.5 | -3.5 |
| Vocals over the band | +1.0 | 0.0 | -0.5 | +1.0 | +2.0 | 0.0 |
| Lead lift | +1.0 | +1.5 | +1.5 | +1.0 | +2.0 | +0.5 |
| Drums+bass over other instruments | +2.5 | +3.0 | +3.5 | +2.0 | +3.0 | +1.5 |
| Lead compressor ratio | 3:1 | 3.5:1 | 4:1 | 4:1 | 4:1 (10 ms attack) | 2:1 |
| Lead may rise (dB) | 3 | 3 | 3 | 3 | 2 | 4 |
| Lead room: decay, send | 1.0 s, -14 | 1.4 s, -12 | 0.9 s, -16 | 1.3 s, -14 | 1.0 s (40 ms pre), -15 | 1.8 s, -13 |
| BGV hall: decay, send | 2.2 s, -9 | 2.5 s, -9 | 1.8 s, -11 | 2.6 s (darker), -8 | 1.8 s (darker), -11 | 2.8 s, -9 |
| Lead delay | 250 ms, -30 | 250 ms, -24 | 250 ms, -26 | 250 ms, -30 | 110 ms slap, -24 | 333 ms, -26 |
| Saturation | bass 8, kick 4, lead 3 (40 %) | bass 10, kick 5 | bass 12, kick 6, snare 4 | kick, snare, organ, piano | lead 10 % wet | gentle |
| Low end (50-100 Hz over the rest) | +3 | +4 | +4 | +3 | +4 | +2.5 |

The extra EQ bands per role are in `styles.py`. Some examples:

- **Church rock:** vocal -2 dB at 500 Hz; kick +3 dB at 60 Hz and +2 dB at 1 kHz.
- **Rock:** kick +3 dB at 3.5 kHz; bass high shelf -3 dB from 3 kHz.
- **Gospel:** organ high-pass at 120 Hz, -2 dB at 300 Hz, +1.5 dB at 2 kHz.
- **Pop:** vocal +1 dB at 3.5 kHz; acoustic guitar and keys shelf at 12 kHz.
- **Indie:** acoustic guitar -1.5 dB at 250 Hz.

## Modern worship (2026-11-27)

Bethel / Hillsong / Elevation. Its balance was measured on a professional mix's stems ("Just A Dream"; the stems sum exactly to the demo):

| Group | Against the lead |
|---|---|
| BGV bus | -4.8 |
| Band against all voices | +0.8 |
| Drums | -4.2 |
| Bass | -5.1 |
| Guitars (6 parts) | -2.4 |
| Piano + organ | -6.8 |
| Pad | -8.1 |

The rest of the sound:

- **Lead:** a 1.6 s room and a dotted-eighth delay (470 ms, -22 dB).
- **BGVs:** a 2.8 s hall, sent at -8 dB.
- **Vocals:** airy.
- **Low end:** strong, +4.5 dB.
- **EQ:** pads cut below 150 Hz.
- **Tone benchmarks** (owner, 2026-11-27): the style brings its own targets, `tools/automix/targets-modern-worship.json`, used whenever no mix to learn from is chosen:
  - lead vocal: Elevation's "Alleluia" vocal stem (median pitch 298 Hz, so rule T10 keeps a lower singer's chest);
  - BGVs: the same, 3 dB darker from 5 kHz;
  - piano: an Elevation piano playthrough ("Thank God I'm Free");
  - the other instruments: the "Just A Dream" stems.
  Shapes only; the style's bus rules set the levels. Rebuilt by a lab tool.
- **Piano over the guitars:** the keyboard and keys buses sit 3.5 LU over the guitars (`LEVELS["bus_over"]`), as in the pro mix, where the piano is 3.5 over the acoustic guitar. Before this every non-drum bus was level, so the guitar (bright, steady) was the loudest instrument on the AKG K72 and the piano was barely heard.

On the scrambled stems, Autopilot came within tone 0.3-0.5 dB rms and balance 3.6 dB rms of the demo.

## Sources

The research was done 2026-11-26 from public guides, paraphrased. Sourcing is thin: almost no guide gives dB level offsets, and none gives worship-band numbers (Hillsong, Bethel, Elevation), gospel organ settings or indie-specific settings. Numbers not tied to a source below are starting points to tune by ear and by the owner's renders.

| Key | Source | What it gave |
|---|---|---|
| S1 | ProSoundWeb, [worshipful mix with vocals front and center](https://www.prosoundweb.com/making-it-sing-creating-a-worshipful-mix-with-pristine-sounding-vocals-front-and-center/2/) | lead HPF 100-200 Hz, -2-3 dB at 200-250 Hz, +1-2 dB shelf near 5 kHz; 2:1-4:1, 3-6 dB GR; BGVs warmer, warm hall; reverb return 200 Hz-4 kHz |
| S2 | ProSoundWeb, [That Modern Church Sound](https://www.prosoundweb.com/that-modern-church-sound/) | church rock: vocals on top, restrained electrics, kick/bass ducking; vocal HPF 150, cut 500, notch 1 kHz; kick 60/80 Hz + 1 kHz click; snare +250/-500; bass 2 kHz definition |
| S3 | [Pop vocal chain guide](https://bchillmix.com/blogs/news/mix-vocals-like-sabrina-carpenter) | pop: HPF 70-90, box cut 200-350, presence 3-4 kHz, air 10-12 kHz; 2:1-3:1, 10-30 ms attack, 3-5 dB GR; saturation 5-10 % wet; plate 0.7-1.2 s, 20-60 ms predelay; slap 80-120 ms; BGV doubles 6-9 dB under the lead, darker reverb |
| S4 | Major Mixing, [mixing gospel music](https://majormixing.com/mixing-gospel-music) | gospel: crowded 100-300 Hz (organ, keys, choir); bass compressed more; lead two compressors; organ swells ridden, not compressed; bigger, darker hall on the choir; saturation on drums |
| S6 | SoundGirls, [approaching acoustic mixes](https://soundgirls.org/approaching-acoustic-mixes/) | indie/folk: share the mid-lows between voice and guitar; guitar plate ~1.2 s; long plate on the lead used sparingly; soft triplet delay |
| S8 | [Church Production](https://www.churchproduction.com/daily411/building-a-rock-solid-audio-mix/), [Shure church sound](https://www.shure.com/en-US/insights/professional-mixing-tips-for-church-sound) | build from drums and bass up; bass HPF 60-80; guitars rolled off above 8-10 kHz; cut ~600 Hz on vocal and kick |
| S9 | [Waves on LUFS](https://www.waves.com/how-many-lufs-should-my-master-be), [Sound On Sound, Ian Shepherd](https://www.soundonsound.com/techniques/ian-shepherd-loudness-dynamics) | loudness by genre (not used: the stream stays at -14 LUFS) |
| S11 | [Premier Guitar low end](https://www.premierguitar.com/diy/recording-dojo/creating-a-powerful-low-end), [Sound On Sound metal](https://www.soundonsound.com/techniques/mixing-metal) | rock: bass shelf ~67 Hz, 80 Hz, ~220 Hz, roll-off above 3 kHz; snare 150-250 / cut 400-600 / crack 2-5 kHz; vocal energy under ~10 kHz |
| S12 | [Mastering The Mix, acoustic guitars](https://www.masteringthemix.com/blogs/learn/everything-you-need-to-know-about-mixing-acoustic-guitars) | acoustic guitar 2-3:1, slow attack, fast release, 2-5 dB GR; 12 kHz shelf |

## Not checked yet

- No style has been listened to. Each needs the owner's ear, ideally against a reference song in that style. The simulator's `--target-from` takes a song as the master's tonal target.
- The level numbers for church rock, rock, gospel and indie are inferences, not sourced.
