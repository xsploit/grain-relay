#pragma once

#include "plugin.h"
#include "ReferenceBank.h"
#include "modulation.h"
#include "waves.h"

#include <windows.h>
#include <commdlg.h>
#include <shlobj.h>
#include <cwchar>
#include <memory>

namespace relay {
inline std::wstring presetKey(const std::filesystem::path& path,
                              const std::filesystem::path& resources) {
    const auto normalized = path.lexically_normal();
    if (!resources.empty()) {
        const auto relative = normalized.lexically_relative(resources / L"Presets");
        if (!relative.empty() && *relative.begin() != L"..")
            return canonicalPresetKey(L"F:" + relative.native());
    }
    return L"P:" + normalized.native();
}

inline std::filesystem::path userPresetDirectory(bool create = false) {
    PWSTR documents{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents,0,nullptr,&documents))) return {};
    const std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)> owned(documents,CoTaskMemFree);
    const auto path = std::filesystem::path(owned.get()) / L"VST3 Presets" / L"Grain Relay" / L"Grain Relay";
    if (create) {
        std::error_code error;
        std::filesystem::create_directories(path,error);
        if (error) return {};
    }
    return path;
}

inline void addPresetMenu(HMENU menu, const std::filesystem::path& folder,
                          std::vector<std::filesystem::path>& paths, int depth = 0) {
    if (folder.empty() || depth == 6) return;
    std::vector<std::filesystem::path> entries;
    std::error_code error;
    for (auto it = std::filesystem::directory_iterator(folder,error);
         !error && it != std::filesystem::directory_iterator(); it.increment(error))
        entries.push_back(it->path());
    std::sort(entries.begin(),entries.end());
    for (const auto& entry : entries) {
        std::error_code statusError;
        const auto status = std::filesystem::symlink_status(entry,statusError);
        if (statusError) continue;
        if (std::filesystem::is_directory(status)) {
            if (!menu) {
                addPresetMenu(nullptr,entry,paths,depth + 1);
                continue;
            }
            const auto sub = CreatePopupMenu();
            if (!sub) continue;
            addPresetMenu(sub,entry,paths,depth + 1);
            if (!GetMenuItemCount(sub) || !AppendMenuW(menu,MF_POPUP,reinterpret_cast<UINT_PTR>(sub),entry.filename().c_str()))
                DestroyMenu(sub);
        } else if (std::filesystem::is_regular_file(status) && _wcsicmp(entry.extension().c_str(),L".vstpreset") == 0) {
            if (!menu || AppendMenuW(menu,MF_STRING,100 + paths.size(),entry.stem().c_str()))
                paths.push_back(entry);
        }
    }
}

inline std::filesystem::path choosePresetFile(HWND owner, bool save) {
    std::array<wchar_t,32768> filename {};
    OPENFILENAMEW dialog {};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = owner;
    dialog.lpstrFilter = L"Grain Relay Preset (*.vstpreset)\0*.vstpreset\0\0";
    dialog.lpstrFile = filename.data();
    dialog.nMaxFile = static_cast<DWORD>(filename.size());
    dialog.lpstrDefExt = L"vstpreset";
    const auto userDirectory = userPresetDirectory(save);
    std::error_code error;
    if (!userDirectory.empty() && std::filesystem::is_directory(userDirectory,error))
        dialog.lpstrInitialDir = userDirectory.c_str();
    dialog.Flags = OFN_NOCHANGEDIR | OFN_PATHMUSTEXIST |
        (save ? OFN_OVERWRITEPROMPT : OFN_FILEMUSTEXIST);
    if (!(save ? GetSaveFileNameW(&dialog) : GetOpenFileNameW(&dialog))) return {};
    return filename.data();
}

inline std::wstring editorDisplayValue(Controller& controller, const Parameters& values,
                                       bool reference, Param id, double value) {
    if (id >= bvCvInput01 && id <= bvCvInput16) {
        const auto port = static_cast<unsigned>(std::lround(value*specs[id].steps));
        return port == 0 ? L"Unplugged" : L"CV Port " + std::to_wstring(port);
    }
    if (id == echoDriveType && value == 0.)
        return values[echoTubeDrive] >= .5f ? L"Saved Tube" : L"Saved Limiter";
    if (id == ottTime || id == ottGain || id == ottLowThreshold || id == ottMidThreshold ||
        id == ottHighThreshold) {
        Steinberg::Vst::String128 text {};
        if (controller.getParamStringByValue(id,value,text) == Steinberg::kResultOk)
            return {std::begin(text),std::find(std::begin(text),std::end(text),0)};
    }
    if (reference && (id == shapeA || id == shapeB))
        return L"Curve " + std::to_wstring(1+static_cast<int>(std::round(value*specs[id].steps)));
    if (id == rateA || id == rateB || id == riffMacro || id == riffMacroMin || id == riffMacroMax) {
        const float rate = id == riffMacro
            ? std::lerp(values[riffMacroMin],values[riffMacroMax],static_cast<float>(value))
            : static_cast<float>(value);
        const int detent = modulation_reference::envelopeIndex(rate);
        if (values[id == rateA ? syncA : syncB] >= .5f) {
            constexpr std::array periods {L"16 beats",L"12 beats",L"8 beats",L"7 beats",
                L"6 beats",L"5 beats",L"4 beats",L"3 beats",L"2 beats",L"1.5 beats",
                L"1/4",L"1/8 dot",L"1/8",L"1/8 tri",L"1/16",L"1/32"};
            return periods[(15*detent)/127];
        }
        if (!detent) return L"Hold";
        wchar_t hertz[32];
        const double frequency = modulation_reference::freeIncrement(detent,48000.)*48000./64.;
        std::swprintf(hertz,std::size(hertz),L"%.2f Hz",frequency);
        return hertz;
    }
    return displayValue(id,value);
}

inline float referenceGrainSample(const ReferenceWave& wave, const ReferenceBand& band,
                                  int grain, float phase) {
    const auto offset = std::int64_t{band.grid} + std::int64_t{grain}*band.period;
    const auto i = offset+static_cast<int>(phase*(band.period-1));
    return i >= 0 && static_cast<std::size_t>(i) < wave.pcm.size()
        ? wave.pcm[static_cast<std::size_t>(i)]/32768.f : 0.f;
}

template<typename Draw>
void drawModulatorPreview(bool reference, int shapeId, Draw draw) {
    if (reference) {
        const auto* shape = ReferenceBank::get().shape(shapeId);
        if (shape && !shape->knots.empty()) {
            modulation_reference::Lfo lfo;
            const modulation_reference::Curve curve {shape->knots.data(),shape->knots.size(),shape->linear};
            draw([&](float phase) {
                lfo.seek(curve,phase*shape->knots.back().phase,true);
                return lfo.value(curve);
            });
        }
    } else {
        Lfo lfo;
        draw([&](float phase) {
            return lfo.tick(shapeId,0.f,true,false,120.f,48000.,true,15.99999*phase);
        });
    }
}
}
