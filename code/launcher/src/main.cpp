#include <Windows.h>

#include <launcher/project.h>

// A client that restarts itself to apply a server's content passes its own process id: the game
// must be gone before it is started again.
static void WaitForPreviousInstance() {
    const wchar_t *arg = wcsstr(GetCommandLineW(), L"--wait-pid=");
    if (!arg) {
        return;
    }
    const DWORD pid = static_cast<DWORD>(_wtoi(arg + 11));
    if (pid == 0) {
        return;
    }
    if (const HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid)) {
        WaitForSingleObject(process, 30000);
        CloseHandle(process);
    }
    Sleep(1500);
}

int main(void) {
    WaitForPreviousInstance();
    Framework::Launcher::ProjectConfiguration config;
    config.destinationDllName = L"MafiaMPClient.dll";
    config.executableName     = L"mafiadefinitiveedition.exe";
    config.name               = "MafiaMP";
    config.platforms          = {std::make_shared<Framework::Launcher::Platforms::Steam>(Framework::Launcher::Platforms::Steam::Options {.appId = 1030840})};
    config.verifyGameIntegrity = true;
    config.supportedGameVersions = {3168979183};

#ifdef FW_DEBUG
    config.allocateDeveloperConsole = true;
    config.developerConsoleTitle = L"mafiamp: dev-console";
#endif

    Framework::Launcher::Project project(config);
    if (!project.Launch()) {
        return 1;
    }
    return 0;
}
