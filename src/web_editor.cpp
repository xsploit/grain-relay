#include "web_editor.h"
#include "editor_support.h"
#include "web_editor_config.h"

#include <objbase.h>
#include <WebView2.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <wrl.h>

#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>

namespace relay {
namespace {
using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using WideString = std::unique_ptr<wchar_t,decltype(&CoTaskMemFree)>;
using Steinberg::IPtr;
using Steinberg::Vst::ParamID;
constexpr wchar_t webHost[] = L"grain-relay.local";
constexpr wchar_t editorPage[] = L"https://grain-relay.local/index.html";
constexpr ULONGLONG editorStartupTimeoutMs = 8000;

std::filesystem::path profileDirectory() {
    PWSTR buffer{};
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData,0,nullptr,&buffer))) return {};
    const WideString path(buffer,CoTaskMemFree);
    return std::filesystem::path(path.get()) / L"Grain Relay" / L"WebView2";
}

std::filesystem::path chooseWebPresetFile(HWND parent, bool save) {
    ComPtr<IFileDialog> dialog;
    const auto& clsid = save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog;
    if (FAILED(CoCreateInstance(clsid,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&dialog)))) return {};
    FILEOPENDIALOGOPTIONS options{};
    constexpr COMDLG_FILTERSPEC filter{L"Grain Relay Preset (*.vstpreset)",L"*.vstpreset"};
    if (FAILED(dialog->GetOptions(&options)) ||
        FAILED(dialog->SetOptions(options | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR | FOS_PATHMUSTEXIST |
            (save ? FOS_OVERWRITEPROMPT : FOS_FILEMUSTEXIST))) ||
        FAILED(dialog->SetFileTypes(1,&filter)) || FAILED(dialog->SetDefaultExtension(L"vstpreset"))) return {};
    const auto folder = userPresetDirectory(save);
    ComPtr<IShellItem> initial;
    if (!folder.empty() && SUCCEEDED(SHCreateItemFromParsingName(folder.c_str(),nullptr,IID_PPV_ARGS(&initial)))) {
        if (save) dialog->SetFolder(initial.Get());
        else dialog->SetDefaultFolder(initial.Get());
    }
    if (FAILED(dialog->Show(parent))) return {};
    ComPtr<IShellItem> selection;
    if (FAILED(dialog->GetResult(&selection))) return {};
    PWSTR raw{};
    const HRESULT result = selection->GetDisplayName(SIGDN_FILESYSPATH,&raw);
    const WideString path(raw,CoTaskMemFree);
    return SUCCEEDED(result) && path ? std::filesystem::path(path.get()) : std::filesystem::path{};
}

constexpr int previewPoints = 160;
using DisplayPoints = std::array<float,previewPoints>;

DisplayPoints oscillatorPreview(const Parameters& state, bool reference, bool b) {
    DisplayPoints samples{};
    const float pos = state[b ? indexB : indexA];
    if (reference) {
        const auto* table = ReferenceBank::get().table(choice(state,b ? refWaveB : refWaveA));
        if (!table) return samples;
        const auto& wave = table->wave;
        const auto& band = wave.bands[8];
        if (wave.grainCount < 1 || band.period <= 0) return samples;
        const int grain = static_cast<int>(pos*(wave.grainCount-1));
        float peak = .04f;
        for (int n=0; n<previewPoints; ++n) {
            const float sample = referenceGrainSample(wave,band,grain,n/float(previewPoints-1));
            samples[n] = sample;
            peak = std::max(peak,std::abs(sample));
        }
        for (auto& sample : samples) sample *= .88f/peak;
    } else {
        const auto& bank = WaveBank::get();
        const int wave = choice(state,b ? waveB : waveA);
        for (int n=0; n<previewPoints; ++n)
            samples[n] = bank.sample(wave,WaveBank::bandCount-1,pos*(WaveBank::grainCount-1),
                n/float(previewPoints-1));
    }
    return samples;
}

