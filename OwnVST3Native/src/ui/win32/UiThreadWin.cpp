#include "ui/UiThread.h"
#include "Win32Common.h"

#include <ole2.h>

#include <atomic>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace
{
    constexpr UINT WM_OWN_TASK = WM_APP + 0x31;

    std::once_flag   s_startOnce;
    DWORD            s_threadId = 0;
    HWND             s_sink     = nullptr;

    std::mutex                                              s_timerMutex;
    std::unordered_map<UINT_PTR, std::function<void()>>      s_timers;
    UINT_PTR                                                s_nextTimer = 1;

    struct Task
    {
        std::function<void()> fn;
        HANDLE                done = nullptr;       // set: somebody waits, and deletes it
    };

    // access violations included. The waiter gets its answer whatever the plugin did
    bool survives(const std::function<void()>& fn)
    {
        return UiThread::guarded([](void* f) { (*static_cast<const std::function<void()>*>(f))(); },
                                 const_cast<std::function<void()>*>(&fn));
    }

    void runTask(Task* t)
    {
        survives(t->fn);
        if (t->done) SetEvent(t->done);
        else         delete t;
    }

    LRESULT CALLBACK sinkProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        if (msg == WM_OWN_TASK)
        {
            runTask(reinterpret_cast<Task*>(lp));
            return 0;
        }
        if (msg == WM_TIMER)
        {
            std::function<void()> fn;
            {
                std::lock_guard<std::mutex> lock(s_timerMutex);
                auto it = s_timers.find(static_cast<UINT_PTR>(wp));
                if (it != s_timers.end()) fn = it->second;
            }
            if (fn) survives(fn);
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    // __try: no objects with destructors in here
    void dispatchGuarded(const MSG* msg)
    {
        __try
        {
            DispatchMessageW(msg);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
        }
    }

    void setPerMonitorDpi()
    {
        using Fn = DPI_AWARENESS_CONTEXT (WINAPI*)(DPI_AWARENESS_CONTEXT);
        if (auto user32 = GetModuleHandleW(L"user32.dll"))
            if (auto fn = reinterpret_cast<Fn>(GetProcAddress(user32, "SetThreadDpiAwarenessContext")))
                fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    }

    void threadMain(std::promise<void>* ready)
    {
        OleInitialize(nullptr);
        setPerMonitorDpi();

        WNDCLASSEXW wc { sizeof(wc) };
        wc.lpfnWndProc   = sinkProc;
        wc.hInstance     = ownvst3_moduleInstance();
        wc.lpszClassName = L"OwnVst3UiSink";
        RegisterClassExW(&wc);

        s_sink     = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        s_threadId = GetCurrentThreadId();
        ready->set_value();

        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            dispatchGuarded(&msg);
        }

        OleUninitialize();
    }

    void ensureStarted()
    {
        std::call_once(s_startOnce, [] {
            UiThread::pinLibrary();

            std::promise<void> ready;
            auto fut = ready.get_future();
            std::thread(threadMain, &ready).detach();
            fut.wait();
        });
    }
}

// our own module, the exe's handle clashes with JUCE plugins (TDR Nova)
HINSTANCE ownvst3_moduleInstance()
{
    static HMODULE self = [] {
        HMODULE m = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&ownvst3_moduleInstance), &m);
        return m;
    }();
    return self;
}

namespace UiThread
{
    bool available()
    {
        return true;
    }

    bool isCurrent()
    {
        ensureStarted();
        return GetCurrentThreadId() == s_threadId;
    }

    void call(const std::function<void()>& fn)
    {
        if (isCurrent()) { survives(fn); return; }

        Task t { fn, CreateEventW(nullptr, TRUE, FALSE, nullptr) };
        if (!t.done) return;

        if (PostMessageW(s_sink, WM_OWN_TASK, 0, reinterpret_cast<LPARAM>(&t)))
        {
            // An editor owned by a window of this thread sends it messages while it is created.
            // Those have to be answered here, or both threads wait for each other.
            while (MsgWaitForMultipleObjects(1, &t.done, FALSE, INFINITE, QS_SENDMESSAGE) == WAIT_OBJECT_0 + 1)
            {
                MSG msg;
                PeekMessageW(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
            }
        }
        CloseHandle(t.done);
    }

    void post(std::function<void()> fn)
    {
        ensureStarted();

        auto* t = new Task;
        t->fn = std::move(fn);
        if (!PostMessageW(s_sink, WM_OWN_TASK, 0, reinterpret_cast<LPARAM>(t)))
            delete t;
    }

    TimerId startTimer(int intervalMs, std::function<void()> fn)
    {
        ensureStarted();

        UINT_PTR id;
        {
            std::lock_guard<std::mutex> lock(s_timerMutex);
            id = s_nextTimer++;
            s_timers.emplace(id, std::move(fn));
        }

        call([&] { SetTimer(s_sink, id, static_cast<UINT>(intervalMs), nullptr); });
        return static_cast<TimerId>(id);
    }

    void stopTimer(TimerId id)
    {
        call([&] { KillTimer(s_sink, static_cast<UINT_PTR>(id)); });

        std::lock_guard<std::mutex> lock(s_timerMutex);
        s_timers.erase(static_cast<UINT_PTR>(id));
    }

    void pinLibrary()
    {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&pinLibrary), &self);
    }

    bool guarded(void (*fn)(void*), void* ctx)
    {
        __try
        {
            fn(ctx);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }
}
