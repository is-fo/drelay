// ---------------------------------------------------------------------------
//  NativeInject.exe -- create a remote thread in an existing process that calls
//  LoadLibraryW on a DLL of our choosing, and report what actually happened.
//
//  WHY THIS EXISTS (docs/hook/aot/PLAN-NATIVE-HOOK.md, spike N0.4)
//  -----------------------------------------------------------
//  The 5.8.3 image is a NativeAOT executable, so the old managed entry point --
//  DOTNET_STARTUP_HOOKS, i.e. "our code runs before Main" -- is gone with the
//  .NET host that honoured it.  Every remaining anchor in the plan is a *late*
//  anchor: the game is already running, the window already exists, and we arrive
//  afterwards through the ordinary Win32 injection path.  This program is that
//  path, with no debugger, no MinHook and no game code: OpenProcess ->
//  VirtualAllocEx -> WriteProcessMemory -> CreateRemoteThread(LoadLibraryW).
//
//  It is deliberately noisy about *evidence*, because "the injection worked" is
//  otherwise an article of faith:
//    * the remote thread's exit code is LoadLibraryW's return value -- the
//      HMODULE of the loaded module, truncated to 32 bits by the thread ABI
//      (a real caveat on x64: a base above 4 GB shows as its low half);
//    * a zero exit code means LoadLibraryW returned NULL, i.e. the load failed
//      (missing dependency, wrong bitness, DllMain refused -- DllMain returning
//      FALSE makes LoadLibrary fail, which is the documented behaviour);
//    * so we also enumerate the target's modules *after* the call and look for
//      the DLL by name.  A module present with a base whose low 32 bits equal the
//      thread exit code is the two-witness confirmation that DllMain ran and the
//      image is mapped in the target.  A file the DLL's DllMain writes is the
//      third witness, and that one is entirely outside this program's control.
//
//  The LoadLibraryW address is resolved *in the target*, not assumed: we find
//  kernel32's base in the target through a Toolhelp module snapshot and walk that
//  module's export directory with ReadProcessMemory.  Assuming our own
//  GetProcAddress value is valid requires kernel32 to be mapped at the same base
//  in both processes; that happens to hold for the known system DLLs, but a
//  silently wrong function pointer in a remote thread is an access violation in
//  someone else's process, so it is verified rather than assumed.
//
//  Usage:
//    NativeInject.exe --name DarzasDominionGame.exe --dll C:\path\to\probe.dll
//    NativeInject.exe --pid 1234 --dll C:\path\to\probe.dll
//    options: --timeout <sec>   how long to wait for the process (default 30)
//             --thread-timeout <sec>  how long to wait for LoadLibrary (default 15)
//             --keep            do not FreeLibrary on the way out (default: free)
//
//  Exit codes: 0 = module confirmed loaded in the target
//              1 = usage / argument error
//              2 = process never appeared (or died) within the timeout
//              3 = could not open the process with the rights we need
//              4 = remote allocation / write / thread creation failed
//              5 = remote thread returned 0, or the module was not found after
// ---------------------------------------------------------------------------

#include <windows.h>
#include <tlhelp32.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#pragma comment(lib, "psapi.lib")

static void Log(const wchar_t* fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vwprintf(fmt, ap);
    va_end(ap);
    fflush(stdout);
}

static void Err(const wchar_t* what)
{
    DWORD e = GetLastError();
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, e, 0, (LPWSTR)&msg, 0, nullptr);
    if (msg)
    {
        size_t n = wcslen(msg);
        while (n && (msg[n - 1] == L'\n' || msg[n - 1] == L'\r')) msg[--n] = 0;
        Log(L"  ! %s failed: error %lu (%s)\n", what, e, msg);
        LocalFree(msg);
    }
    else
    {
        Log(L"  ! %s failed: error %lu\n", what, e);
    }
}

// --- Toolhelp helpers ------------------------------------------------------

struct ModInfo
{
    DWORD64 base = 0;
    DWORD   size = 0;
    DWORD   pid = 0;
    wchar_t name[MAX_PATH] = {0};
    wchar_t path[MAX_PATH] = {0};
};

