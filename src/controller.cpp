#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <filesystem>
#include <string>

#include "interop.hpp"

namespace {
constexpr wchar_t kClassName[] = L"TrayOrder.Controller";
constexpr GUID kTrayGuid = {0xd742715e, 0x05fc, 0x4dbf, {0xa8, 0x83, 0x9d, 0x37, 0x41, 0x13, 0xb3, 0x6e}};
enum : UINT { M_LOCK = 100, M_EDIT, M_DEFAULT = 110, M_END, M_BASELINE = 120, M_STARTUP, M_LOG, M_RELOAD, M_EXIT };

HWND g_window{};
HWND g_trayWnd{};
HHOOK g_hook{};
HMODULE g_dll{};
DWORD g_pid{}, g_tid{};
HANDLE g_ready{}, g_failed{}, g_stopped{};
UINT g_command{};
UINT g_taskbarCreated{};
HANDLE g_singleton{};
std::wstring g_lastTip;
bool g_detachPending{};
bool g_reloadPending{};
DWORD g_unloadPid{};

std::wstring ExePath() {
    wchar_t p[32768]{};
    DWORD n = GetModuleFileNameW(nullptr, p, _countof(p));
    return n && n < _countof(p) ? std::wstring(p, n) : L"";
}
std::filesystem::path ExeDir() { return std::filesystem::path(ExePath()).parent_path(); }
std::filesystem::path DataDir() {
    wchar_t p[32768]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", p, _countof(p));
    return (n && n < _countof(p) ? std::filesystem::path(p) : std::filesystem::current_path()) / L"TrayOrder";
}
bool Read(PCWSTR key, PCWSTR name, std::wstring& out) {
    DWORD cb = 0, type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, &type, nullptr, &cb) != ERROR_SUCCESS || cb < 2) return false;
    std::wstring s(cb / sizeof(wchar_t), L'\0');
    if (RegGetValueW(HKEY_CURRENT_USER, key, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, &type, s.data(), &cb) != ERROR_SUCCESS) return false;
    s.resize(wcslen(s.c_str()));
    out = std::move(s);
    return true;
}
bool Write(PCWSTR key, PCWSTR name, PCWSTR value) {
    HKEY h{};
    if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &h, nullptr) != ERROR_SUCCESS) return false;
    LONG r = RegSetValueExW(h, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value), DWORD((wcslen(value) + 1) * sizeof(wchar_t)));
    RegCloseKey(h);
    return r == ERROR_SUCCESS;
}
std::wstring Setting(PCWSTR name, PCWSTR def) {
    std::wstring v;
    return Read(trayorder::kSettingsKey, name, v) ? v : def;
}
void Defaults() {
    std::wstring v;
    if (!Read(trayorder::kSettingsKey, L"orderingBehavior", v)) Write(trayorder::kSettingsKey, L"orderingBehavior", L"lockAll");
    if (!Read(trayorder::kSettingsKey, L"newIconBehavior", v)) Write(trayorder::kSettingsKey, L"newIconBehavior", L"windowsDefault");
}
bool Startup() {
    std::wstring v;
    if (!Read(trayorder::kRunKey, trayorder::kRunValueName, v)) return false;
    return _wcsicmp(v.c_str(), (L"\"" + ExePath() + L"\" --startup").c_str()) == 0;
}
void SetStartup(bool on) {
    if (on) {
        auto s = L"\"" + ExePath() + L"\" --startup";
        Write(trayorder::kRunKey, trayorder::kRunValueName, s.c_str());
        return;
    }
    HKEY h{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, trayorder::kRunKey, 0, KEY_SET_VALUE, &h) == ERROR_SUCCESS) {
        RegDeleteValueW(h, trayorder::kRunValueName);
        RegCloseKey(h);
    }
}
void CloseEvents() {
    if (g_ready) CloseHandle(g_ready);
    if (g_failed) CloseHandle(g_failed);
    if (g_stopped) CloseHandle(g_stopped);
    g_ready = g_failed = g_stopped = nullptr;
}
bool Command(trayorder::Command c, LPARAM data = 0) {
    if (g_trayWnd && IsWindow(g_trayWnd)) {
        return PostMessageW(g_trayWnd, g_command, static_cast<WPARAM>(c), data) != FALSE;
    }
    return g_tid && PostThreadMessageW(g_tid, g_command, static_cast<WPARAM>(c), data) != FALSE;
}
void WakeTrayThread() {
    if (g_trayWnd && IsWindow(g_trayWnd)) {
        PostMessageW(g_trayWnd, WM_NULL, 0, 0);
    } else if (g_tid) {
        PostThreadMessageW(g_tid, WM_NULL, 0, 0);
    }
}

