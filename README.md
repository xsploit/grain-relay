# Grain Relay

Grain Relay is a Windows x64 VST3 instrument for MIDI-driven riddim bass. It has two graintable oscillators, dual filters, combs, a shaper, two modulators, ordered stereo inserts, and a clean sine sub that mixes in after the inserts. The WebView2 editor shares the Riddm Rack design and opens on the Synth page. Its oscillator, filter, and modulator previews use the instrument's tables and filter model.

The FX page shows all 30 existing insert types in saved signal order. Use the power control to enable or bypass an insert. Drag the handle to move it, or use the keyboard-accessible move controls. The existing preset format has 16 order ranks, so some permutations of the entire rack cannot be represented. OTT runs after the other effects and before the clean sub is added. [OTT measurements](docs/OTT-Measurements.md)

The preset selector browses factory presets and the user library in `Documents/VST3 Presets/Grain Relay/Grain Relay`. Save Preset As defaults to that user folder, and Refresh Preset List discovers files added while the editor is open. The File menu also opens standard Grain Relay `.vstpreset` files from other folders and returns to the working sound. Each plugin instance stores working drafts per preset in the DAW project state. On the Modulation page, the rack rotaries and switches can be edited and imported Combinator routes can be inspected.

The Windows editor uses the installed Microsoft Edge WebView2 Runtime and serves its assets from inside the VST3 bundle. Use the Native button to switch to the Win32 editor. The plug-in also uses the native editor when WebView2 is unavailable or when the host is started with `GRAIN_RELAY_NATIVE_EDITOR=1`.

## Build

Use Visual Studio 2022 with the C++ desktop workload, CMake 3.25 or later, and a recursive checkout of the Steinberg VST3 SDK pinned to `3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96`. The WebView2 build uses the native x64 SDK files from the `Microsoft.Web.WebView2` NuGet package. CMake checks the current user's NuGet cache. If the package is elsewhere, give its extracted directory as `WEBVIEW2_SDK_DIR`. Configure with `-DGRAIN_RELAY_WEB_EDITOR=OFF` for a native-only build. [Steinberg VST3 SDK](https://github.com/steinbergmedia/vst3sdk/tree/3cdf9ca5d1f5b1b21e0a86832aa4abe55607bd96)

```powershell
nuget install Microsoft.Web.WebView2 -Version 1.0.3800.47 -OutputDirectory packages
cmake -S . -B build -G 'Visual Studio 17 2022' -A x64 -DVST3_SDK_DIR='C:/path/to/vst3sdk' -DWEBVIEW2_SDK_DIR="$PWD/packages/Microsoft.Web.WebView2.1.0.3800.47"
cmake --build build --config Release --target GrainRelay GrainRelayCheck GrainRelayWebCheck GrainRelayPresetCheck GrainRelayInsertCheck validator
$bundle = 'build/VST3/Release/Grain Relay.vst3'
& build/bin/Release/validator.exe $bundle
& build/Release/GrainRelayCheck.exe $bundle
& build/Release/GrainRelayInsertCheck.exe
```

`GrainRelayWebCheck` uses Python with Playwright and the bundled factory presets to drive the embedded editor and validate audio and project recall.

## Local Reason reference sounds

The built-in Original source plays immediately. To enable the local Malström source, build the reference resource from the matching Reason Rack Plugin 12.5.3.8197 and Reason resources on this PC. The tools verify both input hashes before decoding the graintables and reading the modulation curves.

```powershell
py -3.12 -m pip install unicorn==2.1.4
$bank = Join-Path $bundle 'Contents/Resources/Reference.grb'
py -3.12 tools/build_reference_bank.py $bank
py -3.12 tools/extract_malstrom_controls.py (Split-Path $bank)
py -3.12 tools/import_patch.py 'C:/path/to/Riddim_Yonk_1.cmb' 'Riddim_Yonk_1.vstpreset' --bank $bank --report 'Riddim_Yonk_1.json'
& build/Release/GrainRelayPresetCheck.exe $bundle 'Riddim_Yonk_1.vstpreset'
```

The optional control extraction uses the four Malström knob strips from the local Reason resource archive. Without those resources the editor draws its own dials.

To convert a folder of Malström and single-Malström Combinator patches recursively, run the following command. Add another `--pack` for each bank. The converter writes presets, conversion reports, and an import coverage manifest to the output folder.

```powershell
py -3.12 tools/import_folder.py 'converted' --bank $bank --pack 'Malstrom' 'C:/path/to/patches'
```

The converter accounts for one Malström and the supported insert devices in a stereo chain. Its JSON report identifies routing, effect algorithms, or controls that require more work.

## Restore the Windows build

The [0.2.2 backup release](https://github.com/xsploit/grain-relay/releases/tag/v0.2.2) contains the original Windows x64 VST3 bundle used in FL Studio. With your DAW closed, extract the archive and place the complete Grain Relay.vst3 folder in C:\Program Files\Common Files\VST3. The Windows folder may ask for administrator approval. FL Studio lists Grain Relay as an instrument.
