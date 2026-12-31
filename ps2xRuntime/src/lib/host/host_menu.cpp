#include "host_menu.h"
#include "host_overlay.h"

#include "host_keys.h"
#include "menu_font.inc"
#include "ps2_runtime.h"
#include "runtime/savestate.h"
#include "runtime/ps2_cheats.h"
#include "../Kernel/Stubs/MemoryCard.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <vector>

// A release build passes the tag of the repository here.
#ifndef PS2X_VERSION
#define PS2X_VERSION "vX.Y"
#endif
#ifndef PS2X_REPOSITORY
#define PS2X_REPOSITORY "https://github.com/joao-rab/PS2Recomp-plus"
#endif

namespace ps2host
{
    namespace
    {
        const char *const kStrings[][7] = {
#include "menu_i18n.inc"
        };
        const struct { const char *code, *name; } kLanguages[7] = {
            {"en", "English"}, {"pt", "Português (Brasil)"}, {"es", "Español"}, {"fr", "Français"}, {"de", "Deutsch"}, {"it", "Italiano"}, {"ja", "日本語"}};
        int g_language = 0;

        constexpr ImU32 kAccent = IM_COL32(56, 189, 218, 255), kAccentDim = IM_COL32(28, 98, 120, 255), kBackdrop = IM_COL32(13, 19, 29, 252),
                        kCard = IM_COL32(20, 28, 41, 255), kEdge = IM_COL32(34, 48, 67, 255), kLine = IM_COL32(24, 35, 52, 255), kText = IM_COL32(230, 237, 245, 255),
                        kWeak = IM_COL32(140, 156, 176, 255), kDanger = IM_COL32(238, 123, 134, 255), kDangerFill = IM_COL32(42, 24, 32, 255),
                        kButton = IM_COL32(23, 33, 48, 255), kRaised = IM_COL32(30, 43, 61, 255), kWell = IM_COL32(13, 19, 29, 255),
                        kInk = IM_COL32(6, 22, 30, 255), kHover = IM_COL32(38, 56, 78, 255), kOff = IM_COL32(44, 58, 80, 255), kNone = 0;

        float S = 1.0f;
        float g_monitorScale = 1.0f; // everything below is in points at 1.0
        ImFont *g_body = nullptr, *g_medium = nullptr, *g_bold = nullptr, *g_heading = nullptr, *g_small = nullptr;
        const char *g_help = nullptr;
        std::string g_toast;
        double g_toastUntil = 0.0;
        PS2Runtime *g_runtime = nullptr;
        bool g_changed = false;

        // What the next captured key or button is for.
        enum class For { Nothing, Key, Pad, ShortcutKey, ShortcutPad };
        For g_for = For::Nothing;
        int g_forIndex = 0;
        uint32_t g_forHeld = 0;
        bool g_forReady = false; // the press that opened the capture has been let go

        std::string systemLanguage()
        {
            static std::string found;
            static bool asked = false;
            if (!asked)
            {
                asked = true;
                found = ps2host::systemLanguageCode();
            }
            return found;
        }

        void apply() { g_changed = true; }

        void toast(const char *text)
        {
            g_toast = text;
            g_toastUntil = ImGui::GetTime() + 1.8;
        }

        void setLanguage(const std::string &code)
        {
            g_language = 0;
            std::string wanted = code;
            if (wanted.empty())
                wanted = systemLanguage();
            for (int i = 0; i < 7; ++i)
                if (wanted == kLanguages[i].code) g_language = i;
        }

        const char *tr(const char *english)
        {
            if (g_language)
                for (const auto &r : kStrings)
                    if (std::strcmp(r[0], english) == 0) return r[g_language];
            return english;
        }

        // The keys and buttons Dear ImGui sees, as the numbers of the settings file.
        ImGuiKey imguiKey(int scancode)
        {
            if (scancode >= 4 && scancode <= 29) return ImGuiKey(ImGuiKey_A + scancode - 4);
            if (scancode >= 30 && scancode <= 38) return ImGuiKey(ImGuiKey_1 + scancode - 30);
            if (scancode >= 58 && scancode <= 69) return ImGuiKey(ImGuiKey_F1 + scancode - 58);
            if (scancode >= 89 && scancode <= 97) return ImGuiKey(ImGuiKey_Keypad1 + scancode - 89);
            static const std::pair<int, ImGuiKey> other[] = {
                {39, ImGuiKey_0}, {40, ImGuiKey_Enter}, {41, ImGuiKey_Escape}, {42, ImGuiKey_Backspace}, {43, ImGuiKey_Tab},
                {44, ImGuiKey_Space}, {45, ImGuiKey_Minus}, {46, ImGuiKey_Equal}, {47, ImGuiKey_LeftBracket},
                {48, ImGuiKey_RightBracket}, {49, ImGuiKey_Backslash}, {51, ImGuiKey_Semicolon}, {52, ImGuiKey_Apostrophe},
                {53, ImGuiKey_GraveAccent}, {54, ImGuiKey_Comma}, {55, ImGuiKey_Period}, {56, ImGuiKey_Slash},
                {57, ImGuiKey_CapsLock}, {73, ImGuiKey_Insert}, {74, ImGuiKey_Home}, {75, ImGuiKey_PageUp},
                {76, ImGuiKey_Delete}, {77, ImGuiKey_End}, {78, ImGuiKey_PageDown}, {79, ImGuiKey_RightArrow},
                {80, ImGuiKey_LeftArrow}, {81, ImGuiKey_DownArrow}, {82, ImGuiKey_UpArrow}, {84, ImGuiKey_KeypadDivide},
                {85, ImGuiKey_KeypadMultiply}, {86, ImGuiKey_KeypadSubtract}, {87, ImGuiKey_KeypadAdd},
                {88, ImGuiKey_KeypadEnter}, {98, ImGuiKey_Keypad0}, {99, ImGuiKey_KeypadDecimal}, {224, ImGuiKey_LeftCtrl},
                {225, ImGuiKey_LeftShift}, {226, ImGuiKey_LeftAlt}, {228, ImGuiKey_RightCtrl}, {229, ImGuiKey_RightShift},
                {230, ImGuiKey_RightAlt}};
            for (const auto &[code, key] : other)
                if (code == scancode) return key;
            return ImGuiKey_None;
        }

        ImGuiKey imguiPad(int button)
        {
            static const std::pair<int, ImGuiKey> pads[] = {
                {0, ImGuiKey_GamepadFaceDown}, {1, ImGuiKey_GamepadFaceRight}, {2, ImGuiKey_GamepadFaceLeft},
                {3, ImGuiKey_GamepadFaceUp}, {4, ImGuiKey_GamepadBack}, {6, ImGuiKey_GamepadStart}, {7, ImGuiKey_GamepadL3},
                {8, ImGuiKey_GamepadR3}, {9, ImGuiKey_GamepadL1}, {10, ImGuiKey_GamepadR1}, {11, ImGuiKey_GamepadDpadUp},
                {12, ImGuiKey_GamepadDpadDown}, {13, ImGuiKey_GamepadDpadLeft}, {14, ImGuiKey_GamepadDpadRight},
                {24, ImGuiKey_GamepadL2}, {25, ImGuiKey_GamepadR2}};
            for (const auto &[id, key] : pads)
                if (id == button) return key;
            return ImGuiKey_None;
        }

        ImVec4 v4(ImU32 c) { return ImGui::ColorConvertU32ToFloat4(c); }

        struct Font
        {
            explicit Font(ImFont *f) { ImGui::PushFont(f, f->LegacySize * S); }
            ~Font() { ImGui::PopFont(); }
        };

        bool padIn()
        {
            return ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_NavEnableGamepad && ImGui::GetCurrentContext()->NavCursorVisible;
        }