DisplayPoints modulatorPreview(const Parameters& state, bool reference, bool b) {
    DisplayPoints samples{};
    drawModulatorPreview(reference,choice(state,b ? shapeB : shapeA),[&](const auto& sample) {
        for (int n=0; n<previewPoints; ++n)
            samples[n] = std::clamp(sample(n/float(previewPoints-1)),-1.f,1.f);
    });
    return samples;
}

void writePreview(std::wostream& out, std::wstring_view key, const DisplayPoints& points) {
    out << L",";
    web::quote(out,key);
    out << L":[";
    for (std::size_t n=0; n<points.size(); ++n) {
        if (n > 0) out << L',';
        out << points[n];
    }
    out << L']';
}

struct Preset {
    std::filesystem::path path;
    std::wstring key;
    bool operator==(const Preset&) const = default;
};
}

class WebEditorSurface::Session : public std::enable_shared_from_this<Session> {
public:
    Session(HWND parent, Controller& controller, std::filesystem::path resources)
        : parent_(parent), controller_(&controller), resources_(std::move(resources)),
          assets_(resources_ / L"WebEditor") {
        previous_.fill(-1.f);
    }

    ~Session() {
        stop();
        if (comInitialized_) CoUninitialize();
    }

    void stop() {
        disabled_ = true;
        ready_ = configured_ = false;
        pendingDialog_.reset();
        endGesture();
        if (web_) {
            web_->remove_WebMessageReceived(messageToken_);
            web_->remove_NavigationStarting(navigationToken_);
            web_->remove_NavigationCompleted(navigationCompletedToken_);
            web_->remove_NewWindowRequested(windowToken_);
            web_->remove_ProcessFailed(failureToken_);
        }
        if (view_) view_->Close();
        web_.Reset();
        view_.Reset();
    }

    void start() {
        startedAt_ = GetTickCount64();
        std::error_code ec;
        if (!std::filesystem::is_regular_file(assets_ / L"index.html",ec)) return fallback();
        const auto profile = profileDirectory();
        if (profile.empty() || FAILED(CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED))) return fallback();
        comInitialized_ = true;

