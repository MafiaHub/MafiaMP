#include <MinHook.h>
#include <Windows.h>
#include <Shlwapi.h>
#include <ctime>
#include <utils/hooking/hook_function.h>
#include <utils/hooking/hooking.h>

#include "core/game_content.h"

HBITMAP WINAPI LoadBitmapA_Hook(HINSTANCE hInstance, LPCSTR lpBitmapName) {
    return static_cast<HBITMAP>(LoadImage(NULL, "files/data/splash.bmp", IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE));
}

// HANDLE, not HFILE: a 32-bit return type only worked while the compiler turned every return into a
// tail jump. Anything else truncates INVALID_HANDLE_VALUE and the game takes a failed open for a file.
typedef HANDLE(WINAPI *CreateFileA_t)(LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes, HANDLE hTemplateFile);

CreateFileA_t CreateFileA__Original = nullptr;
HANDLE WINAPI CreateFileA__Hook(LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode, LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes, HANDLE hTemplateFile) {
    if (lpFileName && strstr(lpFileName, "cine_loading_screen")) {
        TCHAR szPath[MAX_PATH] = {0};
        GetModuleFileName(NULL, szPath, MAX_PATH);
        PathRemoveFileSpec(szPath);

        srand(time(NULL));
        const auto randomLoading = rand() % 7 + 1;

        TCHAR szVideo[MAX_PATH] = {0};
        sprintf_s(szVideo, MAX_PATH, "%s\\files\\data\\loading\\loading0%d.bik", szPath, randomLoading);
        return CreateFileA__Original(szVideo, dwDesiredAccess, dwShareMode, lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    }

    // Game files a server ships are read from its unpacked content instead of the installed game.
    if (MafiaMP::Core::GameContent::IsPlainRead(dwDesiredAccess, dwCreationDisposition, dwFlagsAndAttributes)) {
        struct Args {
            LPCSTR name;
            DWORD access, share;
            LPSECURITY_ATTRIBUTES security;
            DWORD disposition, flags;
            HANDLE templateFile;
        } args {lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile};
        void *handle = nullptr;
        const auto open = [](const wchar_t *path, void *context) -> void * {
            const auto &a = *static_cast<Args *>(context);
            // The unpacked copy is opened by its wide path: the client folder need not fit the ANSI code page.
            return path ? CreateFileW(path, a.access, a.share, a.security, a.disposition, a.flags, a.templateFile) : CreateFileA__Original(a.name, a.access, a.share, a.security, a.disposition, a.flags, a.templateFile);
        };
        if (MafiaMP::Core::GameContent::Get().Open(lpFileName, open, &args, handle)) {
            return handle;
        }
    }

    return CreateFileA__Original(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes, dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

static InitFunction init([]() {
    // Hook the splashscreen
    MH_CreateHook((LPVOID)&LoadBitmapA, (PBYTE)&LoadBitmapA_Hook, nullptr);

    // Hook the loading screen
    MH_CreateHook((LPVOID)&CreateFileA, (PBYTE)&CreateFileA__Hook, reinterpret_cast<void **>(&CreateFileA__Original));
    },
    "LoadingScreen");