static bool FindModuleInProcess(DWORD pid, const wchar_t* nameOrNull, ModInfo* out)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) return false;

    MODULEENTRY32W me = {0};
    me.dwSize = sizeof(me);
    bool found = false;
    if (Module32FirstW(snap, &me))
    {
        do
        {
            if (nameOrNull == nullptr || _wcsicmp(me.szModule, nameOrNull) == 0)
            {
                out->base = (DWORD64)me.modBaseAddr;
                out->size = me.modBaseSize;
                out->pid = me.th32ProcessID;
                wcsncpy_s(out->name, me.szModule, _TRUNCATE);
                wcsncpy_s(out->path, me.szExePath, _TRUNCATE);
                found = true;
                break;
            }
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    return found;
}

// Enumerate the whole module list, for the report.
static void ListModules(DWORD pid, int limit)
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (snap == INVALID_HANDLE_VALUE) { Err(L"CreateToolhelp32Snapshot(modules)"); return; }
    MODULEENTRY32W me = {0};
    me.dwSize = sizeof(me);
    int n = 0;
    if (Module32FirstW(snap, &me))
    {
        do
        {
            ++n;
            if (n <= limit)
                Log(L"    %-30s base 0x%016llX size %8lu\n", me.szModule,
                    (unsigned long long)(DWORD64)me.modBaseAddr, me.modBaseSize);
        } while (Module32NextW(snap, &me));
    }
    CloseHandle(snap);
    Log(L"  (%d modules total)\n", n);
}

// --- remote PE export resolution ------------------------------------------

// Read the export directory of a module already mapped in the target and return
// the absolute address of the named export.  Everything is read with
// ReadProcessMemory: we never dereference a pointer that belongs to the target.
static DWORD64 RemoteGetProcAddress(HANDLE proc, DWORD64 modBase, const char* want)
{
    IMAGE_DOS_HEADER dos = {0};
    if (!ReadProcessMemory(proc, (LPCVOID)modBase, &dos, sizeof(dos), nullptr)) return 0;
    if (dos.e_magic != IMAGE_DOS_SIGNATURE) return 0;

    IMAGE_NT_HEADERS64 nt = {0};
    if (!ReadProcessMemory(proc, (LPCVOID)(modBase + dos.e_lfanew), &nt, sizeof(nt), nullptr)) return 0;
    if (nt.Signature != IMAGE_NT_SIGNATURE) return 0;

    const IMAGE_DATA_DIRECTORY& ed = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (ed.VirtualAddress == 0 || ed.Size == 0) return 0;

    IMAGE_EXPORT_DIRECTORY exp = {0};
    if (!ReadProcessMemory(proc, (LPCVOID)(modBase + ed.VirtualAddress), &exp, sizeof(exp), nullptr)) return 0;

    // Sanity: the export directory must live inside the export data directory.
    if (exp.NumberOfNames > 65536 || exp.NumberOfFunctions > 65536) return 0;

    size_t nameBytes = (size_t)exp.NumberOfNames * sizeof(DWORD);
    size_t ordBytes = (size_t)exp.NumberOfNames * sizeof(WORD);
    size_t funBytes = (size_t)exp.NumberOfFunctions * sizeof(DWORD);
    DWORD* names = (DWORD*)malloc(nameBytes);
    WORD* ords = (WORD*)malloc(ordBytes);
    DWORD* funcs = (DWORD*)malloc(funBytes);
    DWORD64 result = 0;
    if (names && ords && funcs &&
        ReadProcessMemory(proc, (LPCVOID)(modBase + exp.AddressOfNames), names, nameBytes, nullptr) &&
        ReadProcessMemory(proc, (LPCVOID)(modBase + exp.AddressOfNameOrdinals), ords, ordBytes, nullptr) &&
        ReadProcessMemory(proc, (LPCVOID)(modBase + exp.AddressOfFunctions), funcs, funBytes, nullptr))
    {
        for (DWORD i = 0; i < exp.NumberOfNames; ++i)
        {
            char name[256] = {0};
            if (!ReadProcessMemory(proc, (LPCVOID)(modBase + names[i]), name, sizeof(name) - 1, nullptr))
                continue;
            if (strcmp(name, want) == 0)
            {
                WORD ord = ords[i];
                if (ord < exp.NumberOfFunctions)
                    result = modBase + funcs[ord];
                break;
            }
        }
    }
    free(names);
    free(ords);
    free(funcs);
    return result;
}

// --- process waiting -------------------------------------------------------

