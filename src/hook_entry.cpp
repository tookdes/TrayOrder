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

bool Stop();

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
            // A low-resource CreateThread failure must not leave the hook in a
            // permanently stopping state. Retry a few times while this watcher
            // is still alive; the normal controller path can also retry later.
            for (int attempt = 0; attempt < 4; ++attempt) {
                if (Stop()) break;
                Sleep(25);
            }
        }
    }
    return 0;
}

enum class WatchStartResult {
    Ready,
    ControllerGone,
    Failed,
};

// Must be called with g_stateMutex held.
WatchStartResult StartWatchLocked() {
    if (g_stopping || g_watching) {
        return WatchStartResult::Ready;
    }
    if (g_controllerPid == 0) {
        return WatchStartResult::Failed;
    }
    if (!g_stopEvent) {
        g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!g_stopEvent) {
            return WatchStartResult::Failed;
        }
    }

    HANDLE proc = OpenProcess(SYNCHRONIZE, FALSE, g_controllerPid);
    if (!proc) {
        return WatchStartResult::ControllerGone;
    }

    HANDLE t = CreateThread(nullptr, 0, WatchThread, nullptr, 0, nullptr);
    if (!t) {
        CloseHandle(proc);
        return WatchStartResult::Failed;
    }

    g_controllerHandle = proc;
    g_watchThread = t;
    g_watching = true;
    return WatchStartResult::Ready;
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

    // Stop new custom work first, then remove the entry points and wait until
    // every detour that already entered has completely left the hook DLL.
    TrayOrderRundownBegin();
    TrayOrderCompatDisableHooks();
    TrayOrderRundownWait();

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

    // At this point every MinHook detour is disabled and drained. Keep our
    // explicit module reference until after StoppedEvent is visible; the
    // controller then removes WH_GETMESSAGE and waits for this module to
    // disappear from explorer.exe before attempting a same-PID reload.
    Signal(trayorder::StoppedEventName(GetCurrentProcessId()));
    if (self) {
        FreeLibraryAndExitThread(self, 0);
    }
    return 0;
}

bool Stop() {
    bool alreadyStopped = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_stopping) {
            return true;
        }
        if (!g_started) {
            alreadyStopped = true;
        } else {
            g_stopping = true;
        }
    }

    if (alreadyStopped) {
        Signal(trayorder::StoppedEventName(GetCurrentProcessId()));
        return true;
    }

    HANDLE t = CreateThread(nullptr, 0, StopThread, nullptr, 0, nullptr);
    if (!t) {
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_stopping = false;
        }
        Wh_Log(L"BOOTSTRAP: failed to create stop worker error=%lu", GetLastError());
        Signal(trayorder::FailedEventName(GetCurrentProcessId()));
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_stopEvent) {
            SetEvent(g_stopEvent);
        }
    }
    CloseHandle(t);
    return true;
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

        WatchStartResult watchResult = WatchStartResult::Failed;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            watchResult = StartWatchLocked();
            g_ready = watchResult == WatchStartResult::Ready;
        }

        if (watchResult == WatchStartResult::Ready) {
            Signal(trayorder::ReadyEventName(GetCurrentProcessId()));
        } else {
            Wh_Log(L"BOOTSTRAP: controller watcher unavailable");
            Signal(trayorder::FailedEventName(GetCurrentProcessId()));
            Stop();
        }
    } else {
        Wh_Log(L"BOOTSTRAP: initialization failed");

        // Wh_ApplyHookOperations can fail after enabling an earlier detour.
        // Use the same rundown path even on partial initialization.
        TrayOrderRundownBegin();
        TrayOrderCompatDisableHooks();
        TrayOrderRundownWait();
        TrayOrderCompatCleanup();

        WatchStartResult watchResult = WatchStartResult::Failed;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            watchResult = StartWatchLocked();
        }
        Signal(trayorder::FailedEventName(GetCurrentProcessId()));
        if (watchResult != WatchStartResult::Ready) {
            Stop();
        }
    }
    return 0;
}

void StartAttach(DWORD controllerPid) {
    WatchStartResult watchResult = WatchStartResult::Ready;
    bool initCreateFailed = false;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_stopping) {
            return;
        }

        g_controllerPid = controllerPid;
        if (!g_started) {
            if (!g_self) {
                HMODULE self{};
                if (GetModuleHandleExW(
                        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                        reinterpret_cast<LPCWSTR>(&InitThread),
                        &self)) {
                    g_self = self;
                } else {
                    initCreateFailed = true;
                }
            }

            if (!initCreateFailed) {
                if (!g_stopEvent) {
                    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                } else {
                    ResetEvent(g_stopEvent);
                }

                if (!g_stopEvent) {
                    initCreateFailed = true;
                } else {
                    HANDLE t = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
                    if (t) {
                        g_initThread = t;
                        g_started = true;
                    } else {
                        initCreateFailed = true;
                    }
                }
            }

            if (initCreateFailed && g_self) {
                FreeLibrary(g_self);
                g_self = nullptr;
            }
        } else {
            watchResult = StartWatchLocked();
        }
    }

    if (initCreateFailed) {
        Wh_Log(L"BOOTSTRAP: attach initialization failed error=%lu", GetLastError());
        Signal(trayorder::FailedEventName(GetCurrentProcessId()));
    } else if (watchResult != WatchStartResult::Ready) {
        if (watchResult == WatchStartResult::Failed) {
            Wh_Log(L"BOOTSTRAP: failed to create controller watcher");
            Signal(trayorder::FailedEventName(GetCurrentProcessId()));
        }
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