void WakeTaskbarProcess(DWORD pid) {
    if (!pid) return;

    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    DWORD ownerPid = 0;
    if (tray && GetWindowThreadProcessId(tray, &ownerPid) && ownerPid == pid) {
        PostMessageW(tray, WM_NULL, 0, 0);
    }
}
bool ProcessAlive(DWORD pid) {
    if (!pid) return false;
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!process) return false;
    bool alive = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return alive;
}

bool HookModuleLoaded(DWORD pid) {
    if (!pid || !ProcessAlive(pid)) return false;

    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return true;
    }

    MODULEENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Module32FirstW(snapshot, &entry)) {
        // Treat an incomplete module snapshot conservatively and retry on the
        // next poll rather than racing a still-loaded old hook DLL.
        CloseHandle(snapshot);
        return true;
    }

    bool loaded = false;
    do {
        if (_wcsicmp(entry.szModule, L"TrayOrderHook.dll") == 0) {
            loaded = true;
            break;
        }
        entry.dwSize = sizeof(entry);
    } while (Module32NextW(snapshot, &entry));

    CloseHandle(snapshot);
    return loaded;
}

void FinalizeDetach() {
    const DWORD oldPid = g_pid;
    if (g_hook) {
        UnhookWindowsHookEx(g_hook);
        g_hook = nullptr;
        WakeTrayThread();
    }
    if (g_reloadPending && g_dll) {
        FreeLibrary(g_dll);
        g_dll = nullptr;
    }
    CloseEvents();
    g_trayWnd = nullptr;
    g_pid = g_tid = 0;
    g_detachPending = false;

    if (g_reloadPending && ProcessAlive(oldPid)) {
        g_unloadPid = oldPid;
    }
}

bool OldHookModuleGone() {
    if (!g_unloadPid) return true;
    if (!ProcessAlive(g_unloadPid) || !HookModuleLoaded(g_unloadPid)) {
        g_unloadPid = 0;
        return true;
    }
    return false;
}

bool CompletePendingDetach() {
    if (!g_hook) {
        g_detachPending = false;
        return true;
    }

    if (!ProcessAlive(g_pid)) {
        FinalizeDetach();
        return true;
    }

    if (g_stopped && WaitForSingleObject(g_stopped, 0) == WAIT_OBJECT_0) {
        FinalizeDetach();
        return true;
    }

    // StopThread creation failure is reported through the existing failed
    // event. Clear the pending state so the next poll can send Shutdown again.
    if (g_detachPending && g_failed &&
        WaitForSingleObject(g_failed, 0) == WAIT_OBJECT_0) {
        ResetEvent(g_failed);
        g_detachPending = false;
    }
    return false;
}

