#pragma once

// One table for the keys and buttons the settings file names (SDL scancodes and SDL gamepad button numbers),
// so the menu (Dear ImGui), the raylib window and the SDL window agree on them.
namespace ps2host
{
    struct KeyId
    {
        int scancode;
        int raylib; // raylib's KeyboardKey
        const char *name;
    };

    inline constexpr KeyId kKeys[] = {
        {4, 65, "A"}, {5, 66, "B"}, {6, 67, "C"}, {7, 68, "D"}, {8, 69, "E"}, {9, 70, "F"}, {10, 71, "G"}, {11, 72, "H"},
        {12, 73, "I"}, {13, 74, "J"}, {14, 75, "K"}, {15, 76, "L"}, {16, 77, "M"}, {17, 78, "N"}, {18, 79, "O"}, {19, 80, "P"},
        {20, 81, "Q"}, {21, 82, "R"}, {22, 83, "S"}, {23, 84, "T"}, {24, 85, "U"}, {25, 86, "V"}, {26, 87, "W"}, {27, 88, "X"},
        {28, 89, "Y"}, {29, 90, "Z"}, {30, 49, "1"}, {31, 50, "2"}, {32, 51, "3"}, {33, 52, "4"}, {34, 53, "5"}, {35, 54, "6"},
        {36, 55, "7"}, {37, 56, "8"}, {38, 57, "9"}, {39, 48, "0"}, {40, 257, "Enter"}, {41, 256, "Esc"}, {42, 259, "Backspace"},
        {43, 258, "Tab"}, {44, 32, "Space"}, {45, 45, "-"}, {46, 61, "="}, {47, 91, "["}, {48, 93, "]"}, {49, 92, "\\"},
        {51, 59, ";"}, {52, 39, "'"}, {53, 96, "`"}, {54, 44, ","}, {55, 46, "."}, {56, 47, "/"}, {57, 280, "Caps Lock"},
        {58, 290, "F1"}, {59, 291, "F2"}, {60, 292, "F3"}, {61, 293, "F4"}, {62, 294, "F5"}, {63, 295, "F6"}, {64, 296, "F7"},
        {65, 297, "F8"}, {66, 298, "F9"}, {67, 299, "F10"}, {68, 300, "F11"}, {69, 301, "F12"}, {73, 260, "Insert"},
        {74, 268, "Home"}, {75, 266, "Page Up"}, {76, 261, "Delete"}, {77, 269, "End"}, {78, 267, "Page Down"},
        {79, 262, "Right"}, {80, 263, "Left"}, {81, 264, "Down"}, {82, 265, "Up"}, {84, 331, "Num /"}, {85, 332, "Num *"},
        {86, 333, "Num -"}, {87, 334, "Num +"}, {88, 335, "Num Enter"}, {89, 321, "Num 1"}, {90, 322, "Num 2"},
        {91, 323, "Num 3"}, {92, 324, "Num 4"}, {93, 325, "Num 5"}, {94, 326, "Num 6"}, {95, 327, "Num 7"}, {96, 328, "Num 8"},
        {97, 329, "Num 9"}, {98, 320, "Num 0"}, {99, 330, "Num ."}, {224, 341, "L Ctrl"}, {225, 340, "L Shift"},
        {226, 342, "L Alt"}, {228, 345, "R Ctrl"}, {229, 344, "R Shift"}, {230, 346, "R Alt"}};

    struct PadId
    {
        int button; // SDL_GamepadButton; 24 and 25: the triggers
        int raylib; // raylib's GamepadButton
        const char *name;
    };

    inline constexpr PadId kPads[] = {
        {0, 7, "Cross"}, {1, 6, "Circle"}, {2, 8, "Square"}, {3, 5, "Triangle"}, {4, 13, "Select"}, {5, 14, "Home"},
        {6, 15, "Start"}, {7, 16, "L3"}, {8, 17, "R3"}, {9, 9, "L1"}, {10, 11, "R1"}, {11, 1, "D-pad up"},
        {12, 3, "D-pad down"}, {13, 4, "D-pad left"}, {14, 2, "D-pad right"}, {24, 10, "L2"}, {25, 12, "R2"}};
}
