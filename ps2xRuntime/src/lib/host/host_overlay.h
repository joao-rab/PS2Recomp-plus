#pragma once

#include <cstdint>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

// Short notices and status lines drawn over the game. Any thread may post; the presenters draw.
namespace ps2host
{
    enum class Corner { TopLeft, TopRight, BottomLeft };

    struct OverlayLine
    {
        std::string text; // UTF-8
        Corner corner;
    };

    void setOverlayLanguage(const std::string &code); // empty: the system's
    const char *overlayText(const char *english);
    void notify(const std::string &text);
    void setStatusLine(Corner corner, const std::string &text); // empty removes it
    std::vector<OverlayLine> overlayLines();
    void countPresentedFrame();
    uint32_t takePresentedFrames();

    // Frames a second for a game that scales its own step (60 is the console).
    void setGameFrameRate(unsigned hz);
    unsigned gameFrameRate();

    // Rows for a game's own tab in the menu (GameMenu::draw), looking like the menu's. Texts are English and are
    // translated by the menu. Each returns true when the player changed something.
    void menuSection(const char *title);
    bool menuToggle(const char *label, const char *help, bool &on);
    bool menuChoice(const char *label, const char *help, int &value, std::initializer_list<std::pair<int, const char *>> options);
    bool menuFaceButtons(const char *label, const char *help, int &face); // triangle, circle, cross, square
    bool menuButton(const char *label);

    // What the menu's Help window says about a game's project, and where its source and bug reports are.
    // The text is English and is translated by the menu. Without a call the window shows the runtime's own.
#define PS2X_MENU_ABOUT 1
    void menuAbout(const char *text, const char *repository);
}
