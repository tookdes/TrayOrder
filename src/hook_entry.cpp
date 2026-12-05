#include <windows.h>
#include <atomic>
#include <mutex>
#include "interop.hpp"
#include "windhawk_compat.hpp"

BOOL Wh_ModInit();
void Wh_ModAfterInit();
void Wh_ModSettingsChanged();
void Wh_ModUninit();

namespace {
std::mutex g_stateMutex;
HANDLE g_initThread{};
HANDLE g_watchThread{};
HANDLE g_stopEvent{};
HANDLE g_controllerHandle{};
DWORD g_controllerPid{};
HMODULE g_self{};
bool g_started{};
bool g_ready{};
bool g_stopping{};
bool g_watching{};

UINT CommandMessage() {
    static UINT v = RegisterWindowMessageW(trayorder::kCommandMessageName);
    return v;
}

void Signal(const std::wstring& name) {
    HANDLE e = CreateEventW(nullptr, TRUE, FALSE, name.c_str());
    if (e) {
        SetEvent(e);
        CloseHandle(e);
    }
}

void Stop();

DWORD WINAPI WatchThread(void*) {
    HANDLE handles[2]{};
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        handles[0] = g_stopEvent;
        handles[1] = g_controllerHandle;
    }
    if (handles[0] && handles[1]) {
        DWORD waitResult = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (waitResult == WAIT_OBJECT_0 + 1) {
            Stop();
        }
    }
    return 0;
}

// Must be called with g_stateMutex held. Returns true if caller should trigger Stop() after unlocking.
bool StartWatchLocked() {
    if (g_stopping || g_watching || g_controllerPid == 0) {
        return false;
    }
    if (!g_stopEvent) {
        g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!g_stopEvent) {
            return false;
        }
    }
    HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, g_controllerPid);
    if (!proc) {
        return true;
    }
    HANDLE t = CreateThread(nullptr, 0, WatchThread, nullptr, 0, nullptr);
    if (!t) {
        CloseHandle(proc);
        return false;
    }
    g_controllerHandle = proc;
    g_watchThread = t;
    g_watching = true;
    return false;
}

DWORD WINAPI StopThread(void*) {
    HANDLE initThread{};
    HANDLE watchThread{};
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        initThread = g_initThread;
        g_initThread = nullptr;
        watchThread = g_watchThread;
        g_watchThread = nullptr;
    }

    if (initThread) {
        WaitForSingleObject(initThread, INFINITE);
        CloseHandle(initThread);
    }
    if (watchThread) {
        WaitForSingleObject(watchThread, INFINITE);
        CloseHandle(watchThread);
    }

    TrayOrderCompatDisableHooks();
    // Allow any in-flight hook calls on other threads to drain before removing detours.
    Sleep(50);

    bool wasReady = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        wasReady = g_ready;
        g_ready = false;
    }
    if (wasReady) {
        Wh_ModUninit();
    }
    TrayOrderCompatCleanup();

    HMODULE self{};
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_controllerHandle) {
            CloseHandle(g_controllerHandle);
            g_controllerHandle = nullptr;
        }
        if (g_stopEvent) {
            CloseHandle(g_stopEvent);
            g_stopEvent = nullptr;
        }
        g_controllerPid = 0;
        g_started = false;
        g_watching = false;
        g_stopping = false;
        self = g_self;
        g_self = nullptr;
    }

    Signal(trayorder::StoppedEventName(GetCurrentProcessId()));
    if (self) {
        FreeLibraryAndExitThread(self, 0);
    }
    return 0;
}

void Stop() {
    bool alreadyStopped = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_stopping) {
            return;
        }
        if (!g_started) {
            alreadyStopped = true;
        } else {
            g_stopping = true;
            if (g_stopEvent) {
                SetEvent(g_stopEvent);
            }
        }
    }
    if (alreadyStopped) {
        Signal(trayorder::StoppedEventName(GetCurrentProcessId()));
        return;
    }
    HANDLE t = CreateThread(nullptr, 0, StopThread, nullptr, 0, nullptr);
    if (t) {
        CloseHandle(t);
    }
}

DWORD WINAPI InitThread(void*) {
    bool ok = TrayOrderCompatInitialize();
    if (ok) {
        ok = Wh_ModInit() != FALSE;
    }
    if (ok) {
        ok = Wh_ApplyHookOperations() != FALSE;
    }
    if (ok) {
        Wh_ModAfterInit();
        // Release cached symbol list and DbgHelp session once hooks are installed.
        TrayOrderSymbolCleanup();
        Wh_Log(L"BOOTSTRAP: standalone hook ready");
        bool shouldStop = false;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_ready = true;
            shouldStop = StartWatchLocked();
        }
        Signal(trayorder::ReadyEventName(GetCurrentProcessId()));
        if (shouldStop) {
            Stop();
        }
    } else {
        Wh_Log(L"BOOTSTRAP: initialization failed");
        TrayOrderCompatDisableHooks();
        TrayOrderCompatCleanup();
        bool shouldStop = false;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            shouldStop = StartWatchLocked();
        }
        Signal(trayorder::FailedEventName(GetCurrentProcessId()));
        if (shouldStop) {
            Stop();
        }
    }
    return 0;
}

void StartAttach(DWORD controllerPid) {
    bool shouldStop = false;
    bool initCreateFailed = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_stopping) {
            return;
        }
        g_controllerPid = controllerPid;
        if (!g_started) {
            HMODULE ref{};
            if (GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                    reinterpret_cast<LPCWSTR>(&InitThread),
                    &ref)) {
                g_self = ref;
            }
            if (!g_stopEvent) {
                g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            } else {
                ResetEvent(g_stopEvent);
            }
            HANDLE t = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
            if (t) {
                g_initThread = t;
                g_started = true;
            } else {
                if (g_self) {
                    FreeLibrary(g_self);
                    g_self = nullptr;
                }
                initCreateFailed = true;
            }
        } else {
            shouldStop = StartWatchLocked();
        }
    }
    if (initCreateFailed) {
        Signal(trayorder::FailedEventName(GetCurrentProcessId()));
    } else if (shouldStop) {
        Stop();
    }
}
}  // namespace

extern "C" __declspec(dllexport) LRESULT CALLBACK TrayOrderHookProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && wp == PM_REMOVE) {
        auto* m = reinterpret_cast<MSG*>(lp);
        if (m && m->message == CommandMessage()) {
            auto c = static_cast<trayorder::Command>(m->wParam);
            if (c == trayorder::Command::Attach) {
                StartAttach(static_cast<DWORD>(m->lParam));
            } else if (c == trayorder::Command::ReloadSettings) {
                bool canReload = false;
                {
                    std::lock_guard<std::mutex> lock(g_stateMutex);
                    canReload = g_ready && !g_stopping;
                }
                if (canReload) {
                    Wh_ModSettingsChanged();
                }
            } else if (c == trayorder::Command::Shutdown) {
                Stop();
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
    }
    return TRUE;
}
