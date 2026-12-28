#pragma once

#include <string>

class PS2Runtime;

// The pause menu and its pages, drawn with Dear ImGui over the raylib window or in its own SDL window.
namespace ps2host
{
    struct MenuState
    {
        bool open = false, settings = false, help = false;
        bool capturing = false; // a key or button is being asked for
        int tab = 0;
        bool quit = false, restart = false;
        std::string title = "PS2Recomp Plus"; // the game's name
    };
    MenuState &menu();

    void openMenu(bool open);
    void menuBack();           // Esc or the controller's cancel
    bool menuCapturing();      // a key or button is being asked for: shortcuts wait
    void startAgain(char *argv[]); // the Restart button: a new copy, with the same command line
    void loadMenuFonts();      // once for each Dear ImGui context, before its atlas is built
    void drawMenu(PS2Runtime &runtime);
    std::string systemLanguageCode(); // "en", "pt"...
}