        // Text at the middle of a box, or from its left side.
        bool button(const char *id, const char *text, ImVec2 size, ImU32 fill, ImU32 ink, ImFont *font, float round = 8.0f, bool left = false)
        {
            Font f(font);
            ImGui::PushID(id);
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const ImVec2 t = ImGui::CalcTextSize(text);
            if (size.x <= 0.0f) size.x = t.x + 28.0f * S;
            const bool pressed = ImGui::InvisibleButton("b", size, ImGuiButtonFlags_EnableNav);
            const bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
            ImDrawList *d = ImGui::GetWindowDrawList();
            const ImVec2 end(at.x + size.x, at.y + size.y);
            if (hot && fill != kAccent) d->AddRectFilled(at, end, kHover, round * S);
            else if (fill != kNone) d->AddRectFilled(at, end, fill, round * S);
            if (hot) d->AddRect(at, end, kAccent, round * S, 0, std::max(1.0f, S));
            d->AddText(ImVec2(at.x + (left ? 16.0f * S : (size.x - t.x) * 0.5f), at.y + (size.y - t.y) * 0.5f), ink, text);
            ImGui::PopID();
            return pressed;
        }

        // The rows of a section share one card: it is drawn behind them once its height is known.
        struct Card
        {
            ImDrawListSplitter split;
            bool open = false;
            int rows = 0;
            ImVec2 from, to;
        };
        Card g_card;

        void endCard()
        {
            if (!g_card.open) return;
            ImDrawList *d = ImGui::GetWindowDrawList();
            g_card.split.SetCurrentChannel(d, 0);
            d->AddRectFilled(g_card.from, g_card.to, kCard, 10.0f * S);
            g_card.split.Merge(d);
            g_card.open = false;
            ImGui::PopStyleVar();
            ImGui::Dummy(ImVec2(0, 8.0f * S));
        }

