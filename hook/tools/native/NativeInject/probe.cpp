// ---------------------------------------------------------------------------
//  probe.dll -- the third witness that a remote LoadLibraryW really loaded us.
//
//  A remote thread's exit code tells the injector what LoadLibraryW returned, and
//  the target's module list tells it the image is mapped.  Neither proves that
//  the loader ran *our* initialisation, so this DLL appends a line to the file
//  named by the environment variable DRELAY_PROBE_LOG -- read inside the target
//  process, at DllMain(DLL_PROCESS_ATTACH) time.  The injector never touches that
//  file, so its content can only come from the loader running in the target.
//
//  Deliberately minimal, because DllMain runs under the loader lock:
//    * no heap allocation, no CreateThread, no LoadLibrary, no C++ runtime;
//    * one CreateFileW/WriteFile/CloseHandle and a GetEnvironmentVariableW.
//  It also writes the module's own base address from its HMODULE, which is the
//  value the injector compares against the remote thread's exit code.
//
//  Build: cl /LD /MT probe.cpp /Fe:probe.dll   (exports nothing on purpose; the
//  module is identified by its file name in the target's module list)
// ---------------------------------------------------------------------------

#include <windows.h>
#include <stdarg.h>
#include <stdio.h>

static void AppendLine(const wchar_t* fmt, ...)
{
    wchar_t path[MAX_PATH * 2] = {0};
    if (GetEnvironmentVariableW(L"DRELAY_PROBE_LOG", path, ARRAYSIZE(path)) == 0) return;

    wchar_t line[1024] = {0};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(line, ARRAYSIZE(line), _TRUNCATE, fmt, ap);
    va_end(ap);

    // Append, then convert the UTF-16 line to UTF-8 so the file is readable by any
    // tool without guessing the encoding.
    HANDLE f = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;

    char utf8[2048] = {0};
    int n = WideCharToMultiByte(CP_UTF8, 0, line, -1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
    if (n > 0)
    {
        DWORD wrote = 0;
        WriteFile(f, utf8, (DWORD)(n - 1), &wrote, nullptr);
    }
    CloseHandle(f);
}

BOOL APIENTRY DllMain(HMODULE self, DWORD reason, LPVOID /*reserved*/)
{
    switch (reason)
    {
    case DLL_PROCESS_ATTACH:
        // Do not create threads here; the loader lock is held.  A file write is
        // the cheapest thing that is still observable from outside.
        AppendLine(L"probe.dll ATTACH pid=%lu self=0x%016llX tick=%lu\n",
                   GetCurrentProcessId(), (unsigned long long)(ULONG_PTR)self, GetTickCount());
        break;
    case DLL_PROCESS_DETACH:
        AppendLine(L"probe.dll DETACH pid=%lu self=0x%016llX tick=%lu\n",
                   GetCurrentProcessId(), (unsigned long long)(ULONG_PTR)self, GetTickCount());
        break;
    case DLL_THREAD_ATTACH:
    case DLL_THREAD_DETACH:
        break;
    }
    return TRUE;
}