        LPWSTR rawVersion{};
        const auto available = GetAvailableCoreWebView2BrowserVersionString(nullptr,&rawVersion);
        const WideString version(rawVersion,CoTaskMemFree);
        if (FAILED(available) || !version) return fallback();
        const auto weak = weak_from_this();
        const auto started = CreateCoreWebView2EnvironmentWithOptions(nullptr,profile.c_str(),nullptr,
            Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                [weak](HRESULT result,ICoreWebView2Environment* environment) -> HRESULT {
                    const auto self = weak.lock();
                    if (!self || self->disabled_ || !IsWindow(self->parent_)) return S_OK;
                    if (FAILED(result) || !environment) {
                        self->fallback();
                        return S_OK;
                    }
                    const auto startingController = environment->CreateCoreWebView2Controller(self->parent_,
                        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                            [weak](HRESULT created,ICoreWebView2Controller* view) -> HRESULT {
                                if (const auto session=weak.lock(); session && !session->disabled_) {
                                    if (SUCCEEDED(created) && view) session->attach(view);
                                    else session->fallback();
                                } else if (view) view->Close();
                                return S_OK;
                            }).Get());
                    if (FAILED(startingController)) self->fallback();
                    return S_OK;
                }).Get());
        if (SUCCEEDED(started)) {
            // Asynchronous COM callbacks may be released after the host frees
            // its VST3 reference. Their code must remain mapped until exit.
            HMODULE pinned{};
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                               editorPage,&pinned);
        } else {
            fallback();
        }
    }

    void resize() {
        RECT bounds{};
        if (view_ && GetClientRect(parent_,&bounds)) {
            view_->put_Bounds(bounds);
            view_->NotifyParentWindowPositionChanged();
        }
    }

    void setContentScale(float factor) {
        contentScale_ = factor;
        ComPtr<ICoreWebView2Controller3> scaled;
        if (view_ && SUCCEEDED(view_.As(&scaled))) {
            scaled->put_BoundsMode(COREWEBVIEW2_BOUNDS_MODE_USE_RAW_PIXELS);
            scaled->put_ShouldDetectMonitorScaleChanges(FALSE);
            scaled->put_RasterizationScale(factor);
        }
    }

    bool usingFallback() const { return disabled_; }

    void tick() {
        if (!ready_ && !disabled_ && GetTickCount64() - startedAt_ >= editorStartupTimeoutMs)
            fallback();
        if (!disabled_) refresh();
    }

    void openPendingPresetDialog() {
        if (!pendingDialog_ || dialogOpen_ || !ready_) return;
        const bool save = *pendingDialog_;
        pendingDialog_.reset();
        dialogOpen_ = true;
        const auto path = chooseWebPresetFile(parent_,save);
        dialogOpen_ = false;
        if (!ready_ || path.empty()) return;
        const auto key = presetKey(path,resources_);
        if (save) {
            if (controller_->savePreset(path,key)) {
                error_.clear();
                if (findPreset(key) < 0) pendingExports_.push_back(path);
            } else {
                error_ = L"The preset could not be saved.";
            }
        }
        else error_ = controller_->openPreset(path,key) ? L"" : L"Select a valid Grain Relay VST3 preset.";
        refresh();
    }

    void refresh() {
        if (!configured_ || !web_) return;
        const auto revision = controller_->parameterEditRevision();
        if (gesture_ && gestureRevision_ != revision) {
            cancelGesture_ = true;
            endGesture();
        }
        if (!gesture_ && ready_) controller_->pollRackTargets();
        if (ready_ && meters_) publishMeters();
        if (const auto failedSave = controller_->takePresetFailure()) {
            error_ = *failedSave ? L"The preset could not be saved." : L"The preset could not be loaded.";
            if (*failedSave) pendingExports_.clear();
        }
        if (std::erase_if(pendingExports_,[](const auto& path) {
                std::error_code error;
                return std::filesystem::is_regular_file(path,error);
            })) rescanPresets();

        auto current = previous_;
        for (ParamID id=0; id<paramCount; ++id) {
            const auto param = static_cast<Param>(id);
            if (web::visible(param)) current[id] = normalise(param,controller_->getParamNormalized(id));
        }
        const auto& key = controller_->activePresetKey();
        const int preset = findPreset(key);
        const int factory = findPreset(controller_->factoryPresetKey());
        const bool working = controller_->hasWorkingPatch();
        const bool busy = !controller_->canEditParameters();
        const auto name = key.size() > 2 && (key.starts_with(L"F:") || key.starts_with(L"P:"))
            ? std::filesystem::path(key.substr(2)).stem().wstring() : L"Working Sound";
        if (!forceRefresh_ && !resyncParam_ && !presetsDirty_ && revision == lastRevision_ &&
            current == previous_ && key == lastKey_ && factory == lastFactory_ &&
            working == lastWorking_ && busy == lastBusy_ && error_ == lastError_)
            return;

        const bool available = ReferenceBank::get().available();
        const bool reference = available && current[soundSource] >= .5f;
        const auto changed = [&](Param id) { return current[id] != previous_[id]; };
        std::wostringstream out;
        out.imbue(std::locale::classic());
        out << std::boolalpha << std::setprecision(std::numeric_limits<float>::max_digits10)
            << LR"({"type":"values","items":[)";
        bool first = true;
        for (ParamID id=0; id<paramCount; ++id) {
            const auto param = static_cast<Param>(id);
            if (!web::visible(param)) continue;
            if (!forceRefresh_ && resyncParam_ != param && !changed(param) && !readoutChanged(param,changed)) continue;
            if (!first) out << L',';
            first = false;
            out << L'[' << id << L',' << current[id] << L',';
            web::quote(out,editorDisplayValue(*controller_,current,reference,param,current[id]));
            out << L']';
        }
        out << LR"(],"preset":)" << preset << LR"(,"factory":)" << factory << LR"(,"presetName":)";
        web::quote(out,name);
        out << LR"(,"working":)" << working << LR"(,"busy":)" << busy << LR"(,"bankAvailable":)" << available
            << LR"(,"revision":)" << revision << LR"(,"catalogRevision":)" << catalogRevision_
            << LR"(,"cancelGesture":)" << cancelGesture_
            << LR"(,"error":)";
        web::quote(out,error_);
        if (presetsDirty_) {
            out << LR"(,"presets":[)";
            bool firstPreset = true;
            for (const auto& item : presetLabels()) {
                if (!firstPreset) out << L',';
                firstPreset = false;
                out << LR"({"name":)";
                web::quote(out,item.name);
                out << LR"(,"group":)";
                web::quote(out,item.group);
                out << L'}';
            }
            out << L']';
        }
        if (forceRefresh_ || changed(soundSource) || changed(indexA) || changed(waveA) || changed(refWaveA))
            writePreview(out,L"waveA",oscillatorPreview(current,reference,false));
        if (forceRefresh_ || changed(soundSource) || changed(indexB) || changed(waveB) || changed(refWaveB))
            writePreview(out,L"waveB",oscillatorPreview(current,reference,true));
        if (forceRefresh_ || changed(soundSource) || changed(shapeA))
            writePreview(out,L"modA",modulatorPreview(current,reference,false));
        if (forceRefresh_ || changed(soundSource) || changed(shapeB))
            writePreview(out,L"modB",modulatorPreview(current,reference,true));
        if (forceRefresh_ || changed(fModeA) || changed(cutoffA) || changed(resA)) {
            out << LR"(,"filterA":)";
            web::writeFilterPreview(out,current,false);
        }
        if (forceRefresh_ || changed(fModeB) || changed(cutoffB) || changed(resB)) {
            out << LR"(,"filterB":)";
            web::writeFilterPreview(out,current,true);
        }
        out << L'}';

        if (FAILED(web_->PostWebMessageAsJson(out.str().c_str()))) {
            fallback();
            return;
        }
        previous_ = current;
        lastKey_ = key;
        lastRevision_ = revision;
        lastFactory_ = factory;
        lastBusy_ = busy;
        lastWorking_ = working;
        lastError_ = error_;
        forceRefresh_ = false;
        presetsDirty_ = cancelGesture_ = false;
        resyncParam_.reset();
    }

