#include "setup_log.h"

#include <SDL3/SDL.h>

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <ctime>
#include <exception>
#include <mutex>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace setup::log
{
namespace
{
std::mutex gMutex;
fs::path gPath;
char gPathText[1024] = "(no log file)";  // gPath as UTF-8, for the crash handlers
const auto gStart = std::chrono::steady_clock::now();
#if defined(_WIN32)
HANDLE gFile = INVALID_HANDLE_VALUE;
#else
int gFile = -1;
#endif

// Raw write: also used from the crash handlers, so no locks or allocation.
void Write(const char* text, size_t n)
{
#if defined(_WIN32)
    if (gFile != INVALID_HANDLE_VALUE)
    {
        DWORD written = 0;
        WriteFile(gFile, text, DWORD(n), &written, nullptr);
    }
#else
    if (gFile >= 0)
        (void)!write(gFile, text, n);
#endif
}

// "[12.345] " (seconds since start).
int Stamp(char* out, size_t size)
{
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - gStart).count();
    return snprintf(out, size, "[%8.3f] ", s);
}

void CrashLine(const char* text)
{
    char buf[1024];
    const int n = Stamp(buf, sizeof(buf));
    const int m = snprintf(buf + n, sizeof(buf) - size_t(n), "%s\n", text);
    Write(buf, size_t(n) + size_t(m < 0 ? 0 : std::min<int>(m, int(sizeof(buf)) - n - 1)));
}

void CrashBox(const char* what)
{
    char text[2048];
    snprintf(text, sizeof(text),
        "The setup tool stopped because of an error:\n\n%s\n\nPlease report it at "
        "github.com/SideKickSpam/devils-third-recomp/issues and attach this file:\n%s",
        what, gPathText);
#if defined(_WIN32)
    wchar_t wide[2048];
    MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, 2048);
    MessageBoxW(nullptr, wide, L"Devil's Third setup", MB_OK | MB_ICONERROR | MB_TOPMOST);
#else
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Devil's Third setup", text, nullptr);
#endif
}

void OnTerminate()
{
    const char* what = "an unexpected error (no details)";
    std::string text;
    if (std::exception_ptr e = std::current_exception())
        try
        {
            std::rethrow_exception(e);
        }
        catch (const std::exception& x)
        {
            text = std::string("unhandled exception: ") + x.what();
            what = text.c_str();
        }
        catch (...)
        {
            what = "unhandled exception of an unknown type";
        }
    CrashLine(what);
    CrashBox(what);
    std::_Exit(3);
}

#if defined(_WIN32)
LONG WINAPI OnCrash(EXCEPTION_POINTERS* info)
{
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1))
        return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD* r = info->ExceptionRecord;
    char where[MAX_PATH + 64] = "?";
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            static_cast<LPCWSTR>(r->ExceptionAddress), &module))
    {
        wchar_t name[MAX_PATH];
        const DWORD n = GetModuleFileNameW(module, name, MAX_PATH);
        const wchar_t* base = name;
        for (DWORD i = 0; i < n; i++)
            if (name[i] == L'\\' || name[i] == L'/')
                base = name + i + 1;
        char narrow[MAX_PATH];
        WideCharToMultiByte(CP_UTF8, 0, base, -1, narrow, MAX_PATH, nullptr, nullptr);
        snprintf(where, sizeof(where), "%s+0x%llX", narrow,
            (unsigned long long)(uintptr_t(r->ExceptionAddress) - uintptr_t(module)));
    }
    char text[512];
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2)
        snprintf(text, sizeof(text), "crash: exception 0x%08lX at %s (%s address 0x%llX), thread %lu",
            r->ExceptionCode, where, r->ExceptionInformation[0] == 1 ? "writing" : "reading",
            (unsigned long long)r->ExceptionInformation[1], GetCurrentThreadId());
    else
        snprintf(text, sizeof(text), "crash: exception 0x%08lX at %s, thread %lu", r->ExceptionCode, where,
            GetCurrentThreadId());
    CrashLine(text);
    CrashBox(text);
    return EXCEPTION_EXECUTE_HANDLER;
}
#endif

// abort(): an exception no code caught on a thread whose terminate handler is the default (Microsoft's C runtime keeps
// the handler per thread), or a failed check.
void OnAbort(int)
{
    const char* text = "crash: abort (an exception no code caught, or a failed check)";
    CrashLine(text);
    CrashBox(text);
    std::_Exit(3);
}

#if !defined(_WIN32)
void OnSignal(int sig)
{
    char text[128];
    snprintf(text, sizeof(text), "crash: signal %d", sig);
    CrashLine(text);
    signal(sig, SIG_DFL);
    raise(sig);
}
#endif

std::string SystemDescription()
{
    char text[256] = "unknown system";
#if defined(_WIN32)
    using RtlGetVersionFn = LONG(WINAPI*)(OSVERSIONINFOW*);
    if (HMODULE ntdll = GetModuleHandleW(L"ntdll.dll"))
        if (auto get = reinterpret_cast<RtlGetVersionFn>(reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion"))))
        {
            OSVERSIONINFOW v{};
            v.dwOSVersionInfoSize = sizeof(v);
            if (get(&v) == 0)
                snprintf(text, sizeof(text), "Windows %lu.%lu build %lu", v.dwMajorVersion, v.dwMinorVersion,
                    v.dwBuildNumber);
        }
#else
    utsname u{};
    if (uname(&u) == 0)
        snprintf(text, sizeof(text), "%s %s %s", u.sysname, u.release, u.machine);
#endif
    return text;
}
} // namespace

void Open(const fs::path& dataDir)
{
    // Crash handlers first: they work without a file too (the message box).
    std::set_terminate(OnTerminate);
#if defined(_WIN32)
    SetUnhandledExceptionFilter(OnCrash);
#else
    for (int sig : { SIGSEGV, SIGBUS, SIGILL, SIGFPE })
        signal(sig, OnSignal);
#endif
    signal(SIGABRT, OnAbort);
    if (dataDir.empty())
        return;
    std::error_code ec;
    fs::create_directories(dataDir, ec);
    const fs::path path = dataDir / "setup.log";
    fs::rename(path, dataDir / "setup-previous.log", ec);
#if defined(_WIN32)
    gFile = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (gFile == INVALID_HANDLE_VALUE)
        return;
#else
    gFile = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (gFile < 0)
        return;
#endif
    gPath = path;
    const auto u8 = path.u8string();
    snprintf(gPathText, sizeof(gPathText), "%.*s", int(u8.size()), reinterpret_cast<const char*>(u8.data()));
    const std::time_t now = std::time(nullptr);
    char date[64] = "";
    std::strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
    Line("DevilsThirdSetup (built " __DATE__ " " __TIME__ "), started %s on %s", date, SystemDescription().c_str());
}

fs::path Path()
{
    return gPath;
}

void Line(const char* format, ...)
{
    char buf[4096];
    const int n = Stamp(buf, sizeof(buf));
    va_list args;
    va_start(args, format);
    int m = vsnprintf(buf + n, sizeof(buf) - size_t(n) - 1, format, args);
    va_end(args);
    if (m < 0)
        m = 0;
    size_t len = std::min(size_t(n) + size_t(m), sizeof(buf) - 2);
    buf[len++] = '\n';
    std::lock_guard lock(gMutex);
    Write(buf, len);
}

void Fatal(const std::string& message)
{
    Line("fatal: %s", message.c_str());
    CrashBox(message.c_str());
}
} // namespace setup::log
