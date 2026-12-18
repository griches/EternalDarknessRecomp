// Windows stand-ins for POSIX calls (see compat.h).
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "host/compat.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

int ed_clock_gettime(int clock_id, struct timespec* ts) {
    (void)clock_id;
    static LARGE_INTEGER freq;
    if (freq.QuadPart == 0)
        QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    ts->tv_sec = (time_t)(now.QuadPart / freq.QuadPart);
    ts->tv_nsec = (long)((now.QuadPart % freq.QuadPart) * 1000000000LL / freq.QuadPart);
    return 0;
}

int ed_rename_replace(const char* from, const char* to) {
    return MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)
               ? 0
               : -1;
}

// The ready-made Windows folder holds a game for each disc beside each other:
// EternalDarkness.exe (European, GEDP01) and EternalDarkness-<id>.exe.
static bool disc_game_path(const char* id, wchar_t* out, DWORD size) {
    const DWORD n = GetModuleFileNameW(NULL, out, size);
    if (n == 0 || n >= size)
        return false;
    wchar_t* slash = wcsrchr(out, L'\\');
    if (slash == NULL)
        return false;
    slash[1] = L'\0';
    wchar_t name[64];
    if (strcmp(id, "GEDP01") == 0)
        swprintf(name, 64, L"EternalDarkness.exe");
    else
        swprintf(name, 64, L"EternalDarkness-%hs.exe", id);
    return wcscat_s(out, size, name) == 0;
}

bool ed_disc_game_exists(const char* id) {
    wchar_t exe[MAX_PATH * 2];
    return disc_game_path(id, exe, MAX_PATH * 2) && GetFileAttributesW(exe) != INVALID_FILE_ATTRIBUTES;
}

void ed_start_disc_game(const char* id, const char* iso) {
    wchar_t exe[MAX_PATH * 2];
    if (!disc_game_path(id, exe, MAX_PATH * 2))
        return;
    char lower[8] = {0};
    for (int i = 0; i < 6 && id[i] != '\0'; i++)
        lower[i] = (char)(id[i] >= 'A' && id[i] <= 'Z' ? id[i] - 'A' + 'a' : id[i]);
    char args[2048];
    if (strcmp(id, "GEDP01") == 0)
        snprintf(args, sizeof args, " generated/main.dol --iso \"%s\" --max-blocks 1000000000000000", iso);
    else
        snprintf(args, sizeof args, " generated-%s/main.dol --iso \"%s\" --max-blocks 1000000000000000", lower, iso);
    wchar_t wargs[2048];
    if (MultiByteToWideChar(CP_UTF8, 0, args, -1, wargs, 2048) == 0)
        return;
    wchar_t command[MAX_PATH * 2 + 2048 + 4];
    swprintf(command, sizeof command / sizeof command[0], L"\"%ls\"%ls", exe, wargs);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    ZeroMemory(&si, sizeof si);
    si.cb = sizeof si;
    // Handles inherited: play.bat's log keeps getting the new game's output.
    if (!CreateProcessW(exe, command, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi))
        return;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    // As exec does elsewhere: this game ends here, without its shutdown.
    TerminateProcess(GetCurrentProcess(), 0);
}
#else
// Nothing to stand in for: the POSIX calls exist.
typedef int ed_compat_unused;
#endif
