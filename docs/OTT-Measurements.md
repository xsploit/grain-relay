# OTT measurements

Grain Relay places its original three-band compressor after the Reason-style inserts and before the direct sub is mixed in. It is off by default. The existing MClass Compressor is a separate insert.

The reference was the public Shrub browser audio engine. The probe instantiated the shipped WebAssembly module, published a sine oscillator and one effect, then rendered 128-frame blocks with fresh state for each setting. It read the published level, gain, and threshold meters for each band. The module SHA-256 was `6CE3BA1E76DB60E577E688389EA689567BE145D094A636E39D55DBCEDFFBACB8`. [Shrub operation guide](https://shrub.audio/guide/#fx-the-effects-rack)

- The two gain curves per band use a 4:1 downward ratio and a user-set upward slope. The downward thresholds are the square of the normalized threshold control times −135.2, −120.8, and −142 dB. The upward thresholds are lower by 7, 11.6, and 5.3 dB. Depth scales the combined gain change in dB, followed by the measured −40 and +36 dB limits.
- The formulas predict 387 published gain readings from 129 sustained-tone and control combinations within 0.002 dB when given the web engine's detector levels. This comparison checks the static gain law.
- A 51-note sweep put the crossovers near 130 Hz and 2.55 kHz. Grain Relay uses fourth-order Linkwitz–Riley filters at those frequencies with phase compensation on the low band.
- Time displays approximately `0.1 + 1000 × value²` ms. At 10.1, 90.1, 250, and 1000 displayed ms, the captured mid-band meter decayed exponentially after note-off. Grain Relay uses a stereo-linked peak detector and a release time based on that decay. Exact transient gain, stereo detection, and crossover phase in Shrub remain unverified.
- The VST3 host check verified audible processing, exact dry output at zero mix, editor control and preset state, and sample-for-sample clean-sub output with all OTT wet audio muted.

## Xfer OTT 1.3.7

Classic and Clean use the crossover response of the locally installed Xfer OTT VST3. The installed plugin was probed through the VST3 audio processor with separate low, mid, and high paths. All 18 standalone Grain Relay impulse comparisons across 44.1, 48, and 96 kHz stayed within `1.69e-7` absolute sample error after aligning the reference's two-sample startup delay. Grain Relay keeps its existing 64-sample latency.

The Xfer modes use measured input, output, and band gain laws, a ±24 dB band threshold range, independent upward and downward enable switches, and the measured dry and wet Depth curves. At 100% Time the measured energy release times were about 32.36 ms for mid and 15.16 ms for high. The implementation estimates low release at 32.36 ms. The release scales by the displayed Time ratio with a 10 ms minimum, and the attack uses a 10 ms energy estimate. The linked envelope, thresholds, and gain smoothing still need waveform comparisons on mixed-band transients and parameter changes. The source archive's `Evidence/OTT-REFERENCE.md` records the probes and the test commands.
