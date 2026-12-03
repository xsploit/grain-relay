// Exercise Chromium inside the normal VST3 editor, with controller/processor
// connections and automation delivery supplied by the SDK test host.
#include <winsock2.h>
#define main grain_relay_native_checks_main
#include "host.cpp"
#undef main

#include "base/source/fobject.h"
#include "pluginterfaces/gui/iplugviewcontentscalesupport.h"
#include <objbase.h>

#include <chrono>
#include <cstdint>
#include <set>

namespace {
namespace fs = std::filesystem;

const char browserDriver[] = R"PY(
import ctypes
from ctypes import wintypes
import pathlib
import re
import shutil
import sys
import threading
import time
import urllib.request
from playwright.sync_api import Error, expect, sync_playwright

port, action, capture, owner, ui_thread = sys.argv[1:]
debugger = 'http://127.0.0.1:' + port
deadline = time.monotonic() + 35
while time.monotonic() < deadline:
    try:
        with urllib.request.urlopen(debugger + '/json/version', timeout=1) as response:
            if response.status == 200:
                break
    except OSError:
        time.sleep(.12)
else:
    raise RuntimeError('Embedded WebView2 did not publish its test CDP endpoint')

def screenshot(page, suffix):
    if capture == '-':
        return
    path = pathlib.Path(capture)
    path.parent.mkdir(parents=True, exist_ok=True)
    path = path.with_name(path.stem + suffix + path.suffix)
    image = page.screenshot(path=str(path), type='png', animations='disabled')
    print('CAPTURE', path, len(image), 'bytes', flush=True)

def knob(page, name):
    return page.locator(f'.control[data-label="{name}"] [role="slider"]').first

def value(slider):
    return float(slider.get_attribute('aria-valuenow'))

def change_knob(slider):
    slider.scroll_into_view_if_needed()
    before = slider.get_attribute('aria-valuenow')
    slider.press('ArrowDown' if value(slider) > .5 else 'ArrowUp')
    expect(slider).not_to_have_attribute('aria-valuenow', before)
    return slider.get_attribute('aria-valuenow')

def check_preset_dialog(page):
    user32 = ctypes.WinDLL('user32', use_last_error=True)
    callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user32.EnumThreadWindows.argtypes = (wintypes.DWORD, callback, wintypes.LPARAM)
    user32.GetClassNameW.argtypes = (wintypes.HWND, wintypes.LPWSTR, ctypes.c_int)
    user32.GetAncestor.argtypes = (wintypes.HWND, wintypes.UINT)
    user32.GetAncestor.restype = wintypes.HWND
    user32.IsWindow.argtypes = (wintypes.HWND,)
    user32.PostMessageW.argtypes = (wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
    dialog = []
    dismissed = threading.Event()

    @callback
    def find_dialog(hwnd, _):
        if user32.GetAncestor(hwnd, 3) == int(owner):  # GA_ROOTOWNER
            class_name = ctypes.create_unicode_buffer(128)
            user32.GetClassNameW(hwnd, class_name, len(class_name))
            if class_name.value == '#32770':
                dialog.append(hwnd)
                return False
        return True

    def close_dialog():
        limit = time.monotonic() + 9
        while time.monotonic() < limit:
            user32.EnumThreadWindows(int(ui_thread), find_dialog, 0)
            if dialog:
                break
            time.sleep(.05)
        if dialog and user32.PostMessageW(dialog[0], 0x0111, 2, 0):  # WM_COMMAND/IDCANCEL
            close_again = time.monotonic() + 1
            while time.monotonic() < limit:
                if not user32.IsWindow(dialog[0]):
                    dismissed.set()
                    return
                if time.monotonic() >= close_again:
                    user32.PostMessageW(dialog[0], 0x0010, 0, 0)  # WM_CLOSE
                    close_again = limit
                time.sleep(.05)

    closer = threading.Thread(target=close_dialog, daemon=True)
    closer.start()
    page.locator('#preset-file summary').click()
    page.locator('#preset-open').click()
    closer.join(timeout=10)
    assert dismissed.is_set(), 'The native preset Open dialog did not open and cancel within its host'
    print('PASS deferred native preset Open dialog opens and cancels without blocking the editor', flush=True)

with sync_playwright() as playwright:
    browser = playwright.chromium.connect_over_cdp(debugger, timeout=12000)
    page = None
    while time.monotonic() < deadline and page is None:
        for context in browser.contexts:
            for candidate in reversed(context.pages):
                try:
                    if not candidate.is_closed() and candidate.locator("body[data-ready='true']").count():
                        page = candidate
                        break
                except Error as error:
                    if 'Execution context was destroyed' not in str(error) and not candidate.is_closed():
                        raise
            if page:
                break
        if page is None:
            time.sleep(.12)
    if page is None:
        print('WebView pages:', [candidate.url for context in browser.contexts for candidate in context.pages])
        raise RuntimeError('The Grain Relay browser page did not bind to the VST3 controller')
    page.set_default_timeout(8000)
    expect(page.locator('#page-synth')).to_have_attribute('aria-pressed', 'true')
    test_files = pathlib.Path(__file__).parent
    motion = knob(page, 'Motion A')
    motion_control = page.locator('.control[data-label="Motion A"]').first
    expect(motion).to_be_visible()
    select = page.locator('#preset-select')
    preset = select.locator('option').filter(has_text='Riddim Yonk 1').first
    preset_value = preset.get_attribute('value')
    assert preset_value and re.fullmatch(r'\d+ \d+', preset_value), 'Riddim Yonk 1 missing from the packaged browser'
    indices = [option.get_attribute('value') for option in select.locator('option').all()]
    indices = [index for index in indices if index]
    next_preset = indices[(indices.index(preset_value) + 1) % len(indices)]
    assert next_preset != preset_value, 'The factory preset list must contain multiple entries'
    next_button = page.locator('#preset-next')
    previous_button = page.locator('#preset-previous')
    source_bank = page.locator('#source-bank select')
    def check_synth_layout():
        expect(motion_control).to_be_in_viewport(ratio=.95)
        for control in page.locator('.filter .control-name, .deck-macros .control-name, .shaper .switch').all():
            try:
                expect(control).to_be_in_viewport(ratio=.95)
            except AssertionError:
                print('Layout viewport', page.evaluate('({width: innerWidth, height: innerHeight, dpr: devicePixelRatio})'),
                      'control', control.inner_text(), control.bounding_box(), flush=True)
                screenshot(page, '-layout-failure')
                raise
    if action == 'edit':
        (test_files / 'width.txt').write_text(str(page.locator('body').bounding_box()['width']), encoding='utf-8')
        select.select_option(value=preset_value)
        expect(select).to_have_value(preset_value)
        expect(source_bank).to_have_value('1')
        expect(page.locator("[data-group='oscA'] canvas")).to_have_attribute('data-points', re.compile(r'[1-9]\d+'))
        expect(page.locator("[data-group='filterA'] canvas")).to_have_attribute('data-points', re.compile(r'[1-9]\d+'))
        expect(next_button).to_be_enabled()
        check_preset_dialog(page)
        expect(select).to_have_value(preset_value)
        preset_dir = test_files / 'Grain Relay.vst3/Contents/Resources/Presets'
        new_preset = preset_dir / '000 Release Check/Live discovery.VSTPRESET'
        new_preset.parent.mkdir()
        def reload_presets():
            page.locator('#preset-file summary').click()
            page.locator('#preset-refreshPresets').click()
        try:
            shutil.copyfile(preset_dir / 'Riddim/Riddim Yonk 1.vstpreset', new_preset)
            reload_presets()
            expect(select.get_by_text('Live discovery', exact=True)).to_have_count(1)
            expect(page.locator('#preset-current')).to_have_text('Riddim Yonk 1')
            expect(select).not_to_have_value(preset_value)
            page.evaluate('(value) => window.chrome.webview.postMessage("preset " + value)', preset_value)
            expect(page.locator('#editor-status')).to_have_text('The preset list changed. Choose the preset again.')
            expect(page.locator('#preset-current')).to_have_text('Riddim Yonk 1')
        finally:
            new_preset.unlink(missing_ok=True)
            new_preset.parent.rmdir()
        reload_presets()
        expect(select.get_by_text('Live discovery', exact=True)).to_have_count(0)
        preset_value = preset.get_attribute('value')
        indices = [option.get_attribute('value') for option in select.locator('option').all()]
        indices = [index for index in indices if index]
        next_preset = indices[(indices.index(preset_value) + 1) % len(indices)]
        print('PASS discovers added uppercase-extension presets, rejects stale choices, and removes missing files', flush=True)
        check_synth_layout()
        original_motion = motion.get_attribute('aria-valuenow')
        box = motion.bounding_box()
        assert box is not None, 'Missing Motion A hit target'
        x, y = box['x'] + box['width'] / 2, box['y'] + box['height'] / 2
        page.mouse.move(x, y)
        page.mouse.down()
        page.mouse.move(x, y + (23 if value(motion) > .5 else -23), steps=6)
        page.mouse.up()
        expect(motion).not_to_have_attribute('aria-valuenow', original_motion)
        changed_motion = motion.get_attribute('aria-valuenow')
        screenshot(page, '')
        page.locator('#page-modulation').click()
        expect(page.locator('#modulation-page')).to_be_visible()
        screenshot(page, '-routing')
        page.locator('#page-effects').click()
        scream = page.locator(".effect[data-name='Scream 4']")
        switch = scream.locator('.effect-power')
        initial = scream.get_attribute('data-on')
        if switch.evaluate('(control) => control.tagName') == 'SELECT':
            switch.select_option(label='Bypass' if initial == 'true' else 'On')
        else:
            switch.click()
        expect(scream).not_to_have_attribute('data-on', initial)
        cut = scream.locator('[data-section="Cut"]')
        assert cut.locator('[role="slider"][aria-orientation="vertical"]').count() == 3
        mid = cut.get_by_role('slider', name='Cut Mid')
        before = mid.get_attribute('aria-valuenow')
        mid.press('ArrowUp')
        expect(mid).not_to_have_attribute('aria-valuenow', before)
        expect(mid).to_have_attribute('aria-valuetext', re.compile(r' dB$'))
        mid.press('ArrowDown')
        damage = scream.get_by_role('slider', name='Damage Type', exact=True)
        for _ in range(9):
            damage.press('ArrowDown')
        for name in ('Overdrive', 'Distortion', 'Fuzz', 'Tube', 'Tape', 'Feedback', 'Modulation', 'Warp', 'Digital', 'Scream'):
            expect(damage).to_have_attribute('aria-valuetext', name)
            if name == 'Digital':
                expect(scream.get_by_role('slider', name='Damage P1: Resolution')).to_be_visible()
                expect(scream.get_by_role('slider', name='Damage P2: Rate')).to_be_visible()
            if name != 'Scream':
                damage.press('ArrowUp')
        damage.press('Home')
        model = scream.get_by_role('slider', name='Body Type', exact=True)
        original_model = model.get_attribute('aria-valuetext')
        for _ in range(4):
            model.press('ArrowDown')
        for name in 'ABCDE':
            expect(model).to_have_attribute('aria-valuetext', name)
            model.press('ArrowUp')
        for _ in range(ord('E') - ord(original_model)):
            model.press('ArrowDown')
        scream.scroll_into_view_if_needed()
        screenshot(page, '-scream')
        print('PASS all Scream modes, mode-specific labels, and vertical Cut faders', flush=True)
        cards = page.locator('#chain .effect')
        first = cards.nth(0).get_attribute('data-name')
        second = cards.nth(1).get_attribute('data-name')
        assert first and second and first != second
        cards.nth(1).locator('.effect-grip').drag_to(cards.nth(0).locator('.effect-header'),
                                                     target_position={'x': 35, 'y': 8})
        expect(cards.first).to_have_attribute('data-name', second)
        expect(cards.nth(1)).to_have_attribute('data-name', first)
        screenshot(page, '-fx')
        page.locator('#page-synth').click()
        next_button.click()
        expect(select).to_have_value(next_preset)
        expect(previous_button).to_be_enabled()
        sub = knob(page, 'Sub Level')
        changed_sub = change_knob(sub)
        previous_button.click()
        expect(select).to_have_value(preset_value)
        expect(source_bank).to_have_value('1')
        expect(motion).to_have_attribute('aria-valuenow', changed_motion)
        (test_files / 'drafts.txt').write_text(changed_motion + '\n' + changed_sub, encoding='utf-8')
        print('PASS synth knob drag, FX power and order, and existing preset draft recall', flush=True)
    elif action == 'reopen':
        changed_motion, changed_sub = (test_files / 'drafts.txt').read_text(encoding='utf-8').splitlines()
        expect(select).to_have_value(preset_value)
        expect(source_bank).to_have_value('1')
        expect(motion).to_have_attribute('aria-valuenow', changed_motion)
        screenshot(page, '-reopened')
        next_button.click()
        expect(select).to_have_value(next_preset)
        expect(knob(page, 'Sub Level')).to_have_attribute('aria-valuenow', changed_sub)
        previous_button.click()
        expect(select).to_have_value(preset_value)
        expect(motion).to_have_attribute('aria-valuenow', changed_motion)
        print('PASS reopened editor preserves preset cursor and both edited drafts', flush=True)
    elif action == 'before-resize':
        page.wait_for_function('innerWidth > 0 && innerHeight > 0')
    elif action == 'compact':
        width = page.locator('body').bounding_box()['width']
        original_width = float((test_files / 'width.txt').read_text(encoding='utf-8'))
        assert original_width * .55 <= width <= original_width * .90, f'Unexpected compact host window width {width}'
        assert abs(page.locator('body').bounding_box()['height'] - 605) < 2, 'Host height was changed by the editor'
        check_synth_layout()
        screenshot(page, '-compact')
        print('PASS embedded editor renders at the compact host window size', flush=True)
    elif action == 'scaled':
        page.wait_for_function('Math.abs(devicePixelRatio - 1.25) < 0.01 && innerWidth === 1160 && Math.abs(innerHeight - 730) < 2')
        check_synth_layout()
        screenshot(page, '-scaled')
        print('PASS 125% host DPI keeps the same logical WebView viewport', flush=True)
)PY";

class AutomationReceiver final : public FObject, public IComponentHandler {
public:
    explicit AutomationReceiver(TestHost& host) : host_(host) {}
    DEFINE_INTERFACES
        DEF_INTERFACE(IComponentHandler)
    END_DEFINE_INTERFACES(FObject)
    REFCOUNT_METHODS(FObject)

