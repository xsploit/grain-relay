#pragma once

#include <filesystem>
#include <memory>
#include <windows.h>

namespace relay {
class Controller;

class WebEditorSurface {
public:
    static constexpr UINT presetDialogMessage = WM_APP + 11;

    WebEditorSurface(HWND window, Controller& controller, std::filesystem::path resources);
    ~WebEditorSurface();
    void refresh();
    void resize();
    void setContentScale(float factor);
    void openPendingPresetDialog();
    bool usingFallback() const;

private:
    class Session;
    std::shared_ptr<Session> session_;
};
}
