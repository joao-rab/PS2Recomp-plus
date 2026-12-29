#include "host_menu.h"

#include <iostream>
#include <string>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#elif !defined(__ANDROID__) && !defined(__vita__)
#include <unistd.h>
#endif

// What the windows and the runtime need of the menu, with or without Dear ImGui.
namespace ps2host
{
    MenuState &menu()
    {
        static MenuState state;
        return state;
    }

    void openMenu(bool open)
    {
        menu().open = open;
        menu().settings = menu().help = menu().cheats = menu().capturing = false;
    }

    void menuBack()
    {
        if (menu().capturing) menu().capturing = false;
        else if (menu().settings) menu().settings = false;
        else if (menu().help) menu().help = false;
        else if (menu().cheats) menu().cheats = false;
        else menu().open = false;
    }

    bool menuCapturing() { return menu().capturing; }

    void startAgain(char *argv[])
    {
        std::cout.flush();
        std::cerr.flush();
#if defined(_WIN32)
        (void)argv;
        wchar_t self[32768];
        if (GetModuleFileNameW(nullptr, self, 32768))
        {
            std::wstring command = GetCommandLineW();
            STARTUPINFOW start{};
            start.cb = sizeof(start);
            PROCESS_INFORMATION process{};
            if (CreateProcessW(self, command.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &start, &process))
            {
                CloseHandle(process.hThread);
                CloseHandle(process.hProcess);
                return;
            }
        }
#elif !defined(__ANDROID__) && !defined(__vita__)
        execv("/proc/self/exe", argv);
#else
        (void)argv;
#endif
        std::cerr << "[menu] restart failed" << std::endl;
    }
}
