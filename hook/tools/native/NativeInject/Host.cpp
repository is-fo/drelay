// ---------------------------------------------------------------------------
//  Host.exe -- a synthetic injection target that ALSO models the one behaviour of
//  the game that matters to an injector: the shipped image starts, spawns an
//  identical second instance of itself with the same command line, and the first
//  instance exits 0 almost immediately.
//
//  Measured on DarzasDominionGame.exe (docs/hook/aot/NATIVE-MAP.md, N0.4):
//      stage 1  pid 41072  -> CreateProcessW(self, same argv) -> exit 0 at 1.1 s
//      stage 2  pid 45360  -> ppid 41072, same image, same command line, runs on
//  so a naive "find the process by name, inject" picks stage 1 and injects into a
//  process that is about to disappear.  This host reproduces that with no game
//  involved:
//
//      DRELAY_HOST_RELAUNCH=1 Host.exe 8
//        stage 1: creates Local\DrelayHostRelaunch, spawns itself with the same
//                 command line, sleeps 200 ms, exits 0
//        stage 2: finds the mutex already exists, so it is the real host: prints
//                 its pid and sleeps
//
//  The command line of both stages is identical, and the child inherits the
//  environment, so the *only* difference an outside observer can use is the
//  process creation time -- which is exactly what NativeInject's --settle tests.
//
//  Without DRELAY_HOST_RELAUNCH it is the simple target: sleep, exit 42.
//
//  Usage: Host.exe [seconds]   (default 5)
// ---------------------------------------------------------------------------

#include <windows.h>
#include <stdarg.h>
#include <stdio.h>

static void Say(const wchar_t* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vwprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

int wmain(int argc, wchar_t** argv)
{
    int seconds = 5;
    if (argc > 1) seconds = _wtoi(argv[1]);
    if (seconds <= 0) seconds = 5;

    wchar_t relaunch[8] = {0};
    bool wantRelaunch = GetEnvironmentVariableW(L"DRELAY_HOST_RELAUNCH", relaunch, ARRAYSIZE(relaunch)) > 0;

    if (wantRelaunch)
    {
        // First instance creates the object; the child sees ERROR_ALREADY_EXISTS.
        HANDLE mutex = CreateMutexW(nullptr, FALSE, L"Local\\DrelayHostRelaunch");
        bool first = (mutex != nullptr) && (GetLastError() != ERROR_ALREADY_EXISTS);
        if (first)
        {
            wchar_t self[MAX_PATH] = {0};
            GetModuleFileNameW(nullptr, self, ARRAYSIZE(self));
            wchar_t cmd[1024];
            _snwprintf_s(cmd, ARRAYSIZE(cmd), _TRUNCATE, L"\"%s\" %d", self, seconds);

            STARTUPINFOW si = {0};
            si.cb = sizeof(si);
            PROCESS_INFORMATION pi = {0};
            // lpEnvironment = nullptr: the child inherits our environment, including
            // DRELAY_PROBE_LOG, which is what makes the probe's DllMain observable.
            BOOL ok = CreateProcessW(self, cmd, nullptr, nullptr, FALSE, 0, nullptr,
                                     nullptr, &si, &pi);
            Say(L"Host.exe stage 1 pid=%lu -> spawned %s (ok=%d, child pid=%lu); exiting 0\n",
                GetCurrentProcessId(), cmd, ok, ok ? pi.dwProcessId : 0);
            if (ok) { CloseHandle(pi.hThread); CloseHandle(pi.hProcess); }
            // The game's launcher lived ~1.1 s (measured); match that so the window in
            // which two same-named processes exist is observable.
            Sleep(1200);
            return 0; // same shape as the game: the launcher's exit code is 0
        }
        if (mutex) CloseHandle(mutex);
    }

    wchar_t logPath[512] = {0};
    DWORD n = GetEnvironmentVariableW(L"DRELAY_PROBE_LOG", logPath, ARRAYSIZE(logPath));

    Say(L"Host.exe stage 2 pid=%lu sleeping %d s\n", GetCurrentProcessId(), seconds);
    Say(L"  DRELAY_PROBE_LOG = %s\n", n ? logPath : L"(unset)");
    Say(L"  ready for injection at tick %lu\n", GetTickCount());

    for (int i = 0; i < seconds * 10; ++i) Sleep(100);

    Say(L"Host.exe pid=%lu done\n", GetCurrentProcessId());
    return 42;
}