        void beginCard()
        {
            if (g_card.open) return;
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * S, 0.0f));
            ImDrawList *d = ImGui::GetWindowDrawList();
            g_card.split.Split(d, 2);
            g_card.split.SetCurrentChannel(d, 1);
            g_card.open = true;
            g_card.rows = 0;
            g_card.from = ImGui::GetCursorScreenPos();
        }

        void section(const char *name)
        {
            endCard();
            Font f(g_bold);
            ImGui::PushStyleColor(ImGuiCol_Text, kWeak);
            ImGui::TextUnformatted(tr(name));
            ImGui::PopStyleColor();
        }

        // A row of the card: name on the left, the control (drawn by control(right edge, middle)) on the right.
        template <typename Control>
        void row(const char *name, const char *help, Control control)
        {
            beginCard();
            ImGuiWindow *w = ImGui::GetCurrentWindow();
            const ImVec2 at = ImGui::GetCursorScreenPos();
            const float width = ImGui::GetContentRegionAvail().x, height = 46.0f * S;
            const ImRect box(at, ImVec2(at.x + width, at.y + height));
            ImGui::PushID(name);
            ImDrawList *d = ImGui::GetWindowDrawList();
            if (g_card.rows++) d->AddLine(ImVec2(at.x + 14.0f * S, at.y), ImVec2(box.Max.x - 14.0f * S, at.y), kEdge, std::max(1.0f, S));
            {
                Font f(g_body);
                d->AddText(ImVec2(at.x + 14.0f * S, at.y + (height - ImGui::GetTextLineHeight()) * 0.5f), kText, tr(name));
            }
            control(box.Max.x - 14.0f * S, at.y + height * 0.5f);
            ImGuiContext &g = *ImGui::GetCurrentContext();
            bool on = false;
            if (padIn())
            {
                const ImRect nav = ImGui::WindowRectRelToAbs(w, w->NavRectRel[0]);
                on = g.NavWindow == w && g.NavId != 0 && box.Contains(nav.GetCenter());
            }
            else
                on = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem) && box.Contains(ImGui::GetIO().MousePos);
            if (on && help) g_help = tr(help);
            if (on) d->AddRect(ImVec2(at.x + 2.0f * S, at.y + 2.0f * S), ImVec2(box.Max.x - 2.0f * S, box.Max.y - 2.0f * S), kAccentDim, 8.0f * S, 0, std::max(1.0f, S));
            ImGui::PopID();
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy(ImVec2(width, height));
            g_card.to = box.Max;
        }

        template <typename T>
        bool segments(const char *name, const char *help, T &value, std::initializer_list<std::pair<T, const char *>> options)
        {
            bool changed = false;
            row(name, help, [&](float right, float middle)
                {
                    float width = 0.0f;
                    std::vector<float> widths;
                    for (const auto &[v, text] : options)
                    {
                        Font f(g_body);
                        widths.push_back(std::max(36.0f * S, ImGui::CalcTextSize(tr(text)).x + 22.0f * S));
                        width += widths.back() + 8.0f * S;
                    }
                    width -= 8.0f * S * static_cast<float>(widths.size());
                    float x = right - 3.0f * S - width;
                    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(x - 3.0f * S, middle - 17.0f * S), ImVec2(right, middle + 17.0f * S), kWell, 8.0f * S);
                    int i = 0;
                    for (const auto &[v, text] : options)
                    {
                        ImGui::SetCursorScreenPos(ImVec2(x, middle - 14.0f * S));
                        const bool picked = value == v;
                        char id[8];
                        std::snprintf(id, sizeof(id), "%d", i);
                        if (button(id, tr(text), ImVec2(widths[i], 28.0f * S), picked ? kAccent : kNone, picked ? kInk : kText, picked ? g_bold : g_body, 6.0f) && !picked)
                        {
                            value = v;
                            changed = true;
                        }
                        x += widths[i++];
                    }
                });
            return changed;
        }

        bool toggle(const char *name, const char *help, bool &on)
        {
            bool changed = false;
            row(name, help, [&](float right, float middle)
                {
                    const ImVec2 size(38.0f * S, 22.0f * S), at(right - size.x, middle - size.y * 0.5f);
                    ImGui::SetCursorScreenPos(at);
                    if (ImGui::InvisibleButton("t", size, ImGuiButtonFlags_EnableNav))
                    {
                        on = !on;
                        changed = true;
                    }
                    ImDrawList *d = ImGui::GetWindowDrawList();
                    d->AddRectFilled(at, ImVec2(right, at.y + size.y), on ? kAccent : kOff, 11.0f * S);
                    d->AddCircleFilled(ImVec2(on ? right - 11.0f * S : at.x + 11.0f * S, middle), 8.0f * S, IM_COL32_WHITE);
                });
            return changed;
        }

        bool slider(const char *name, const char *help, int &value, int low, int high, int step, const char *format)
        {
            bool changed = false;
            row(name, help, [&](float right, float middle)
                {
                    const float width = 190.0f * S;
                    ImGui::SetCursorScreenPos(ImVec2(right - width, middle - ImGui::GetFrameHeight() * 0.5f));
                    ImGui::SetNextItemWidth(width);
                    int steps = value / step;
                    char shown[32];
                    std::snprintf(shown, sizeof(shown), format, steps * step);
                    // the text is the format with the number already in it: % has to survive a second pass
                    std::string text;
                    for (const char *c = shown; *c; ++c) { text += *c; if (*c == '%') text += '%'; }
                    if (ImGui::SliderInt("##s", &steps, low / step, high / step, text.c_str(), ImGuiSliderFlags_AlwaysClamp))
                    {
                        value = std::clamp(steps * step, low, high);
                        changed = true;
                    }
                });
            return changed;
        }

        template <typename Items>
        void combo(const char *name, const char *help, const char *shown, float width, Items items)
        {
            row(name, help, [&](float right, float middle)
                {
                    ImGui::SetCursorScreenPos(ImVec2(right - width * S, middle - ImGui::GetFrameHeight() * 0.5f));
                    ImGui::SetNextItemWidth(width * S);
                    if (ImGui::BeginCombo("##c", shown, ImGuiComboFlags_HeightLarge))
                    {
                        items();
                        ImGui::EndCombo();
                    }
                });
        }

        std::string keyName(int scancode)
        {
            if (scancode <= 0) return tr("unbound");
            for (const KeyId &k : kKeys)
                if (k.scancode == scancode) return k.name;
            return "#" + std::to_string(scancode);
        }

        std::string padName(int button)
        {
            if (button < 0) return tr("unbound");
            for (const PadId &p : kPads)
                if (p.button == button) return tr(p.name);
            return "#" + std::to_string(button);
        }

        std::string comboName(uint32_t mask)
        {
            if (!mask) return tr("unbound");
            std::string out;
            for (const PadId &p : kPads)
                if (mask & (1u << p.button))
                    out += (out.empty() ? "" : " + ") + std::string(tr(p.name));
            return out;
        }

        const char *const kActionText[Actions] = {"Menu", "Toggle fast forward", "Fullscreen", "Next resolution", "Show frame rate", "Toggle mute", "Toggle texture pack", "Toggle texture dump", "Save state", "Next slot", "Load state"};

        void paragraph(const char *text)
        {
            endCard();
            Font f(g_small);
            ImGui::PushStyleColor(ImGuiCol_Text, kWeak);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextUnformatted(tr(text));
            ImGui::PopTextWrapPos();
            ImGui::PopStyleColor();
        }

        void displayTab()
        {
            Settings &s = g_runtime->hostSettings();
            section("Language");
            const std::string system = systemLanguage();
            std::string own = tr("System's ({language})");
            for (const auto &l : kLanguages)
                if (const size_t at = own.find("{language}"); at != std::string::npos && system == l.code)
                    own.replace(at, 10, l.name);
            if (const size_t at = own.find("{language}"); at != std::string::npos) own.replace(at, 10, "English");
            const char *shown = own.c_str();
            for (const auto &l : kLanguages)
                if (s.language == l.code) shown = l.name;
            combo("Menu language", "The language of these menus, which changes at once. The game's own text does not change.", shown, 250.0f, [&]
                  {
                      if (ImGui::Selectable(own.c_str(), s.language.empty())) { s.language.clear(); apply(); }
                      for (const auto &l : kLanguages)
                          if (ImGui::Selectable(l.name, s.language == l.code)) { s.language = l.code; apply(); }
                  });

            section("Display");
            if (const auto &game = g_runtime->gameMenu(); game.display)
                game.display();
            if (segments<Sync>("VSync", "Classic and No queue show each picture in step with the monitor, without tearing. Classic lines pictures up and can stutter; No queue shows the newest one (where the graphics card can, else it is like Classic). Off doesn't wait and can tear. It changes at once.",
                               s.present.sync, {{Sync::Off, "Off"}, {Sync::Fifo, "Classic"}, {Sync::Mailbox, "No queue"}}))
                apply();
            if (g_gameAdaptsShape.load())
            {
                Aspect shown = s.present.aspect == Aspect::Source ? Aspect::Tv : s.present.aspect;
                if (segments<Aspect>("Picture shape", "The game's camera follows the shape chosen, showing more to the sides instead of stretching. Fill follows the window. Menus and the HUD are stretched.",
                                     shown, {{Aspect::Tv, "4:3"}, {Aspect::Wide, "16:9"}, {Aspect::Ultra, "21:9"}, {Aspect::Super, "32:9"}, {Aspect::Fill, "Fill"}}))
                {
                    s.present.aspect = shown;
                    apply();
                }
            }
            else if (segments<Aspect>("Picture shape", "Source keeps the shape of the game's picture. The others force one, stretching it. Fill uses the whole window.",
                                      s.present.aspect, {{Aspect::Source, "Source"}, {Aspect::Tv, "4:3"}, {Aspect::Wide, "16:9"}, {Aspect::Ultra, "21:9"}, {Aspect::Super, "32:9"}, {Aspect::Fill, "Fill"}}))
                apply();
            if (segments<bool>("Filter", "How the picture looks scaled up to the window: smooth, or with plain square pixels.", s.present.sharp, {{false, "Smooth"}, {true, "Pixels"}}))
                apply();
            if (toggle("Show frame rate", "Shows the frames drawn each second over the game.", s.showFps))
                apply();

            section("Window");
            if (toggle("Fullscreen", "Uses the whole screen, without changing the monitor's resolution.", s.fullscreen))
                apply();
            static const int sizes[][2] = {{640, 480}, {960, 720}, {1200, 900}, {1280, 960}, {1440, 1080}, {1920, 1440}, {1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}};
            char size[32];
            std::snprintf(size, sizeof(size), "%d × %d", s.width, s.height);
            combo("Window size", "The size of the window. You can also drag its border. The fullscreen shortcut switches to the whole screen.", s.width ? size : tr("Default"), 200.0f, [&]
                  {
                      for (const auto &z : sizes)
                      {
                          char text[32];
                          std::snprintf(text, sizeof(text), "%d × %d", z[0], z[1]);
                          if (ImGui::Selectable(text, s.width == z[0] && s.height == z[1]))
                          {
                              s.width = z[0];
                              s.height = z[1];
                              s.fullscreen = false;
                              apply();
                          }
                      }
                  });
            if (toggle("Remember window position", "Opens the window where it was when the game last closed, instead of where the system puts it.", s.rememberPosition))
                apply();
        }

        void graphicsTab()
        {
            Settings &s = g_runtime->hostSettings();
            section("Rendering");
            if (segments<int>("Internal resolution", "How many times the PS2's resolution the game is drawn at. Higher is sharper and costs the graphics card more. With Vulkan.",
                              s.scale, {{1, "1×"}, {2, "2×"}, {4, "4×"}}))
                apply();
            if (segments<int>("Texture filter", "Original is what the game asks for: text and menus show their square pixels. Bilinear smooths every texture, like PCSX2's forced bilinear. Bicubic smooths more and costs a little more. It changes at once, with Vulkan.",
                              s.textureFilter, {{0, "Original"}, {1, "Bilinear"}, {2, "Bicubic"}}))
                apply();
            if (segments<AntiAliasing>("Antialiasing", "Smooths the jagged edges of the finished picture. FXAA is light and softens the text a little. SMAA keeps it sharper. It adds to what a higher resolution already does. With Vulkan.",
                                       s.present.antiAliasing, {{AntiAliasing::Off, "Off"}, {AntiAliasing::Fxaa, "FXAA"}, {AntiAliasing::Smaa, "SMAA"}}))
                apply();
            if (toggle("FSR 1", "Sharpens the picture with AMD FidelityFX Super Resolution 1. When the window is larger than the picture, such as 4K, FSR also enlarges it. With Vulkan.", s.present.fsr))
                apply();
            if (s.present.fsr && slider("FSR 1 sharpness", "How strong the sharpening of FSR 1 is.", s.present.fsrSharpness, 0, 100, 5, "%d%%"))
                apply();
            section("Textures");
            if (toggle("Texture pack", "Uses the PNG files in the game's replacements folder, inside textures, named as PCSX2 names them. With Vulkan.", s.textureReplace))
                apply();
            if (toggle("Dump textures", "Saves the game's own textures to the dumps folder as they appear. With Vulkan.", s.textureDump))
                apply();
        }

        void systemTab()
        {
            Settings &s = g_runtime->hostSettings();
            section("System");
            if (slider("Game speed", "How fast the game runs. 100% is the console's speed.", s.speed, 100, 800, 25, "%d%%")) apply();
            if (slider("Fast forward speed", "How fast fast forward goes, against normal speed. What your PC can't reach, it doesn't.", s.fastSpeed, 100, 800, 25, "%d%%"))
                apply();
            if (toggle("Multithreaded VU1 (MTVU)", "Runs the console's graphics processor (VU1) on another processor core, which can raise the frame rate in heavy scenes. Uses a little more processor, and may not help on PCs with few cores. It changes at once.", s.vuThread))
                apply();
            if (toggle("Pause in the background", "Pauses the game while another window is in use.", s.pauseUnfocused))
                apply();
            if (toggle("Save state backup", "Saving over a slot keeps the state that was there, as a .state.backup file.", s.stateBackup))
                apply();
            endCard();
            if (button("backup", tr("Load backup"), ImVec2(0, 32.0f * S), kRaised, kText, g_body))
            {
                g_runtime->saveStates().load(g_runtime->activeStateSlot(), true);
                openMenu(false);
            }
            paragraph(g_runtime->saveStateStatus().c_str());
            section("Memory cards");
            for (int i = 0; i < 2; ++i)
            {
                static ps2_stubs::MemoryCardStatus status[2];
                static double read[2] = {-1.0, -1.0};
                if (read[i] < 0.0 || ImGui::GetTime() - read[i] > 0.5)
                {
                    status[i] = ps2_stubs::memoryCardStatus(i);
                    read[i] = ImGui::GetTime();
                }
                std::string shown = s.memoryCards[i];
                if (!s.memoryCards[i].empty())
                    shown += "  ·  " + (!status[i].present ? std::string(tr("not usable")) : !status[i].formatted ? std::string(tr("not formatted"))
                                        : std::to_string(status[i].freeKb) + " KB " + tr("free"));
                const auto choose = [&](const std::string &name)
                {
                    // One card can't be in both slots: the other one takes what was here.
                    if (!name.empty() && s.memoryCards[1 - i] == name) s.memoryCards[1 - i] = s.memoryCards[i];
                    s.memoryCards[i] = name;
                    read[0] = read[1] = -1.0;
                    apply();
                };
                combo(i ? "Slot 2" : "Slot 1", "The cards are PCSX2's own .ps2 files, in the memcards folder: copy one there and it shows up here. Before the first save of each session a copy goes to memcards/backups. Don't leave the same file open in PCSX2.", shown.c_str(), 365.0f, [&]
                      {
                          for (const std::string &name : ps2_stubs::memoryCardFiles())
                              if (ImGui::Selectable(name.c_str(), name == s.memoryCards[i])) choose(name);
                          if (ImGui::Selectable(tr("New card (8 MB)")))
                          {
                              const std::string name = ps2_stubs::newMemoryCard();
                              if (name.empty()) toast(tr("The card could not be made"));
                              else choose(name);
                          }
                      });
            }
            paragraph("The settings are kept in settings.toml.");
        }

        void soundTab()
        {
            Settings &s = g_runtime->hostSettings();
            section("Sound");
            if (slider("Volume", "How loud the game is.", s.volume, 0, 100, 5, "%d%%")) apply();
            if (toggle("Mute", "No sound at all.", s.mute)) apply();
        }

        void bindButton(const std::string &text, float width, For kind, int index)
        {
            const bool waiting = g_for == kind && g_forIndex == index;
            char id[16];
            std::snprintf(id, sizeof(id), "%d-%d", int(kind), index);
            const char *label = !waiting ? text.c_str() : tr(kind == For::Key || kind == For::ShortcutKey ? "press a key…" : kind == For::Pad ? "press a button…" : "press 1 or 2 buttons…");
            if (button(id, label, ImVec2(width, 30.0f * S), waiting ? kAccentDim : kRaised, kText, g_body))
            {
                g_for = kind;
                g_forIndex = index;
                g_forHeld = 0;
                g_forReady = false;
                menu().capturing = true;
            }
        }

        // The press that was asked for. Esc, or a click elsewhere, gives up.
        void capture()
        {
            if (!menu().capturing) g_for = For::Nothing; // Esc or a closed menu
            if (g_for == For::Nothing) return;
            Settings &s = g_runtime->hostSettings();
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || !menu().settings) { g_for = For::Nothing; return; }
            if (g_for == For::Key || g_for == For::ShortcutKey)
            {
                for (const KeyId &k : kKeys)
                {
                    const ImGuiKey key = imguiKey(k.scancode);
                    if (key == ImGuiKey_None || !ImGui::IsKeyPressed(key, false)) continue;
                    if (g_for == For::Key) s.input.keys[g_forIndex] = k.scancode;
                    else
                    {
                        for (Shortcut &other : s.shortcuts)
                            if (other.key == k.scancode) other.key = 0;
                        s.shortcuts[g_forIndex].key = k.scancode;
                    }
                    g_for = For::Nothing;
                    apply();
                    return;
                }
            }
            else
            {
                uint32_t held = 0;
                for (const PadId &p : kPads)
                {
                    const ImGuiKey key = imguiPad(p.button);
                    if (key == ImGuiKey_None) continue;
                    if (g_for == For::Pad && ImGui::IsKeyPressed(key, false))
                    {
                        s.input.buttons[g_forIndex] = p.button;
                        g_for = For::Nothing;
                        apply();
                        return;
                    }
                    if (ImGui::IsKeyDown(key)) held |= 1u << p.button;
                }
                if (g_for == For::Pad) return;
                // A cell chosen with the controller is still held here: that press is not part of the shortcut.
                if (!g_forReady)
                {
                    g_forReady = held == 0;
                    return;
                }
                // A combination is taken when it is let go: the first two buttons of it.
                if (held)
                {
                    if (!g_forHeld || (held & g_forHeld) == g_forHeld) g_forHeld = held;
                    return;
                }
                if (g_forHeld)
                {
                    uint32_t two = 0;
                    int count = 0;
                    for (const PadId &p : kPads)
                        if ((g_forHeld & (1u << p.button)) && count < 2) { two |= 1u << p.button; ++count; }
                    for (Shortcut &other : s.shortcuts)
                        if (other.pad == two) other.pad = 0;
                    s.shortcuts[g_forIndex].pad = two;
                    g_for = For::Nothing;
                    apply();
                }
            }
        }

        void controlsTab()
        {
            // In the order of the PS2 pad's own bits, which is the order of the settings file.
            static const char *const names[16] = {"Select", "L3", "R3", "Start", "D-pad up", "D-pad right", "D-pad down", "D-pad left",
                                                  "L2", "R2", "L1", "R1", "Triangle", "Circle", "Cross", "Square"};
            static const int order[16] = {4, 6, 7, 5, 14, 13, 15, 12, 10, 11, 8, 9, 1, 2, 3, 0};
            Settings &s = g_runtime->hostSettings();
            // The game profile's own buttons come first, above the pad's.
            if (const auto &game = g_runtime->gameMenu(); game.controls)
            {
                game.controls();
                endCard();
            }
            section("Controller");
            if (slider("Stick dead zone", "How far the sticks move before the game notices. Raise it if the character walks by itself.", s.input.deadzone, 0, 30000, 1000, "%d")) apply();
            if (toggle("Swap confirm and cancel", "Which button confirms in these menus. Off: the bottom button (Cross) confirms and the right one (Circle) cancels. The game's buttons don't change.", s.swapConfirm)) apply();
            endCard();
            section("Controls");
            const float cell = (ImGui::GetContentRegionAvail().x - 150.0f * S) * 0.5f - 8.0f * S;
            const float left = ImGui::GetCursorPosX();
            ImGui::PushStyleColor(ImGuiCol_Text, kWeak);
            ImGui::SetCursorPosX(left + 150.0f * S);
            ImGui::TextUnformatted(tr("Keyboard"));
            ImGui::SameLine(left + 158.0f * S + cell);
            ImGui::TextUnformatted(tr("Controller"));
            ImGui::PopStyleColor();
            for (int row = 0; row < 16; ++row)
            {
                const int i = order[row];
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(tr(names[i]));
                ImGui::SameLine(left + 150.0f * S);
                bindButton(keyName(s.input.keys[i]), cell, For::Key, i);
                ImGui::SameLine(left + 158.0f * S + cell);
                bindButton(padName(s.input.buttons[i]), cell, For::Pad, i);
            }
            if (button("dk", tr("Default keys"), ImVec2(0, 32.0f * S), kRaised, kText, g_body)) { s.input.keys = Input{}.keys; apply(); }
            ImGui::SameLine();
            if (button("dp", tr("Default controller"), ImVec2(0, 32.0f * S), kRaised, kText, g_body)) { s.input.buttons = Input{}.buttons; apply(); }
            paragraph("Click a key or button, then press the one to use for it. Esc cancels. W, A, S and D move the left stick.");
        }

        void shortcutsTab()
        {
            Settings &s = g_runtime->hostSettings();
            section("Shortcuts");
            const float left = ImGui::GetCursorPosX(), name = 160.0f * S, x = 28.0f * S;
            const float cell = (ImGui::GetContentRegionAvail().x - name) * 0.5f - x - 12.0f * S;
            ImGui::PushStyleColor(ImGuiCol_Text, kWeak);
            ImGui::SetCursorPosX(left + name);
            ImGui::TextUnformatted(tr("Keyboard"));
            ImGui::SameLine(left + name + cell + x + 12.0f * S);
            ImGui::TextUnformatted(tr("Controller"));
            ImGui::PopStyleColor();
            for (int i = 0; i < Actions; ++i)
            {
                ImGui::PushID(i);
                ImGui::AlignTextToFramePadding();
                ImGui::PushTextWrapPos(left + name - 6.0f * S);
                ImGui::TextUnformatted(tr(kActionText[i]));
                ImGui::PopTextWrapPos();
                ImGui::SameLine(left + name);
                bindButton(keyName(s.shortcuts[i].key), cell, For::ShortcutKey, i);
                ImGui::SameLine(0, 4.0f * S);
                if (button("xk", "×", ImVec2(x, 30.0f * S), kRaised, kText, g_body)) { s.shortcuts[i].key = 0; apply(); }
                ImGui::SameLine(left + name + cell + x + 12.0f * S);
                bindButton(comboName(s.shortcuts[i].pad), cell, For::ShortcutPad, i);
                ImGui::SameLine(0, 4.0f * S);
                if (button("xp", "×", ImVec2(x, 30.0f * S), kRaised, kText, g_body)) { s.shortcuts[i].pad = 0; apply(); }
                ImGui::PopID();
            }
            if (button("ds", tr("Default shortcuts"), ImVec2(0, 32.0f * S), kRaised, kText, g_body)) { s.shortcuts = Settings{}.shortcuts; apply(); }
            paragraph("For a controller combination, hold the buttons together, then let go: it takes the first two. A key or combination another shortcut had moves to this one.");
        }

        void settingsWindow()
        {
            // The game profile's own tab, when it has one, goes after System.
            std::vector<const char *> names{"Display", "Graphics", "System", "Sound", "Controls", "Shortcuts"};
            std::vector<const char *> about{
                "The window, how the picture reaches the monitor, and the menus' language.", "What draws the game, and at what resolution.",
                "The console the game runs on: its speed, save states and memory cards.", "The game's sound.", "The keys and buttons for each of the PS2 controller's buttons.",
                "The program's own shortcuts. On a controller, one button or two held together. Esc always opens the menu."};
            const auto &game = g_runtime->gameMenu();
            if (game.draw)
            {
                names.insert(names.begin() + 3, game.title.c_str());
                about.insert(about.begin() + 3, "Options of this game.");
            }
            const int count = static_cast<int>(names.size());
            menu().tab = std::clamp(menu().tab, 0, count - 1);
            const ImVec2 screen = ImGui::GetIO().DisplaySize;
            const ImVec2 size(std::min(screen.x - 16.0f * S, 800.0f * S), std::min(screen.y - 16.0f * S, 640.0f * S));
            ImGui::SetNextWindowPos(ImVec2(screen.x * 0.5f, screen.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(size);
            ImGui::Begin("settings", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
            const float pad = ImGui::GetStyle().WindowPadding.x, inner = size.x - 2.0f * pad;
            {
                Font f(g_heading);
                ImGui::TextUnformatted(tr("Settings"));
            }
            {
                Font f(g_small);
                const char *text = menu().title.c_str();
                ImGui::SameLine(size.x - ImGui::CalcTextSize(text).x - pad);
                ImGui::TextColored(v4(kWeak), "%s", text);
            }
            ImGui::Dummy(ImVec2(0, 4.0f * S));
            static int s_focus = -1;
            // the controller's L1 and R1 go round the tabs
            if (g_for == For::Nothing && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup))
            {
                const int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) - ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false);
                if (step) { menu().tab = (menu().tab + step + count) % count; s_focus = menu().tab; }
            }
            {
                float widths[8], total = 0.0f;
                {
                    Font f(g_medium);
                    for (int i = 0; i < count; ++i) total += widths[i] = ImGui::CalcTextSize(tr(names[i])).x + 8.0f * S;
                }
                const float gap = std::max(2.0f * S, (inner - total) / float(count - 1));
                const ImVec2 start = ImGui::GetCursorScreenPos();
                const float bottom = start.y + 34.0f * S;
                ImGui::GetWindowDrawList()->AddLine(ImVec2(start.x, bottom), ImVec2(start.x + inner, bottom), kEdge, std::max(1.0f, S));
                for (int i = 0; i < count; ++i)
                {
                    if (i) ImGui::SameLine(0, gap);
                    const bool chosen = i == menu().tab;
                    if (s_focus == i) { ImGui::SetKeyboardFocusHere(); s_focus = -1; }
                    const ImVec2 at = ImGui::GetCursorScreenPos();
                    if (button(names[i], tr(names[i]), ImVec2(widths[i], 34.0f * S), kNone, chosen ? kAccent : kWeak, g_medium, 6.0f))
                        menu().tab = i;
                    if (chosen) ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(at.x, bottom - 2.0f * S), ImVec2(at.x + widths[i], bottom), kAccent);
                }
                ImGui::Dummy(ImVec2(0, 4.0f * S));
            }
            const float footer = 48.0f * S, pane = size.x >= 640.0f * S ? 200.0f * S : 0.0f;
            const float body = ImGui::GetContentRegionAvail().y - footer;
            const float width = ImGui::GetContentRegionAvail().x;
            g_help = nullptr;
            ImGui::PushID(menu().tab);
            ImGui::BeginChild("page", ImVec2(width - (pane > 0.0f ? pane + 20.0f * S : 0.0f), body), ImGuiChildFlags_NavFlattened);
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, false);
            // room for the scroll bar
            ImGui::BeginGroup();
            {
                const std::string page = names[menu().tab];
                if (page == "Display") displayTab();
                else if (page == "Graphics") graphicsTab();
                else if (page == "System") systemTab();
                else if (page == "Sound") soundTab();
                else if (page == "Controls") controlsTab();
                else if (page == "Shortcuts") shortcutsTab();
                else game.draw();
            }
            endCard();
            ImGui::EndGroup();
            ImGui::PopItemFlag();
            ImGui::EndChild();
            ImGui::PopID();
            const char *help = g_help ? g_help : tr(about[menu().tab]);
            if (pane > 0.0f)
            {
                ImGui::SameLine(0, 20.0f * S);
                const ImVec2 line = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddLine(line, ImVec2(line.x, line.y + body), kEdge, std::max(1.0f, S));
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18.0f * S, 0.0f));
                ImGui::BeginChild("help", ImVec2(pane, body), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoNav);
                {
                    Font f(g_small);
                    ImGui::PushStyleColor(ImGuiCol_Text, kWeak);
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextUnformatted(help);
                    ImGui::PopTextWrapPos();
                    ImGui::PopStyleColor();
                }
                ImGui::EndChild();
                ImGui::PopStyleVar();
            }
            const ImVec2 pads = ImGui::GetStyle().WindowPadding;
            {
                Font f(g_small);
                ImGui::SetCursorPos(ImVec2(pads.x, size.y - pads.y - 18.0f * S - ImGui::GetTextLineHeight() * 0.5f));
                ImGui::TextColored(v4(kWeak), "%s", tr("L1 / R1 switch tabs · Esc closes"));
            }
            ImGui::SetCursorPos(ImVec2(size.x - 104.0f * S - pads.x, size.y - 36.0f * S - pads.y));
            if (button("done", tr("Done"), ImVec2(104.0f * S, 36.0f * S), kAccent, kInk, g_bold))
                menu().settings = false;
            ImGui::End();
        }

        void cheatsWindow()
        {
            const ImVec2 screen = ImGui::GetIO().DisplaySize;
            const ImVec2 size(std::min(screen.x - 16.0f * S, 640.0f * S), std::min(screen.y - 16.0f * S, 640.0f * S));
            ImGui::SetNextWindowPos(ImVec2(screen.x * 0.5f, screen.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(size);
            ImGui::Begin("cheats", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
            {
                Font f(g_heading);
                ImGui::TextUnformatted(tr("Cheats"));
            }
            ImGui::Dummy(ImVec2(0, 4.0f * S));
            const float footer = 48.0f * S;
            ImGui::BeginChild("list", ImVec2(0, ImGui::GetContentRegionAvail().y - footer), ImGuiChildFlags_NavFlattened);
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, false);
            ImGui::BeginGroup();
            const std::vector<ps2cheats::Entry> cheats = ps2cheats::list();
            if (cheats.empty())
            {
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(tr("No cheats found. Put .pnach files in the cheats folder, beside the game."));
                ImGui::PopTextWrapPos();
            }
            for (size_t i = 0; i < cheats.size(); ++i)
            {
                // names come from the files: numbered, so that two alike stay apart
                ImGui::PushID(static_cast<int>(i));
                bool on = cheats[i].on;
                if (toggle(cheats[i].name.c_str(), nullptr, on))
                    ps2cheats::set(i, on);
                if (cheats[i].unsupported)
                {
                    Font f(g_small);
                    ImGui::TextColored(v4(kWeak), "%s", tr("Not supported: it changes code that cannot be interpreted."));
                }
                ImGui::PopID();
            }
            endCard();
            ImGui::EndGroup();
            ImGui::PopItemFlag();
            ImGui::EndChild();
            const ImVec2 pads = ImGui::GetStyle().WindowPadding;
            ImGui::SetCursorPos(ImVec2(size.x - 130.0f * S - pads.x, size.y - 38.0f * S - pads.y));
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            if (button("back", tr("Back"), ImVec2(130.0f * S, 38.0f * S), kAccent, kInk, g_bold)) menu().cheats = false;
            ImGui::End();
        }

        const char *g_about = "A short text about the project goes here.";
        const char *g_repository = PS2X_REPOSITORY;

        void helpWindow()
        {
            const ImVec2 screen = ImGui::GetIO().DisplaySize;
            const ImVec2 size(std::min(screen.x - 16.0f * S, 800.0f * S), std::min(screen.y - 16.0f * S, 640.0f * S));
            ImGui::SetNextWindowPos(ImVec2(screen.x * 0.5f, screen.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(size);
            ImGui::Begin("about", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
            {
                Font f(g_heading);
                ImGui::TextUnformatted(tr("Help"));
            }
            ImGui::Dummy(ImVec2(0, 10.0f * S));
            section("About the project");
            {
                Font f(g_body);
                ImGui::PushStyleColor(ImGuiCol_Text, kWeak);
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(tr(g_about));
                ImGui::PopTextWrapPos();
                ImGui::PopStyleColor();
            }
            ImGui::Dummy(ImVec2(0, 10.0f * S));
            section("Source code");
            {
                Font f(g_body);
                const ImVec2 at = ImGui::GetCursorScreenPos();
                const float width = ImGui::GetContentRegionAvail().x;
                ImDrawList *d = ImGui::GetWindowDrawList();
                d->AddRectFilled(at, ImVec2(at.x + width, at.y + 44.0f * S), kCard, 10.0f * S);
                d->AddRect(at, ImVec2(at.x + width, at.y + 44.0f * S), kEdge, 10.0f * S);
                d->AddText(ImVec2(at.x + 16.0f * S, at.y + (44.0f * S - ImGui::GetTextLineHeight()) * 0.5f), kAccent, g_repository);
            }
            const ImVec2 pads = ImGui::GetStyle().WindowPadding;
            ImGui::SetCursorPos(ImVec2(size.x - 130.0f * S - pads.x, size.y - 38.0f * S - pads.y));
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            if (button("back", tr("Back"), ImVec2(130.0f * S, 38.0f * S), kAccent, kInk, g_bold)) menu().help = false;
            ImGui::End();
        }

        // The slot picker of the pause menu, with the slot's date and its two buttons.
        void saveCard(float width)
        {
            static SaveStateManager::SlotInfo slot;
            static int shown = -1;
            const int active = int(g_runtime->activeStateSlot());
            static double read = 0.0;
            if (ImGui::IsWindowAppearing() || shown != active || ImGui::GetTime() - read > 0.5)
            {
                shown = active;
                read = ImGui::GetTime();
                slot = g_runtime->saveStates().slot(unsigned(shown));
            }
            const float pad = 12.0f * S, height = 122.0f * S;
            const ImVec2 at = ImGui::GetCursorScreenPos();
            ImDrawList *d = ImGui::GetWindowDrawList();
            d->AddRectFilled(at, ImVec2(at.x + width, at.y + height), kCard, 10.0f * S);
            d->AddRect(at, ImVec2(at.x + width, at.y + height), kEdge, 10.0f * S);
            const auto arrow = [&](const char *id, float x, int step)
            {
                ImGui::SetCursorScreenPos(ImVec2(x, at.y + pad));
                if (button(id, "", ImVec2(32.0f * S, 30.0f * S), kWell, kText, g_body, 7.0f))
                    g_runtime->selectStateSlot(unsigned(active + step + int(SaveStateManager::Slots)) % SaveStateManager::Slots);
                // Drawn: the font's arrows differ in size.
                const ImVec2 c(x + 16.0f * S, at.y + pad + 15.0f * S);
                const float r = 5.0f * S, to = static_cast<float>(step);
                d->AddTriangleFilled(ImVec2(c.x + r * to, c.y), ImVec2(c.x - r * to, c.y + r), ImVec2(c.x - r * to, c.y - r), kAccent);
            };
            {
                Font f(g_medium);
                d->AddText(ImVec2(at.x + pad + 4.0f * S, at.y + pad + 15.0f * S - ImGui::GetTextLineHeight() * 0.5f), kText, tr("Save state"));
                char name[24];
                std::snprintf(name, sizeof(name), "Slot %d", active + 1);
                const float right = at.x + width - pad;
                const ImVec2 t = ImGui::CalcTextSize(name);
                arrow("prev", right - 140.0f * S, -1);
                arrow("next", right - 32.0f * S, 1);
                d->AddText(ImVec2(right - 70.0f * S - t.x * 0.5f, at.y + pad + 15.0f * S - t.y * 0.5f), kText, name);
            }
            {
                Font f(g_small);
                std::string text = tr("Empty");
                if (slot.occupied && !slot.compatible) text = tr("From another version");
                else if (slot.occupied)
                {
                    char when[40] = "";
                    if (const std::tm *t = std::localtime(&slot.timestamp)) std::strftime(when, sizeof(when), "%d/%m/%Y %H:%M", t);
                    text = tr("Saved on {date}");
                    if (const size_t p = text.find("{date}"); p != std::string::npos) text.replace(p, 6, when);
                }
                d->AddText(ImVec2(at.x + pad + 4.0f * S, at.y + pad + 38.0f * S), kWeak, text.c_str());
            }
            const float half = (width - 2.0f * pad - 8.0f * S) * 0.5f;
            const float y = at.y + height - pad - 36.0f * S;
            ImGui::SetCursorScreenPos(ImVec2(at.x + pad, y));
            const bool saving = button("save", tr("Save"), ImVec2(half, 36.0f * S), kRaised, kText, g_medium);
            ImGui::SetCursorScreenPos(ImVec2(at.x + pad + half + 8.0f * S, y));
            const bool can = slot.occupied && slot.compatible;
            const bool loading = button("load", tr("Load"), ImVec2(half, 36.0f * S), kRaised, can ? kText : kWeak, g_medium) && can;
            ImGui::SetCursorScreenPos(at);
            ImGui::Dummy(ImVec2(width, height));
            if (!saving && !loading) return;
            // The game does it, so it has to be running.
            if (saving) g_runtime->saveStates().save(unsigned(active));
            else g_runtime->saveStates().load(unsigned(active));
            menu().open = false;
        }

        void pauseWindow()
        {
            const ImVec2 screen = ImGui::GetIO().DisplaySize;
            // the same size as the settings window
            const float width = std::min(screen.x - 16.0f * S, 800.0f * S), height = std::min(screen.y - 16.0f * S, 640.0f * S);
            const bool two = width >= 640.0f * S;
            ImGui::SetNextWindowPos(ImVec2(screen.x * 0.5f, screen.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowSize(ImVec2(width, height));
            ImGui::Begin("menu", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
            const float pad = ImGui::GetStyle().WindowPadding.x;
            {
                float base;
                {
                    Font f(g_heading);
                    base = ImGui::GetCursorPosY() + ImGui::GetTextLineHeight();
                    ImGui::TextUnformatted(menu().title.c_str());
                }
                Font f(g_small);
                ImGui::SameLine(0, 10.0f * S);
                ImGui::SetCursorPosY(base - ImGui::GetTextLineHeight() - 2.0f * S);
                ImGui::TextColored(v4(kAccent), "%s", PS2X_VERSION);
                const char *text = tr("Paused");
                ImGui::SameLine(width - ImGui::CalcTextSize(text).x - pad);
                ImGui::TextColored(v4(kWeak), "%s", text);
            }
            ImGui::Dummy(ImVec2(0, 8.0f * S));
            const float column = two ? 340.0f * S : ImGui::GetContentRegionAvail().x;
            const float bottom = ImGui::GetWindowPos().y + height - ImGui::GetStyle().WindowPadding.y;
            const ImVec2 top = ImGui::GetCursorScreenPos();
            // One column that scrolls when the window is too short for it.
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::BeginChild("buttons", ImVec2(column, bottom - top.y), ImGuiChildFlags_NavFlattened);
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * S, 6.0f * S));
            const float wideness = ImGui::GetContentRegionAvail().x;
            const auto wide = [&](const char *text, ImU32 fill, ImU32 ink)
            { return button(text, tr(text), ImVec2(wideness, 44.0f * S), fill, ink, fill == kAccent ? g_bold : g_medium, 9.0f, true); };
            if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
            if (wide("Continue", kAccent, kInk)) menu().open = false;
            if (wide("Settings", kButton, kText)) menu().settings = true;
            if (wide("Cheats", kButton, kText))
            {
                // read again, so that a file just added or edited shows up
                ps2cheats::load("cheats", "cheats_enabled.txt");
                menu().cheats = true;
            }
            saveCard(wideness);
            if (wide("Restart", kButton, kText)) menu().restart = menu().quit = true;
            if (wide("Fullscreen", kButton, kText)) { g_runtime->hostSettings().fullscreen = !g_runtime->hostSettings().fullscreen; apply(); }
            if (wide("Help", kButton, kText)) menu().help = true;
            // Quit stays at the bottom.
            const float room = ImGui::GetContentRegionAvail().y - 44.0f * S;
            if (room > 0.0f) ImGui::SetCursorPosY(ImGui::GetCursorPosY() + room);
            if (wide("Quit", kDangerFill, kDanger)) menu().quit = true;
            ImGui::PopStyleVar();
            ImGui::EndChild();
            ImGui::PopStyleVar();
            if (two)
            {
                ImDrawList *d = ImGui::GetWindowDrawList();
                const float line = top.x + column + 28.0f * S, x = line + 24.0f * S, right = ImGui::GetWindowPos().x + width - pad;
                d->AddLine(ImVec2(line, top.y), ImVec2(line, bottom), kEdge, std::max(1.0f, S));
                float y = top.y;
                {
                    Font f(g_bold);
                    d->AddText(ImVec2(x, y), kWeak, tr("Shortcuts"));
                    y += ImGui::GetTextLineHeight() + 6.0f * S;
                }
                Font f(g_small);
                const float step = 36.0f * S;
                for (int i = 0; i < Actions && y + step <= bottom; ++i)
                {
                    const Shortcut &s = g_runtime->hostSettings().shortcuts[i];
                    std::string keys = i == ActMenu ? "Esc" : "";
                    if (s.key) keys += (keys.empty() ? "" : " · ") + keyName(s.key);
                    if (s.pad) keys += (keys.empty() ? "" : " · ") + comboName(uint32_t(s.pad));
                    if (keys.empty()) continue;
                    const float middle = y + step * 0.5f - ImGui::GetTextLineHeight() * 0.5f;
                    d->AddText(ImVec2(x, middle), kWeak, tr(kActionText[i]));
                    d->AddText(ImVec2(right - ImGui::CalcTextSize(keys.c_str()).x, middle), kText, keys.c_str());
                    y += step;
                    d->AddLine(ImVec2(x, y), ImVec2(right, y), kLine, std::max(1.0f, S));
                }
            }
            ImGui::End();
        }
        }

    void menuTheme()
    {
        ImGuiStyle st;
        ImGui::StyleColorsDark(&st);
        st.WindowPadding = ImVec2(28, 24);
        st.FramePadding = ImVec2(12, 7);
        st.ItemSpacing = ImVec2(8, 8);
        st.WindowRounding = 14;
        st.ChildRounding = 12;
        st.FrameRounding = 7;
        st.PopupRounding = 10;
        st.GrabRounding = 9;
        st.GrabMinSize = 18;
        st.ScrollbarSize = 10;
        st.FrameBorderSize = 0;
        st.WindowBorderSize = 1;
        st.WindowMinSize = ImVec2(1, 1);
        ImVec4 *c = st.Colors;
        c[ImGuiCol_Text] = v4(kText);
        c[ImGuiCol_TextDisabled] = v4(kWeak);
        c[ImGuiCol_WindowBg] = v4(kBackdrop);
        c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
        c[ImGuiCol_PopupBg] = v4(IM_COL32(18, 27, 40, 255));
        c[ImGuiCol_Border] = v4(kEdge);
        c[ImGuiCol_FrameBg] = c[ImGuiCol_Button] = v4(kRaised);
        c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_ButtonHovered] = v4(kHover);
        c[ImGuiCol_FrameBgActive] = c[ImGuiCol_ButtonActive] = v4(kAccentDim);
        c[ImGuiCol_Header] = v4(kAccentDim);
        c[ImGuiCol_HeaderHovered] = v4(kHover);
        c[ImGuiCol_HeaderActive] = v4(kAccentDim);
        c[ImGuiCol_SliderGrab] = c[ImGuiCol_SliderGrabActive] = v4(kAccent);
        c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
        c[ImGuiCol_ScrollbarGrab] = v4(kEdge);
        c[ImGuiCol_ScrollbarGrabHovered] = c[ImGuiCol_ScrollbarGrabActive] = v4(kAccentDim);
        c[ImGuiCol_NavCursor] = ImVec4(1, 1, 1, 1);
        c[ImGuiCol_NavWindowingDimBg] = c[ImGuiCol_ModalWindowDimBg] = ImVec4(0, 0, 0, 0);
        st.ScaleAllSizes(S);
        ImGui::GetStyle() = st;
    }

    void loadMenuFonts()
    {
        ImGuiIO &io = ImGui::GetIO();
        static ImVector<ImWchar> latin, japanese;
        if (latin.empty())
        {
            ImFontGlyphRangesBuilder a, b;
            a.AddRanges(io.Fonts->GetGlyphRangesDefault());
            for (const auto &r : kStrings)
            {
                for (int i = 0; i < 6; ++i) a.AddText(r[i]);
                b.AddText(r[6]);
            }
            for (const auto &l : kLanguages) (&l == &kLanguages[6] ? b : a).AddText(l.name);
            a.AddText("×·»…–’%");
            a.BuildRanges(&latin);
            b.BuildRanges(&japanese);
        }
        // The first font is what other windows (the debugger) keep using.
        if (io.Fonts->Fonts.empty()) io.Fonts->AddFontDefault();
        std::string cjk;
        const char *root = std::getenv("WINDIR");
        for (const std::string &path : {std::string(root ? root : "C:\\Windows") + "\\Fonts\\YuGothM.ttc",
                                        std::string(root ? root : "C:\\Windows") + "\\Fonts\\meiryo.ttc",
                                        std::string("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc")})
        {
            std::error_code ec;
            if (std::filesystem::is_regular_file(path, ec)) { cjk = path; break; }
        }
        const auto add = [&](const unsigned char *data, int bytes, float size) -> ImFont *
        {
            ImFontConfig own;
            own.FontDataOwnedByAtlas = false;
            ImFont *f = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char *>(data), bytes, size, &own, latin.Data);
            if (!cjk.empty())
            {
                ImFontConfig c;
                c.MergeMode = true;
                io.Fonts->AddFontFromFileTTF(cjk.c_str(), size, &c, japanese.Data);
            }
            return f;
        };
        // ImGui's size counts the whole line: about 1.2 times what the same text is called on the web.
        g_body = add(kInterRegular, sizeof(kInterRegular), 17.0f);
        g_medium = add(kInterMedium, sizeof(kInterMedium), 18.0f);
        g_bold = add(kInterSemiBold, sizeof(kInterSemiBold), 17.0f);
        g_heading = add(kInterSemiBold, sizeof(kInterSemiBold), 26.5f);
        g_small = add(kInterRegular, sizeof(kInterRegular), 15.5f);
    }

    void drawMenu(PS2Runtime &runtime)
    {
        if (!menu().open || !g_body)
            return;
        g_runtime = &runtime;
        ImGuiIO &io = ImGui::GetIO();
        const ImVec2 screen = io.DisplaySize;
        const float fit = std::min(screen.x / 816.0f, screen.y / 656.0f);
        // as large as the monitor's own scale asks for, up to 1.6 times that in a big window, never past the window
        const float monitor = std::max({1.0f, io.DisplayFramebufferScale.x, g_monitorScale});
        S = std::clamp(std::min(fit, std::clamp(fit * 0.8f, monitor, monitor * 1.6f)), 0.55f, 4.0f);
        setLanguage(runtime.hostSettings().language);
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        io.ConfigNavEscapeClearFocusItem = false;
        io.ConfigNavSwapGamepadButtons = runtime.hostSettings().swapConfirm;
        // The menu's look is its own: whatever else draws with this context keeps its style.
        const ImGuiStyle before = ImGui::GetStyle();
        menuTheme();
        ImGui::PushFont(g_body, g_body->LegacySize * S);
        const bool waiting = g_for != For::Nothing;
        capture();
        menu().capturing = g_for != For::Nothing;
        const ImGuiKey cancel = runtime.hostSettings().swapConfirm ? ImGuiKey_GamepadFaceDown : ImGuiKey_GamepadFaceRight;
        if (!waiting && ImGui::IsKeyPressed(cancel, false) && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup))
            menuBack();
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), screen, IM_COL32(0, 0, 0, 150));
        g_changed = false;
        if (menu().open)
        {
            if (menu().settings) settingsWindow();
            else if (menu().help) helpWindow();
            else if (menu().cheats) cheatsWindow();
            else pauseWindow();
        }
        if (ImGui::GetTime() < g_toastUntil)
        {
            const ImVec2 t = ImGui::CalcTextSize(g_toast.c_str()), at(8.0f * S, screen.y - 44.0f * S);
            ImDrawList *d = ImGui::GetForegroundDrawList();
            d->AddRectFilled(at, ImVec2(at.x + t.x + 16.0f * S, at.y + t.y + 8.0f * S), IM_COL32(12, 18, 28, 230), 7.0f * S);
            d->AddText(ImVec2(at.x + 8.0f * S, at.y + 4.0f * S), kText, g_toast.c_str());
        }
        ImGui::PopFont();
        ImGui::GetStyle() = before;
        if (g_changed)
        {
            runtime.applyHostSettings();
            const std::string said = runtime.saveHostSettings();
            if (said.rfind("Saved", 0) != 0) toast(said.c_str());
        }
    }

    void useGameUi()
    {
        static ImGuiContext *context = nullptr;
        if (context)
            return;
        IMGUI_CHECKVERSION();
        context = ImGui::CreateContext(); // never destroyed: the renderer's backend outlives the window
        ImGui::SetCurrentContext(context);
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        loadMenuFonts();
    }

    bool gameUiWanted() { return menu().open || !overlayLines().empty(); }

    void buildGameUi(PS2Runtime &runtime, float monitorScale)
    {
        g_monitorScale = monitorScale;
        ImGuiIO &io = ImGui::GetIO();
        const ImVec2 screen = io.DisplaySize;
        drawMenu(runtime);
        if (!g_body || screen.x <= 0.0f || screen.y <= 0.0f)
            return;
        const float fit = std::min(screen.x / 816.0f, screen.y / 656.0f);
        const float monitor = std::max({1.0f, io.DisplayFramebufferScale.x, g_monitorScale});
        const float scale = std::clamp(std::min(fit, std::clamp(fit * 0.8f, monitor, monitor * 1.6f)), 0.55f, 4.0f);
        ImDrawList *d = ImGui::GetForegroundDrawList();
        ImGui::PushFont(g_body, g_body->LegacySize * scale);
        const float m = 8.0f * scale;
        for (const OverlayLine &line : overlayLines())
        {
            // The status lines give way to the menu; notices stay.
            if (menu().open && line.corner != Corner::BottomLeft)
                continue;
            const ImVec2 t = ImGui::CalcTextSize(line.text.c_str());
            ImVec2 at(m, m);
            if (line.corner == Corner::TopRight)
                at.x = screen.x - m - t.x - 16.0f * scale;
            if (line.corner == Corner::BottomLeft)
                at.y = screen.y - 44.0f * scale;
            d->AddRectFilled(at, ImVec2(at.x + t.x + 16.0f * scale, at.y + t.y + 8.0f * scale), IM_COL32(12, 18, 28, 210), 7.0f * scale);
            d->AddText(ImVec2(at.x + 8.0f * scale, at.y + 4.0f * scale), kText, line.text.c_str());
        }
        ImGui::PopFont();
    }
}