bool BeginDetach(bool wait) {
    if (!g_hook) return true;
    if (!ProcessAlive(g_pid)) {
        FinalizeDetach();
        return true;
    }

    if (!g_detachPending) {
        if (g_stopped) ResetEvent(g_stopped);
        if (g_failed) ResetEvent(g_failed);
        if (!Command(trayorder::Command::Shutdown)) {
            return false;
        }
        g_detachPending = true;
        WakeTrayThread();
    }

    if (wait && g_stopped) {
        HANDLE waitHandles[2]{g_stopped, g_failed};
        DWORD waitCount = g_failed ? 2 : 1;
        WaitForMultipleObjects(waitCount, waitHandles, FALSE, 5000);
    }
    return CompletePendingDetach();
}
void Tip(PCWSTR text) {
    if (!g_window || !text) return;
    if (g_lastTip == text) return;
    NOTIFYICONDATAW n{};
    n.cbSize = sizeof(n);
    n.hWnd = g_window;
    n.uID = 1;
    n.guidItem = kTrayGuid;
    n.uFlags = NIF_TIP | NIF_SHOWTIP | NIF_GUID;
    wcsncpy_s(n.szTip, text, _TRUNCATE);
    if (Shell_NotifyIconW(NIM_MODIFY, &n)) {
        g_lastTip = text;
    } else {
        g_lastTip.clear();
    }
}
bool LoadDll() {
    if (g_dll) return true;
    auto p = ExeDir() / L"TrayOrderHook.dll";
    g_dll = LoadLibraryW(p.c_str());
    if (!g_dll) MessageBoxW(nullptr, L"TrayOrderHook.dll must be next to TrayOrder.exe.", L"TrayOrder", MB_ICONERROR);
    return g_dll != nullptr;
}
bool Attach() {
    if (g_hook || g_detachPending || g_unloadPid) return false;

    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    DWORD pid = 0;
    DWORD tid = tray ? GetWindowThreadProcessId(tray, &pid) : 0;
    if (!pid || !tid) {
        Tip(L"TrayOrder - waiting for Explorer");
        return false;
    }
    if (!LoadDll()) return false;
    auto proc = reinterpret_cast<HOOKPROC>(GetProcAddress(g_dll, "TrayOrderHookProc"));
    if (!proc) return false;
    g_ready = CreateEventW(nullptr, TRUE, FALSE, trayorder::ReadyEventName(pid).c_str());
    g_failed = CreateEventW(nullptr, TRUE, FALSE, trayorder::FailedEventName(pid).c_str());
    g_stopped = CreateEventW(nullptr, TRUE, FALSE, trayorder::StoppedEventName(pid).c_str());
    if (g_ready) ResetEvent(g_ready);
    if (g_failed) ResetEvent(g_failed);
    if (g_stopped) ResetEvent(g_stopped);
    g_hook = SetWindowsHookExW(WH_GETMESSAGE, proc, g_dll, tid);
    if (!g_hook) {
        CloseEvents();
        Tip(L"TrayOrder - hook failed");
        return false;
    }
    g_trayWnd = tray;
    g_pid = pid;
    g_tid = tid;
    Tip(L"TrayOrder - loading symbols");
    if (!Command(trayorder::Command::Attach, static_cast<LPARAM>(GetCurrentProcessId()))) {
        UnhookWindowsHookEx(g_hook);
        g_hook = nullptr;
        CloseEvents();
        g_trayWnd = nullptr;
        g_pid = g_tid = 0;
        Tip(L"TrayOrder - attach command failed");
        return false;
    }
    WakeTrayThread();
    return true;
}
bool RequestReattach(bool wait) {
    g_reloadPending = true;

    if (BeginDetach(wait)) {
        if (OldHookModuleGone()) {
            g_reloadPending = false;
            return Attach();
        }
        Tip(L"TrayOrder - waiting for old hook DLL to unload");
        return false;
    }

    Tip(L"TrayOrder - stopping Explorer hook");
    return false;
}