private:
    std::vector<web::PresetLabel> presetLabels() const {
        std::vector<web::PresetLabel> labels;
        labels.reserve(presets_.size());
        const auto user = userPresetDirectory();
        for (const auto& item : presets_) {
            const bool factory = item.key.starts_with(L"F:");
            const auto folder = factory ? resources_ / L"Presets" : user;
            const auto group = item.path.parent_path().lexically_relative(folder);
            auto name = factory ? L"Factory" : L"User";
            const auto label = group.empty() || group == L"." ? std::wstring(name) :
                (factory ? group.generic_wstring() : std::wstring(name) + L" / " + group.generic_wstring());
            labels.push_back({item.path.stem().wstring(),label});
        }
        return labels;
    }

    void rescanPresets() {
        std::vector<std::filesystem::path> paths;
        if (!resources_.empty()) addPresetMenu(nullptr,resources_ / L"Presets",paths);
        addPresetMenu(nullptr,userPresetDirectory(),paths);
        std::vector<Preset> updated;
        updated.reserve(paths.size());
        for (auto& path : paths) {
            auto key = presetKey(path,resources_);
            updated.push_back({std::move(path),std::move(key)});
        }
        if (updated != presets_) {
            presets_ = std::move(updated);
            ++catalogRevision_;
            presetsDirty_ = true;
        }
    }

    void publishMeters() {
        const auto bands = controller_->pollOttMeters();
        std::wostringstream out;
        out.imbue(std::locale::classic());
        out << LR"({"type":"ottMeters","bands":[)";
        for (std::size_t i=0; i<bands.size(); ++i) {
            if (i > 0) out << L',';
            const float level = std::isfinite(bands[i].level) ? bands[i].level : 0.f;
            const float gain = std::isfinite(bands[i].gain) ? bands[i].gain : 1.f;
            out << L'[' << level << L',' << gain << L']';
        }
        out << L"]}";
        web_->PostWebMessageAsJson(out.str().c_str());
    }

    template<typename Changed>
    static bool readoutChanged(Param id, Changed changed) {
        if (id == shapeA || id == shapeB) return changed(soundSource);
        if (id == echoDriveType) return changed(echoTubeDrive);
        if (id == rateA) return changed(syncA);
        if (id == rateB || id == riffMacroMin || id == riffMacroMax) return changed(syncB);
        if (id == riffMacro) return changed(syncB) || changed(riffMacroMin) || changed(riffMacroMax);
        if (id == ottTime || id == ottGain || id == ottLowThreshold || id == ottMidThreshold || id == ottHighThreshold)
            return changed(ottCrossover);
        return false;
    }

    void attach(ICoreWebView2Controller* view) {
        view_ = view;
        view_->put_IsVisible(FALSE);
        ComPtr<ICoreWebView2Controller2> colors;
        if (SUCCEEDED(view_.As(&colors))) colors->put_DefaultBackgroundColor({255,19,23,28});
        if (contentScale_) setContentScale(*contentScale_);
        resize();
        if (FAILED(view_->get_CoreWebView2(&web_)) || !web_) return fallback();
        ComPtr<ICoreWebView2_3> resources;
        if (FAILED(web_.As(&resources)) || FAILED(resources->SetVirtualHostNameToFolderMapping(
                webHost,assets_.c_str(),COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND_DENY))) return fallback();

        ComPtr<ICoreWebView2Settings> settings;
        if (SUCCEEDED(web_->get_Settings(&settings))) {
            settings->put_AreDefaultContextMenusEnabled(FALSE);
            settings->put_AreDefaultScriptDialogsEnabled(FALSE);
            settings->put_AreDevToolsEnabled(FALSE);
            settings->put_IsStatusBarEnabled(FALSE);
            ComPtr<ICoreWebView2Settings3> keys;
            if (SUCCEEDED(settings.As(&keys))) keys->put_AreBrowserAcceleratorKeysEnabled(FALSE);
        }

        web_->add_NewWindowRequested(Callback<ICoreWebView2NewWindowRequestedEventHandler>(
            [](ICoreWebView2*,ICoreWebView2NewWindowRequestedEventArgs* args) -> HRESULT {
                return args->put_Handled(TRUE);
            }).Get(),&windowToken_);
        web_->add_NavigationStarting(Callback<ICoreWebView2NavigationStartingEventHandler>(
            [](ICoreWebView2*,ICoreWebView2NavigationStartingEventArgs* args) -> HRESULT {
                LPWSTR raw{};
                const auto result = args->get_Uri(&raw);
                const WideString uri(raw,CoTaskMemFree);
                return args->put_Cancel(FAILED(result) || !uri || std::wstring_view(uri.get()) != editorPage);
            }).Get(),&navigationToken_);
        const auto weak = weak_from_this();
        if (FAILED(web_->add_NavigationCompleted(Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [weak](ICoreWebView2*,ICoreWebView2NavigationCompletedEventArgs* args) -> HRESULT {
                BOOL success = FALSE;
                if (FAILED(args->get_IsSuccess(&success)) || !success)
                    if (const auto self=weak.lock()) self->fallback();
                return S_OK;
            }).Get(),&navigationCompletedToken_))) return fallback();
        web_->add_ProcessFailed(Callback<ICoreWebView2ProcessFailedEventHandler>(
            [weak](ICoreWebView2*,ICoreWebView2ProcessFailedEventArgs* args) -> HRESULT {
                COREWEBVIEW2_PROCESS_FAILED_KIND kind{};
                if (SUCCEEDED(args->get_ProcessFailedKind(&kind)) &&
                    (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED ||
                     kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED ||
                     kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE)) {
                    if (const auto self=weak.lock()) self->fallback();
                }
                return S_OK;
            }).Get(),&failureToken_);
        if (FAILED(web_->add_WebMessageReceived(Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                [weak](ICoreWebView2*,ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                    if (const auto self=weak.lock()) self->receive(args);
                    return S_OK;
                }).Get(),&messageToken_))) return fallback();
        if (FAILED(web_->Navigate(editorPage))) fallback();
    }


    int findPreset(std::wstring_view key) const {
        const auto it = std::ranges::find(presets_,key,&Preset::key);
        return it == presets_.end() ? -1 : static_cast<int>(it-presets_.begin());
    }

    void usePreset(std::size_t index) {
        if (index >= presets_.size()) return;
        const auto& preset = presets_[index];
        error_ = controller_->openPreset(preset.path,preset.key) ? L"" : L"The preset could not be loaded.";
    }

    void stepPreset(bool forward) {
        rescanPresets();
        if (presets_.empty()) return;
        int current = findPreset(controller_->activePresetKey());
        if (current < 0) current = findPreset(controller_->factoryPresetKey());
        const auto count = presets_.size();
        usePreset(current < 0 ? (forward ? 0 : count-1) :
            (static_cast<std::size_t>(current)+(forward ? 1 : count-1)) % count);
    }

    void requestPresetDialog(bool save) {
        if (pendingDialog_ || dialogOpen_) return;
        pendingDialog_ = save;
        if (!PostMessageW(parent_,WebEditorSurface::presetDialogMessage,0,0)) pendingDialog_.reset();
    }

    void receive(ICoreWebView2WebMessageReceivedEventArgs* args) {
        LPWSTR sourceRaw{};
        const auto result = args->get_Source(&sourceRaw);
        const WideString source(sourceRaw,CoTaskMemFree);
        if (FAILED(result) || !source || std::wstring_view(source.get()) != editorPage || disabled_) return;
        LPWSTR messageRaw{};
        const auto received = args->TryGetWebMessageAsString(&messageRaw);
        const WideString message(messageRaw,CoTaskMemFree);
        if (FAILED(received) || !message) return;
        const std::wstring_view data(message.get());
        if (data.size() > 128) return;
        if (data == L"ready") {
            endGesture();
            rescanPresets();
            const auto config = web::makeConfig(*controller_,presetLabels());
            forceRefresh_ = true;
            configured_ = SUCCEEDED(web_->PostWebMessageAsJson(config.c_str()));
            if (configured_) refresh();
            else fallback();
            return;
        }
        if (data == L"painted" && configured_) {
            ready_ = SUCCEEDED(view_->put_IsVisible(TRUE));
            if (!ready_) fallback();
            else InvalidateRect(parent_,nullptr,FALSE);
            return;
        }
        if (!ready_) return;

        std::wistringstream input{std::wstring(data)};
        input.imbue(std::locale::classic());
        std::wstring method;
        input >> method;
        if (method == L"native") {
            fallback();
            return;
        }
        if (method == L"meters") {
            int enabled{};
            if (input >> enabled) {
                meters_ = enabled == 1;
                if (meters_) publishMeters();
            }
            return;
        }
        if (method == L"refreshPresets") {
            rescanPresets();
            refresh();
            return;
        }
        if (method == L"set" || method == L"begin" || method == L"update" || method == L"end") {
            ParamID id{};
            if (input >> id && id < paramCount && web::editable(static_cast<Param>(id)))
                applyParam(method,static_cast<Param>(id),input);
        } else {
            endGesture();
            if (method == L"preset") {
                std::size_t revision{}, index{};
                rescanPresets();
                if ((input >> revision >> index) && revision == catalogRevision_) usePreset(index);
                else {
                    presetsDirty_ = true;
                    error_ = L"The preset list changed. Choose the preset again.";
                }
            } else if (method == L"previous" || method == L"next") {
                stepPreset(method == L"next");
            } else if (method == L"open" || method == L"save") {
                requestPresetDialog(method == L"save");
            } else if (method == L"working") {
                if (controller_->hasWorkingPatch())
                    error_ = controller_->returnToWorkingPatch() ? L"" : L"The working sound could not be restored.";
            } else if (method == L"move") {
                std::size_t from{}, to{};
                if (input >> from >> to)
                    error_ = web::moveModule(*controller_,from,to) ? L"" : L"That insert cannot move to this position.";
            }
        }
        refresh();
    }

    void applyParam(std::wstring_view method, Param id, std::wistream& input) {
        if (gesture_ && gestureRevision_ != controller_->parameterEditRevision()) {
            cancelGesture_ = true;
            endGesture();
        }
        if (method == L"end") {
            if (gesture_ == id) endGesture();
            return;
        }
        if (!controller_->canEditParameters()) {
            forceRefresh_ = true;
            return;
        }
        if (method == L"begin") {
            endGesture();
            beginGesture(id);
            return;
        }
        double number{};
        if (!(input >> number) || !std::isfinite(number) || (method == L"update" && gesture_ != id)) return;
        const auto value = normalise(id,number);
        error_.clear();
        if (method == L"set") {
            endGesture();
            if (id == echoTrigger) return;
            beginGesture(id);
        }
        if (controller_->getParamNormalized(id) != value) controller_->edit(id,value);
        if (method == L"set") endGesture();
    }

    void beginGesture(Param id) {
        gestureRevision_ = controller_->parameterEditRevision();
        gesture_ = id;
        controller_->beginEdit(id);
    }

    void endGesture() {
        if (!gesture_) return;
        const Param id = *gesture_;
        gesture_.reset();
        resyncParam_ = id;
        if (id == echoTrigger && gestureRevision_ == controller_->parameterEditRevision() &&
            controller_->canEditParameters() && controller_->getParamNormalized(id) != 0.)
            controller_->edit(id,0.);
        controller_->endEdit(id);
    }

    void fallback() {
        if (disabled_) return;
        endGesture();
        disabled_ = true;
        configured_ = false;
        ready_ = false;
        if (view_) view_->put_IsVisible(FALSE);
        InvalidateRect(parent_,nullptr,FALSE);
    }

    HWND parent_;
    IPtr<Controller> controller_;
    std::filesystem::path resources_, assets_;
    std::vector<Preset> presets_;
    std::vector<std::filesystem::path> pendingExports_;
    ComPtr<ICoreWebView2Controller> view_;
    ComPtr<ICoreWebView2> web_;
    EventRegistrationToken messageToken_{},navigationToken_{},navigationCompletedToken_{},windowToken_{},failureToken_{};
    Parameters previous_{};
    std::optional<Param> gesture_, resyncParam_;
    std::optional<bool> pendingDialog_;
    std::optional<float> contentScale_;
    ULONGLONG startedAt_ = 0;
    std::size_t catalogRevision_ = 0;
    Steinberg::int64 gestureRevision_ = -1, lastRevision_ = -1;
    std::wstring lastKey_, error_, lastError_;
    int lastFactory_ = -1;
    bool lastBusy_ = false, lastWorking_ = false, forceRefresh_ = true, dialogOpen_ = false;
    bool presetsDirty_ = false, cancelGesture_ = false;
    bool comInitialized_ = false, configured_ = false, ready_ = false, disabled_ = false, meters_ = false;
};

WebEditorSurface::WebEditorSurface(HWND window, Controller& controller, std::filesystem::path resources)
    : session_(std::make_shared<Session>(window,controller,std::move(resources))) {
    session_->start();
}

WebEditorSurface::~WebEditorSurface() { session_->stop(); }
void WebEditorSurface::refresh() { session_->tick(); }
void WebEditorSurface::resize() { session_->resize(); }
void WebEditorSurface::setContentScale(float factor) { session_->setContentScale(factor); }
void WebEditorSurface::openPendingPresetDialog() {
    const auto session = session_;
    session->openPendingPresetDialog();
}
bool WebEditorSurface::usingFallback() const { return session_->usingFallback(); }
}