// Age of a process, in milliseconds, or -1 if it cannot be read.
static long long ProcessAgeMs(DWORD pid)
{
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return -1;
    FILETIME created, exited, kernel, user;
    long long age = -1;
    if (GetProcessTimes(h, &created, &exited, &kernel, &user))
    {
        FILETIME now;
        GetSystemTimeAsFileTime(&now);
        ULARGE_INTEGER a, b;
        a.LowPart = created.dwLowDateTime;   a.HighPart = created.dwHighDateTime;
        b.LowPart = now.dwLowDateTime;       b.HighPart = now.dwHighDateTime;
        age = (long long)((b.QuadPart - a.QuadPart) / 10000ULL);
    }
    CloseHandle(h);
    return age;
}

// Wait for a process by image name.
//
// settleMs is the whole point of this function's shape.  The 5.8.3 image starts,
// spawns an identical copy of itself, and the first copy exits in about a second
// (measured; see docs/hook/aot/NATIVE-MAP.md N0.4).  Two processes therefore share the
// image name, and the one that appears *first* is the one that is about to leave.
// With settleMs > 0 a candidate is only accepted once it has already been alive
// that long, which selects the surviving stage.
static DWORD WaitForProcessByName(const wchar_t* name, int timeoutSec, int settleMs)
{
    DWORD start = GetTickCount();
    for (;;)
    {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap != INVALID_HANDLE_VALUE)
        {
            PROCESSENTRY32W pe = {0};
            pe.dwSize = sizeof(pe);
            if (Process32FirstW(snap, &pe))
            {
                do
                {
                    if (_wcsicmp(pe.szExeFile, name) != 0) continue;
                    DWORD pid = pe.th32ProcessID;
                    if (settleMs <= 0)
                    {
                        CloseHandle(snap);
                        return pid;
                    }
                    long long age = ProcessAgeMs(pid);
                    if (age >= settleMs)
                    {
                        Log(L"  candidate pid %lu accepted: age %lld ms >= settle %d ms\n", pid, age, settleMs);
                        CloseHandle(snap);
                        return pid;
                    }
                    else
                    {
                        Log(L"  candidate pid %lu skipped: age %lld ms < settle %d ms (self-relaunching launcher?)\n",
                            pid, age, settleMs);
                    }
                } while (Process32NextW(snap, &pe));
            }
            CloseHandle(snap);
        }
        if ((int)((GetTickCount() - start) / 1000) >= timeoutSec) return 0;
        Sleep(100);
    }
}

static bool WaitForProcessByPid(DWORD pid, int timeoutSec)
{
    DWORD start = GetTickCount();
    for (;;)
    {
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (h)
        {
            DWORD code = 0;
            bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
            CloseHandle(h);
            if (alive) return true;
            return false;
        }
        if ((int)((GetTickCount() - start) / 1000) >= timeoutSec) return false;
        Sleep(100);
    }
}

// --- main ------------------------------------------------------------------