void Poll() {
    if (g_unloadPid) {
        if (OldHookModuleGone()) {
            if (g_reloadPending) {
                g_reloadPending = false;
                Attach();
            }
        } else {
            // UnhookWindowsHookEx can return before the target thread has
            // finished releasing its hook-DLL reference. Keep nudging the
            // exact Explorer taskbar thread while we wait so an otherwise idle
            // shell doesn't delay same-PID reload until unrelated UI activity.
            WakeTaskbarProcess(g_unloadPid);
            Tip(L"TrayOrder - waiting for old hook DLL to unload");
        }
        return;
    }

    if (g_detachPending) {
        if (CompletePendingDetach()) {
            if (g_reloadPending) {
                if (OldHookModuleGone()) {
                    g_reloadPending = false;
                    Attach();
                }
            }
        } else if (!g_detachPending && g_reloadPending) {
            // A stop-worker creation failure cleared the pending flag. Retry
            // Shutdown instead of getting stuck forever.
            RequestReattach(false);
        }
        return;
    }

    if (g_reloadPending) {
        RequestReattach(false);
        return;
    }

    HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    DWORD pid = 0;
    DWORD tid = tray ? GetWindowThreadProcessId(tray, &pid) : 0;
    if (!pid || !tid) {
        if (g_hook) {
            g_reloadPending = true;
            BeginDetach(false);
        }
        Tip(L"TrayOrder - waiting for Explorer");
        return;
    }

    if (!g_hook) {
        Attach();
        return;
    }

    if (pid != g_pid || tid != g_tid || tray != g_trayWnd) {
        RequestReattach(false);
        return;
    }

    if (g_ready && WaitForSingleObject(g_ready, 0) == WAIT_OBJECT_0) {
        bool edit = _wcsicmp(Setting(L"orderingBehavior", L"lockAll").c_str(), L"preserveManual") == 0;
        Tip(edit ? L"TrayOrder - reordering allowed" : L"TrayOrder - order locked");
    } else if (g_failed && WaitForSingleObject(g_failed, 0) == WAIT_OBJECT_0) {
        Tip(L"TrayOrder - hook failed (see log)");
    }
}
void Reload() {
    Command(trayorder::Command::ReloadSettings);
    WakeTrayThread();
}
void Baseline() {
    HKEY h{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER, trayorder::kStateKey, 0, KEY_SET_VALUE, &h) == ERROR_SUCCESS) {
        RegDeleteValueW(h, trayorder::kCanonicalValueName);
        RegCloseKey(h);
    }
    Reload();
}
void AddIcon() {
    g_lastTip.clear();
    NOTIFYICONDATAW n{};
    n.cbSize = sizeof(n);
    n.hWnd = g_window;
    n.uID = 1;
    n.guidItem = kTrayGuid;
    n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP | NIF_GUID;
    n.uCallbackMessage = trayorder::kTrayCallbackMessage;
    n.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(n.szTip, L"TrayOrder - starting");
    if (Shell_NotifyIconW(NIM_ADD, &n)) {
        g_lastTip = L"TrayOrder - starting";
        n.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &n);
    }
}
void DeleteIcon() {
    g_lastTip.clear();
    NOTIFYICONDATAW n{};
    n.cbSize = sizeof(n);
    n.hWnd = g_window;
    n.uID = 1;
    n.guidItem = kTrayGuid;
    n.uFlags = NIF_GUID;
    Shell_NotifyIconW(NIM_DELETE, &n);
}
void Menu() {
    HMENU m = CreatePopupMenu();
    if (!m) return;
    bool edit = _wcsicmp(Setting(L"orderingBehavior", L"lockAll").c_str(), L"preserveManual") == 0;
    bool end = _wcsicmp(Setting(L"newIconBehavior", L"windowsDefault").c_str(), L"placeAtEnd") == 0;
    AppendMenuW(m, MF_STRING | (!edit ? MF_CHECKED : 0), M_LOCK, L"Lock saved order");
    AppendMenuW(m, MF_STRING | (edit ? MF_CHECKED : 0), M_EDIT, L"Allow reordering");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING | (!end ? MF_CHECKED : 0), M_DEFAULT, L"New icons: Windows default");
    AppendMenuW(m, MF_STRING | (end ? MF_CHECKED : 0), M_END, L"New icons: place at end");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, M_BASELINE, L"Use current order as baseline");
    AppendMenuW(m, MF_STRING | (Startup() ? MF_CHECKED : 0), M_STARTUP, L"Start with Windows");
    AppendMenuW(m, MF_STRING, M_LOG, L"Open log folder");
    AppendMenuW(m, MF_STRING, M_RELOAD, L"Reload Explorer hook");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, M_EXIT, L"Exit");
    POINT p{};
    GetCursorPos(&p);
    SetForegroundWindow(g_window);
    UINT c = TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, g_window, nullptr);
    DestroyMenu(m);
    PostMessageW(g_window, WM_NULL, 0, 0);
    switch (c) {
        case M_LOCK:
            Write(trayorder::kSettingsKey, L"orderingBehavior", L"lockAll");
            Reload();
            break;
        case M_EDIT:
            Write(trayorder::kSettingsKey, L"orderingBehavior", L"preserveManual");
            Reload();
            break;
        case M_DEFAULT:
            Write(trayorder::kSettingsKey, L"newIconBehavior", L"windowsDefault");
            Reload();
            break;
        case M_END:
            Write(trayorder::kSettingsKey, L"newIconBehavior", L"placeAtEnd");
            Reload();
            break;
        case M_BASELINE:
            Baseline();
            break;
        case M_STARTUP:
            SetStartup(!Startup());
            break;
        case M_LOG: {
            std::error_code e;
            std::filesystem::create_directories(DataDir(), e);
            ShellExecuteW(nullptr, L"open", DataDir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        }
        case M_RELOAD:
            RequestReattach(true);
            break;
        case M_EXIT:
            DestroyWindow(g_window);
            break;
    }
}
LRESULT CALLBACK WndProc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_taskbarCreated && msg == g_taskbarCreated) {
        AddIcon();
        Poll();
        return 0;
    }
    if (msg == trayorder::kTrayCallbackMessage) {
        UINT e = LOWORD(lp);
        if (e == WM_CONTEXTMENU || e == NIN_SELECT || e == NIN_KEYSELECT) {
            Menu();
            return 0;
        }
    }
    if (msg == WM_TIMER) {
        Poll();
        return 0;
    }
    if (msg == WM_DESTROY) {
        KillTimer(w, 1);
        g_reloadPending = false;
        BeginDetach(true);

        // If shutdown needs longer than the synchronous grace period, the
        // injected watcher will observe this controller process exiting and
        // finish cleanup. Its explicit self-reference keeps the Explorer-side
        // DLL alive until the stop worker has safely drained all detours.
        if (g_hook) {
            UnhookWindowsHookEx(g_hook);
            g_hook = nullptr;
        }
        CloseEvents();
        g_trayWnd = nullptr;
        g_pid = g_tid = 0;
        g_detachPending = false;
        g_unloadPid = 0;

        DeleteIcon();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}
}  // namespace