// The rows a game profile draws in its own tab (host_overlay.h).
void ps2host::menuSection(const char *title) { section(title); }
void ps2host::menuAbout(const char *text, const char *repository)
{
    g_about = text;
    g_repository = repository;
}
bool ps2host::menuToggle(const char *label, const char *help, bool &on) { return toggle(label, help, on); }
bool ps2host::menuChoice(const char *label, const char *help, int &value, std::initializer_list<std::pair<int, const char *>> options)
{
    return segments<int>(label, help, value, options);
}
bool ps2host::menuFaceButtons(const char *label, const char *help, int &face)
{
    const int before = face;
    row(label, help, [&](float right, float middle)
        {
            const ImVec2 cell(44.0f * S, 32.0f * S);
            float x = right - 4.0f * cell.x - 3.0f * 8.0f * S;
            for (const int each : {2, 1, 3, 0}) // cross, circle, square, triangle
            {
                ImGui::SetCursorScreenPos(ImVec2(x, middle - cell.y * 0.5f));
                const bool picked = before == each;
                char id[8];
                std::snprintf(id, sizeof(id), "f%d", each);
                if (button(id, "", cell, picked ? kAccent : kCard, kText, g_body, 6.0f)) face = each;
                // Drawn: not every font has these.
                ImDrawList *d = ImGui::GetWindowDrawList();
                const ImU32 ink = picked ? kInk : kText;
                const float r = 7.0f * S, thick = 2.0f * S;
                const ImVec2 c(x + cell.x * 0.5f, middle);
                if (each == 2)
                {
                    d->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), ink, thick);
                    d->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), ink, thick);
                }
                else if (each == 1) d->AddCircle(c, r + S, ink, 24, thick);
                else if (each == 3) d->AddRect(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), ink, 0.0f, 0, thick);
                else d->AddTriangle(ImVec2(c.x, c.y - r), ImVec2(c.x + r + S, c.y + r), ImVec2(c.x - r - S, c.y + r), ink, thick);
                x += cell.x + 8.0f * S;
            }
        });
    return face != before;
}
bool ps2host::menuButton(const char *label)
{
    endCard();
    return button(label, tr(label), ImVec2(0, 32.0f * S), kButton, kText, g_body);
}