int wmain(int argc, wchar_t** argv)
{
    const wchar_t* name = nullptr;
    const wchar_t* dllArg = nullptr;
    DWORD pidArg = 0;
    int procTimeout = 30;
    int threadTimeout = 15;
    int settleMs = 0;
    bool keep = false;

    for (int i = 1; i < argc; ++i)
    {
        if (_wcsicmp(argv[i], L"--name") == 0 && i + 1 < argc) name = argv[++i];
        else if (_wcsicmp(argv[i], L"--pid") == 0 && i + 1 < argc) pidArg = (DWORD)_wtoi(argv[++i]);
        else if (_wcsicmp(argv[i], L"--dll") == 0 && i + 1 < argc) dllArg = argv[++i];
        else if (_wcsicmp(argv[i], L"--timeout") == 0 && i + 1 < argc) procTimeout = _wtoi(argv[++i]);
        else if (_wcsicmp(argv[i], L"--thread-timeout") == 0 && i + 1 < argc) threadTimeout = _wtoi(argv[++i]);
        else if (_wcsicmp(argv[i], L"--settle") == 0 && i + 1 < argc) settleMs = _wtoi(argv[++i]);
        else if (_wcsicmp(argv[i], L"--keep") == 0) keep = true;
        else
        {
            Log(L"unknown or incomplete argument: %s\n", argv[i]);
            name = nullptr; dllArg = nullptr;
            break;
        }
    }

    if ((!name && !pidArg) || !dllArg)
    {
        Log(L"usage: NativeInject.exe (--name <exe> | --pid <n>) --dll <path>\n"
            L"       [--timeout <sec>] [--thread-timeout <sec>] [--settle <ms>] [--keep]\n"
            L"\n"
            L"  --settle <ms>  only accept a process that has already been alive this long.\n"
            L"                 Needed when the target relaunches itself (the launcher exits 0\n"
            L"                 about a second after the real process starts).\n");
        return 1;
    }

    // Absolute DLL path: the remote thread runs in the target's address space and
    // LoadLibraryW resolves a relative path against *its* working directory, not
    // ours.  Resolve here so the path means the same thing in both processes.
    wchar_t dllPath[MAX_PATH * 2] = {0};
    if (GetFullPathNameW(dllArg, ARRAYSIZE(dllPath), dllPath, nullptr) == 0)
    {
        Err(L"GetFullPathNameW");
        return 1;
    }
    if (GetFileAttributesW(dllPath) == INVALID_FILE_ATTRIBUTES)
    {
        Log(L"DLL not found: %s\n", dllPath);
        return 1;
    }

    Log(L"NativeInject\n");
    Log(L"  dll        : %s\n", dllPath);
    Log(L"  target     : %s\n", name ? name : L"(by pid)");
    Log(L"  own pid    : %lu\n", GetCurrentProcessId());

    DWORD pid = 0;
    DWORD waitStart = GetTickCount();
    if (pidArg)
    {
        if (!WaitForProcessByPid(pidArg, procTimeout))
        {
            Log(L"pid %lu never became alive within %d s\n", pidArg, procTimeout);
            return 2;
        }
        pid = pidArg;
    }
    else
    {
        pid = WaitForProcessByName(name, procTimeout, settleMs);
        if (pid == 0)
        {
            Log(L"process '%s' never appeared within %d s\n", name, procTimeout);
            return 2;
        }
    }
    DWORD waitMs = GetTickCount() - waitStart;
    Log(L"  target pid : %lu (waited %lu ms)\n", pid, waitMs);

    // OpenProcess(PROCESS_ALL_ACCESS) is often refused; ask for exactly what the
    // three calls below need.
    const DWORD rights = PROCESS_CREATE_THREAD | PROCESS_QUERY_INFORMATION |
                         PROCESS_VM_OPERATION | PROCESS_VM_WRITE | PROCESS_VM_READ | SYNCHRONIZE;
    HANDLE proc = OpenProcess(rights, FALSE, pid);
    if (!proc)
    {
        Err(L"OpenProcess");
        return 3;
    }

    // 1. kernel32 in the *target*, then LoadLibraryW resolved inside it.
    ModInfo k32;
    if (!FindModuleInProcess(pid, L"kernel32.dll", &k32))
    {
        Err(L"FindModuleInProcess(kernel32.dll)");
        CloseHandle(proc);
        return 4;
    }
    DWORD64 pLoadLibraryW = RemoteGetProcAddress(proc, k32.base, "LoadLibraryW");
    Log(L"  kernel32   : base 0x%016llX (target)\n", (unsigned long long)k32.base);
    Log(L"  LoadLibraryW: 0x%016llX (resolved from the target's export table)\n",
        (unsigned long long)pLoadLibraryW);
    Log(L"  own LoadLibraryW: 0x%016llX%s\n", (unsigned long long)(DWORD64)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"),
        (pLoadLibraryW && pLoadLibraryW == (DWORD64)(ULONG_PTR)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"))
            ? L"  (same base in both processes)" : L"  (DIFFERENT base -- remote resolution was required)");
    if (!pLoadLibraryW)
    {
        Log(L"could not resolve LoadLibraryW in the target\n");
        CloseHandle(proc);
        return 4;
    }

    // 2. Remote buffer holding the UTF-16 path.
    SIZE_T bytes = (wcslen(dllPath) + 1) * sizeof(wchar_t);
    void* remote = VirtualAllocEx(proc, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!remote)
    {
        Err(L"VirtualAllocEx");
        CloseHandle(proc);
        return 4;
    }
    Log(L"  remote buf : 0x%016llX (%zu bytes)\n", (unsigned long long)(DWORD64)(ULONG_PTR)remote, bytes);

    SIZE_T written = 0;
    if (!WriteProcessMemory(proc, remote, dllPath, bytes, &written) || written != bytes)
    {
        Err(L"WriteProcessMemory");
        VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
        CloseHandle(proc);
        return 4;
    }

    // 3. The thread.  Start address is LoadLibraryW, its only argument is the path,
    //    so the thread's exit code is the HMODULE (or 0 on failure).
    DWORD tid = 0;
    HANDLE thread = CreateRemoteThread(proc, nullptr, 0,
                                       (LPTHREAD_START_ROUTINE)(ULONG_PTR)pLoadLibraryW,
                                       remote, 0, &tid);
    if (!thread)
    {
        Err(L"CreateRemoteThread");
        VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
        CloseHandle(proc);
        return 4;
    }
    Log(L"  remote tid : %lu\n", tid);

    DWORD wr = WaitForSingleObject(thread, (DWORD)threadTimeout * 1000);
    DWORD exitCode = 0;
    bool haveCode = false;
    if (wr == WAIT_OBJECT_0)
    {
        if (GetExitCodeThread(thread, &exitCode)) haveCode = true;
    }
    else
    {
        Log(L"  ! remote thread did not finish within %d s\n", threadTimeout);
    }

    Log(L"\n--- evidence ---\n");
    if (haveCode)
        Log(L"  remote thread exit code : 0x%08lX  (low 32 bits of LoadLibraryW's HMODULE)\n", exitCode);
    else
        Log(L"  remote thread exit code : <unavailable>\n");

    // 4. Two independent confirmations: the module list, and (outside our control)
    //    whatever the DLL's DllMain wrote.
    wchar_t dllName[MAX_PATH] = {0};
    const wchar_t* slash = wcsrchr(dllPath, L'\\');
    wcsncpy_s(dllName, slash ? slash + 1 : dllPath, _TRUNCATE);

    Sleep(100); // let the loader finish publishing the entry
    ModInfo injected;
    bool found = FindModuleInProcess(pid, dllName, &injected);
    if (found)
    {
        Log(L"  module in target        : YES  %s base 0x%016llX size %lu\n",
            injected.name, (unsigned long long)injected.base, injected.size);
        Log(L"  base low 32 bits        : 0x%08lX %s\n", (DWORD)(injected.base & 0xFFFFFFFF),
            (haveCode && (DWORD)(injected.base & 0xFFFFFFFF) == exitCode)
                ? L"== thread exit code (match)"
                : L"!= thread exit code (mismatch -- investigate)");
    }
    else
    {
        Log(L"  module in target        : NO\n");
    }

    if (found)
    {
        Log(L"\n  modules in the target after injection:\n");
        ListModules(pid, 12);
    }

    int rc = (found && haveCode && exitCode != 0) ? 0 : 5;

    if (found && !keep)
    {
        // Symmetry: leave the target as we found it.  A second remote thread runs
        // FreeLibrary so the DLL's DllMain(DLL_PROCESS_DETACH) is exercised too.
        // (kernel32 exports `FreeLibrary`; there is no `FreeLibraryW` -- the name
        // is a plain ANSI-named function, unlike LoadLibraryW.)
        DWORD64 pFree = RemoteGetProcAddress(proc, k32.base, "FreeLibrary");
        if (pFree)
        {
            HANDLE t2 = CreateRemoteThread(proc, nullptr, 0,
                                           (LPTHREAD_START_ROUTINE)(ULONG_PTR)pFree,
                                           (void*)(ULONG_PTR)injected.base, 0, nullptr);
            if (t2)
            {
                WaitForSingleObject(t2, 5000);
                DWORD fc = 0;
                GetExitCodeThread(t2, &fc);
                Log(L"  FreeLibrary thread exit : %lu (1 = unloaded)\n", fc);
                CloseHandle(t2);
            }
        }
        else
        {
            Log(L"  ! could not resolve FreeLibrary in the target; module left loaded\n");
        }
    }

    CloseHandle(thread);
    VirtualFreeEx(proc, remote, 0, MEM_RELEASE);
    CloseHandle(proc);

    Log(L"\nresult: %s\n", rc == 0 ? L"PASS" : L"FAIL");
    return rc;
}