    tresult PLUGIN_API beginEdit(ParamID id) override {
        invalid |= !open.insert(id).second;
        return kResultOk;
    }
    tresult PLUGIN_API performEdit(ParamID id, ParamValue value) override {
        invalid |= !open.contains(id) || !std::isfinite(value);
        edits.insert(id);
        ParameterChanges change;
        put(change, id, value);
        host_.flush(change);
        return kResultOk;
    }
    tresult PLUGIN_API endEdit(ParamID id) override {
        invalid |= open.erase(id) == 0;
        return kResultOk;
    }
    tresult PLUGIN_API restartComponent(int32) override { return kResultOk; }

    std::set<ParamID> edits, open;
    bool invalid{};
private:
    TestHost& host_;
};

unsigned localPort() {
    WSADATA sockets{};
    check(WSAStartup(MAKEWORD(2, 2), &sockets) == 0, "initialize WinSock");
    const SOCKET handle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int bytes = sizeof(address);
    const bool ok = handle != INVALID_SOCKET &&
        bind(handle, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0 &&
        getsockname(handle, reinterpret_cast<sockaddr*>(&address), &bytes) == 0;
    if (handle != INVALID_SOCKET) closesocket(handle);
    WSACleanup();
    check(ok, "select a loopback debug port");
    return ntohs(address.sin_port);
}

void pumpEditorMessages() {
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

void driveBrowser(const fs::path& script, unsigned port, const std::wstring& action, const fs::path& capture, HWND owner) {
    std::wstring command = L"python.exe -u \"" + script.wstring() + L"\" " + std::to_wstring(port) +
        L" " + action + L" \"" + (capture.empty() ? L"-" : capture.wstring()) + L"\" " +
        std::to_wstring(reinterpret_cast<std::uintptr_t>(owner)) + L" " + std::to_wstring(GetCurrentThreadId());
    const auto log = script.parent_path() / (action + L".log");
    SECURITY_ATTRIBUTES inherit {sizeof(inherit), nullptr, TRUE};
    const auto output = CreateFileW(log.c_str(),GENERIC_WRITE,FILE_SHARE_READ,&inherit,CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL,nullptr);
    const auto input = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                   &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    PROCESS_INFORMATION child{};
    BOOL created = FALSE;
    if (output != INVALID_HANDLE_VALUE && input != INVALID_HANDLE_VALUE) {
        STARTUPINFOW start{};
        start.cb = sizeof(start);
        start.dwFlags = STARTF_USESTDHANDLES;
        start.hStdInput = input;
        start.hStdOutput = start.hStdError = output;
        created = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                                 nullptr, nullptr, &start, &child);
    }
    if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
    if (output != INVALID_HANDLE_VALUE) CloseHandle(output);
    check(created != FALSE, "start browser driver with Python and Playwright");
    CloseHandle(child.hThread);
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(95);
    while (std::chrono::steady_clock::now() < limit) {
        if (MsgWaitForMultipleObjects(1, &child.hProcess, FALSE, 100, QS_ALLINPUT) == WAIT_OBJECT_0) break;
        pumpEditorMessages();
    }
    pumpEditorMessages();
    DWORD result = 1;
    GetExitCodeProcess(child.hProcess, &result);
    if (result == STILL_ACTIVE) {
        TerminateProcess(child.hProcess, 1);
        WaitForSingleObject(child.hProcess, 3000);
    }
    CloseHandle(child.hProcess);
    std::ifstream transcript(log);
    std::cout << transcript.rdbuf() << std::flush;
    check(result == 0, "complete Chromium UI checks");
}

struct EmbeddedView {
    IPtr<IPlugView> view;
    HWND window{};
    bool attached{};

    ~EmbeddedView() {
        if (attached) view->removed();
        if (window) DestroyWindow(window);
    }
};

class ResizeFrame final : public FObject, public IPlugFrame {
public:
    explicit ResizeFrame(HWND window) : window_(window) {}
    DEFINE_INTERFACES
        DEF_INTERFACE(IPlugFrame)
    END_DEFINE_INTERFACES(FObject)
    REFCOUNT_METHODS(FObject)
    tresult PLUGIN_API resizeView(IPlugView* view, ViewRect* rect) override {
        ++requests;
        if (!SetWindowPos(window_,nullptr,0,0,rect->getWidth(),rect->getHeight(),
                SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE)) return kResultFalse;
        return view->onSize(rect);
    }
    int requests{};
private:
    HWND window_;
};

COLORREF editorBackground(HWND viewWindow) {
    const HDC screen = GetDC(viewWindow);
    const HDC dc = CreateCompatibleDC(screen);
    const HBITMAP bitmap = CreateCompatibleBitmap(screen,1,1);
    check(dc && bitmap, "create editor paint probe");
    const auto old = SelectObject(dc,bitmap);
    SendMessageW(viewWindow,WM_PRINTCLIENT,reinterpret_cast<WPARAM>(dc),0);
    const auto color = GetPixel(dc,0,0);
    SelectObject(dc,old);
    DeleteObject(bitmap);
    DeleteDC(dc);
    ReleaseDC(viewWindow,screen);
    return color;
}

void attachAndDrive(TestHost& host, const fs::path& script, unsigned port, const std::wstring& action,
                    const fs::path& capture) {
    EmbeddedView editor{owned(host.controller->createView(ViewType::kEditor))};
    ViewRect rect{};
    check(editor.view && editor.view->getSize(&rect) == kResultOk, "create Grain Relay plug-in editor");
    // Give Chromium a visible surface without moving the user's focus or windows.
    editor.window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,L"STATIC",L"Grain Relay SDK test",
        WS_POPUP | WS_CLIPCHILDREN,-15000,-15000,rect.getWidth(),rect.getHeight(),nullptr,nullptr,
        GetModuleHandleW(nullptr),nullptr);
    check(editor.window != nullptr, "create offscreen test window");
    ShowWindow(editor.window, SW_SHOWNOACTIVATE);
    editor.attached = editor.view->attached(editor.window,kPlatformTypeHWND) == kResultOk;
    check(editor.attached, "attach the instrument editor through VST3");
    const HWND child = GetWindow(editor.window,GW_CHILD);
    check(child && editorBackground(child) == RGB(19,23,28),
          "startup paint uses the neutral web editor background before the browser loads");
    if (action == L"compact" || action == L"scaled")
        driveBrowser(script,port,L"before-resize",{},editor.window);
    if (action == L"compact") {
        rect.bottom = rect.top + 605;
        check(editor.view->checkSizeConstraint(&rect) == kResultOk &&
              rect.getWidth() == 1160 && rect.getHeight() == 605,
              "height-only resize preserves width and requested height");
        rect.right = rect.left + 930;
        check(editor.view->checkSizeConstraint(&rect) == kResultOk &&
              rect.getWidth() == 930 && rect.getHeight() == 605 &&
              SetWindowPos(editor.window,nullptr,0,0,rect.getWidth(),rect.getHeight(),SWP_NOZORDER | SWP_NOMOVE) &&
              editor.view->onSize(&rect) == kResultOk, "resize the attached VST editor through the host");
    }
    if (action == L"scaled") {
        const auto frame = owned(new ResizeFrame(editor.window));
        FUnknownPtr<IPlugViewContentScaleSupport> scale(editor.view);
        check(scale && editor.view->setFrame(frame) == kResultOk &&
              scale->setContentScaleFactor(1.25f) == kResultOk &&
              scale->setContentScaleFactor(1.25f) == kResultOk && frame->requests == 1,
              "host DPI scales the physical editor once");
        ViewRect accepted{};
        RECT client{};
        check(editor.view->getSize(&accepted) == kResultOk && accepted.getWidth() == 1450 &&
              accepted.getHeight() == 913 && GetClientRect(child,&client) &&
              client.right == accepted.getWidth() && client.bottom == accepted.getHeight(),
              "physical DPI size agrees with the editor HWND");
    }
    driveBrowser(script,port,action,capture,editor.window);
}

relay::Parameters controllerValues(TestHost& host) {
    relay::Parameters values{};
    for (ParamID id=0; id<relay::paramCount; ++id)
        values[id] = static_cast<float>(host.controller->getParamNormalized(id));
    return values;
}

relay::Parameters processorValues(MemoryStream& state) {
    relay::Parameters values{};
    constexpr std::size_t header = 3*sizeof(int32);
    check(state.getSize() >= header + sizeof(values), "read the saved VST3 component state");
    std::memcpy(values.data(), static_cast<const char*>(state.getData()) + header, sizeof(values));
    return values;
}

void restoreProject(TestHost& host, MemoryStream& project) {
    check(project.seek(0,IBStream::kIBSeekSet,nullptr) == kResultOk &&
          host.component->setState(&project) == kResultOk, "restore instrument component state");
    check(project.seek(0,IBStream::kIBSeekSet,nullptr) == kResultOk &&
          host.controller->setComponentState(&project) == kResultOk, "restore instrument controller from component state");
}

void verifyInstrument(const char* bundle, const fs::path& script, unsigned port, const fs::path& capture) {
    const auto preset = fs::path(bundle) / "Contents/Resources/Presets/Riddim/Riddim Yonk 1.vstpreset";
    std::ifstream file(preset,std::ios::binary);
    std::vector<char> contents((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    check(!contents.empty(), "read packaged Riddim Yonk 1 preset");
    MemoryStream fixture(contents.data(),contents.size());
    TestHost original(bundle);
    FUID classId{};
    for (const auto& info : original.module->getFactory().classInfos())
        if (info.category() == kVstAudioEffectClass) classId = FUID::fromTUID(info.ID().data());
    check(PresetFile::loadPreset(&fixture,classId,original.component,original.controller), "load the unedited factory preset");
    const auto originalValues = controllerValues(original);
    original.start();
    const auto originalAudio = original.render(24000,false,18000);
    check(rms(originalAudio,3000,16000) > .0001, "unmodified factory preset responds to MIDI");

    MemoryStream project;
    std::vector<float> editedAudio;
    relay::Parameters edited{};
    {
        TestHost host(bundle);
        host.start();
        const auto receiver = owned(new AutomationReceiver(host));
        check(host.controller->setComponentHandler(receiver) == kResultOk, "connect editor automation to the host");
        const auto originalDirectory = fs::current_path();
        attachAndDrive(host,script,port,L"edit",capture);
        check(fs::current_path() == originalDirectory, "preset dialog leaves the host working directory alone");
        check(!receiver->invalid && receiver->open.empty(), "editor automation gestures close cleanly");
        for (const auto id : {relay::motionA,relay::screamEnabled,relay::subLevel})
            check(receiver->edits.contains(id), "accepted WebView edits reach DAW automation");
        edited = controllerValues(host);
        check(edited[relay::motionA] != originalValues[relay::motionA] &&
              edited[relay::screamEnabled] != originalValues[relay::screamEnabled] &&
              relay::orderedInserts(edited) != relay::orderedInserts(originalValues),
              "returning to preset A restores edited synth knob, FX power and order");
        check(host.component->getState(&project) == kResultOk, "save browser-edited DAW component state");
        const auto applied = processorValues(project);
        check(applied[relay::motionA] == edited[relay::motionA] &&
              applied[relay::screamEnabled] == edited[relay::screamEnabled] &&
              relay::orderedInserts(applied) == relay::orderedInserts(edited),
              "UI edits reached the processor, including ordered effects");
        host.controller->setComponentHandler(nullptr);
        editedAudio = host.render(24000,false,18000);
        check(editedAudio != originalAudio && rms(editedAudio,3000,16000) > .0001,
              "editor changes produce a different audible MIDI render");
    }
    pumpEditorMessages();

    TestHost reopened(bundle);
    restoreProject(reopened,project);
    reopened.start();
    attachAndDrive(reopened,script,port,L"reopen",capture);
    check(controllerValues(reopened) == edited, "reopened component and browser restore every edited parameter");
    const auto recalled = reopened.render(24000,false,18000);
    check(recalled == editedAudio, "recalled MIDI audio matches the edited instrument exactly");
    std::cout << "PASS factory preset loads, synth and FX edits alter MIDI audio, and project recall matches exactly\n";
    if (!capture.empty()) {
        attachAndDrive(reopened,script,port,L"compact",capture);
        attachAndDrive(reopened,script,port,L"scaled",capture);
    }
}
}

int main(int argc, char** argv) {
    if (argc < 2 || argc > 3) {
        std::cerr << "Usage: GrainRelayWebCheck <VST3 bundle> [editor.png]\n";
        return 2;
    }
    const auto com = CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
    fs::path scratch;
    bool ownsScratch = false;
    int result = 0;
    try {
        check(SUCCEEDED(com), "enter the UI single-threaded apartment");
        scratch = fs::temp_directory_path() / (L"grain-relay-web-test-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(GetTickCount64()));
        ownsScratch = fs::create_directory(scratch);
        check(ownsScratch, "create isolated WebView test profile");
        const auto port = localPort();
        const auto args = L"--remote-debugging-address=127.0.0.1 --remote-debugging-port=" + std::to_wstring(port);
        check(SetEnvironmentVariableW(L"WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS",args.c_str()) &&
              SetEnvironmentVariableW(L"WEBVIEW2_USER_DATA_FOLDER",(scratch / L"profile").c_str()),
              "configure local debug access in the test process");
        SetEnvironmentVariableW(L"GRAIN_RELAY_NATIVE_EDITOR",nullptr);
        const auto script = scratch / L"browser_driver.py";
        std::ofstream driver(script,std::ios::binary);
        driver << browserDriver;
        driver.close();
        check(static_cast<bool>(driver), "write browser driver into the temporary profile");
        const auto isolatedBundle = scratch / L"Grain Relay.vst3";
        fs::copy(fs::absolute(argv[1]),isolatedBundle,fs::copy_options::recursive);
        const auto bundle = isolatedBundle.string();
        verifyInstrument(bundle.c_str(),script,port,argc == 3 ? fs::absolute(argv[2]) : fs::path{});
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        result = 1;
    }
    if (ownsScratch) {
        std::error_code error;
        for (int attempt=0; attempt<30; ++attempt) {
            fs::remove_all(scratch,error);
            if (!error) break;
            pumpEditorMessages();
            Sleep(100);
        }
        if (error) std::cerr << "Test profile still open at " << scratch << '\n';
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return result;
}
