#include "app.h"

#include <shellapi.h>
#include <windows.h>

int WINAPI wWinMain(
    _In_ HINSTANCE instance,
    _In_opt_ HINSTANCE,
    _In_ PWSTR,
    _In_ int showCommand)
{
    std::wstring initialFilePath;
    bool automationMode = false;
    bool automationVisible = false;
    int argumentCount = 0;
    PWSTR* arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (arguments != nullptr) {
        for (int index = 1; index < argumentCount; ++index) {
            if (arguments[index] == nullptr) {
                continue;
            }

            const std::wstring argument = arguments[index];
            if (argument == L"--automation") {
                automationMode = true;
                continue;
            }

            if (argument == L"--automation-visible") {
                automationMode = true;
                automationVisible = true;
                continue;
            }

            if (initialFilePath.empty()) {
                initialFilePath = argument;
            }
        }
        LocalFree(arguments);
    }

    // The test runner owns this desktop. Join it before COM or the editor
    // creates any windows, including those used by visible menu tests.
    if (automationMode) {
        wchar_t name[96]{};
        const DWORD length = GetEnvironmentVariableW(L"CLASSIC_NOTEPAD_TEST_DESKTOP", name, ARRAYSIZE(name));
        if (length) {
            if (length >= ARRAYSIZE(name) || std::wstring(name).find(L"ClassicNotepadTests-") != 0) return 1;
            const auto desktop = OpenDesktopW(name, 0, FALSE, DESKTOP_CREATEWINDOW | DESKTOP_CREATEMENU |
                DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS | DESKTOP_ENUMERATE);
            if (!desktop || !SetThreadDesktop(desktop)) return 1;
        }
    }

    ClassicNotepadApp app(instance);
    if (automationMode) {
        return app.RunAutomation(showCommand, initialFilePath, automationVisible);
    }

    return app.Run(showCommand, initialFilePath);
}