int WINAPI wWinMain(HINSTANCE h, HINSTANCE, PWSTR, int) {
    g_singleton = CreateMutexW(nullptr, TRUE, L"Local\\TrayOrder.Controller.Singleton");
    if (!g_singleton) return 0;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(g_singleton);
        return 0;
    }
    Defaults();
    g_command = RegisterWindowMessageW(trayorder::kCommandMessageName);
    g_taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    WNDCLASSEXW c{};
    c.cbSize = sizeof(c);
    c.hInstance = h;
    c.lpfnWndProc = WndProc;
    c.lpszClassName = kClassName;
    c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassExW(&c)) {
        ReleaseMutex(g_singleton);
        CloseHandle(g_singleton);
        return 1;
    }
    g_window = CreateWindowExW(0, kClassName, L"TrayOrder", WS_OVERLAPPED, 0, 0, 0, 0, nullptr, nullptr, h, nullptr);
    if (!g_window) {
        ReleaseMutex(g_singleton);
        CloseHandle(g_singleton);
        return 1;
    }
    AddIcon();
    SetTimer(g_window, 1, 1000, nullptr);
    Attach();
    MSG m{};
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    if (g_dll) FreeLibrary(g_dll);
    if (g_singleton) {
        ReleaseMutex(g_singleton);
        CloseHandle(g_singleton);
    }
    return int(m.wParam);
}
