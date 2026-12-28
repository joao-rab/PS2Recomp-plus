#include "host_menu.h"

#include "ps2_runtime.h"
#include "runtime/savestate.h"
#include "../Kernel/Stubs/MemoryCard.h"

#include <imgui.h>

#include <algorithm>
#include <array>

namespace ps2host
{
    namespace
    {
        template <typename Enum>
        bool choose(const char *label, Enum &value, const char *items)
        {
            int index = int(value);
            if (!ImGui::Combo(label, &index, items))
                return false;
            value = static_cast<Enum>(index);
            return true;
        }
    }

    void drawMenu(PS2Runtime &runtime, bool &open, std::string &message, bool fillViewport)
    {
        if (!open)
            return;
        auto &settings = runtime.hostSettings();
        bool changed = false;
        ImGuiWindowFlags flags = ImGuiWindowFlags_None;
        if (fillViewport)
        {
            const ImGuiViewport *viewport = ImGui::GetMainViewport();
            ImGui::SetNextWindowPos(viewport->WorkPos);
            ImGui::SetNextWindowSize(viewport->WorkSize);
            flags = ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse;
        }
        else
            ImGui::SetNextWindowSize(ImVec2(500, 460), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Runtime Settings", &open, flags))
        {
            if (ImGui::BeginTabBar("Settings"))
            {
                if (ImGui::BeginTabItem("Display"))
                {
                    choose("Window host (next launch)", settings.host, "Raylib\0SDL\0");
                    choose("GS renderer (next launch)", settings.backend, "CPU\0Vulkan\0");
                    changed |= ImGui::Checkbox("Fullscreen", &settings.fullscreen);
                    ImGui::Checkbox("Remember window position", &settings.rememberPosition);
                    ImGui::Checkbox("Display FPS (raylib)", &settings.showFps);
                    changed |= choose("Aspect ratio", settings.present.aspect, "Source\0" "4:3\0" "16:9\0" "Fill\0");
                    changed |= choose("Presentation sync", settings.present.sync, "Off\0FIFO\0Mailbox\0");
                    changed |= ImGui::Checkbox("Nearest presentation filter", &settings.present.sharp);
                    changed |= choose("Vulkan post-processing", settings.present.antiAliasing, "Off\0FXAA\0SMAA\0");
                    int scaleIndex = settings.scale == 4 ? 2 : settings.scale == 2 ? 1 : 0;
                    if (ImGui::Combo("Vulkan scale", &scaleIndex, "1x\0" "2x\0" "4x\0"))
                    {
                        settings.scale = 1 << scaleIndex;
                        changed = true;
                    }
                    changed |= ImGui::Combo("Vulkan texture filter", &settings.textureFilter,
                                            "Game default\0Bilinear\0Bicubic\0");
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Emulation"))
                {
                    changed |= ImGui::SliderInt("Speed", &settings.speed, 100, 800, "%d%%");
                    changed |= ImGui::SliderInt("Fast-forward (F5)", &settings.fastSpeed, 100, 800, "%d%%");
                    changed |= ImGui::SliderInt("Volume", &settings.volume, 0, 100, "%d%%");
                    changed |= ImGui::Checkbox("Mute", &settings.mute);
                    ImGui::Checkbox("Pause when game window loses focus", &settings.pauseUnfocused);
                    changed |= ImGui::Checkbox("Load replacement textures", &settings.textureReplace);
                    changed |= ImGui::Checkbox("Dump textures", &settings.textureDump);
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Save states"))
                {
                    int slot = int(runtime.activeStateSlot()) + 1;
                    if (ImGui::SliderInt("Slot", &slot, 1, SaveStateManager::Slots))
                        runtime.selectStateSlot(unsigned(slot - 1));
                    changed |= ImGui::Checkbox("Keep previous save as backup", &settings.stateBackup);
                    auto &states = runtime.saveStates();
                    if (ImGui::Button("Save (F2)"))
                        states.save(runtime.activeStateSlot());
                    ImGui::SameLine();
                    if (ImGui::Button("Load (F4)"))
                        states.load(runtime.activeStateSlot());
                    ImGui::SameLine();
                    if (ImGui::Button("Load backup"))
                        states.load(runtime.activeStateSlot(), true);
                    if (ImGui::Button("Check slot"))
                    {
                        const auto info = states.slot(runtime.activeStateSlot());
                        message = !info.occupied ? "Slot is empty." : info.compatible ?
                                               "Slot is compatible." : "Slot is incompatible.";
                    }
                    ImGui::TextUnformatted(runtime.saveStateStatus().c_str());
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Memory cards"))
                {
                    for (int port = 0; port < 2; ++port)
                    {
                        auto &chosen = settings.memoryCards[port];
                        // One card cannot be in both slots: the other one takes what was here.
                        const auto pick = [&](const std::string &name)
                        {
                            auto &other = settings.memoryCards[1 - port];
                            if (!name.empty() && other == name)
                                other = chosen;
                            chosen = name;
                            changed = true;
                        };
                        ImGui::PushID(port);
                        if (ImGui::BeginCombo(port ? "Slot 2" : "Slot 1", chosen.empty() ? "Folder" : chosen.c_str()))
                        {
                            if (ImGui::Selectable("Folder", chosen.empty()))
                                pick({});
                            for (const std::string &name : ps2_stubs::memoryCardFiles())
                                if (ImGui::Selectable(name.c_str(), name == chosen))
                                    pick(name);
                            if (ImGui::Selectable("New card (8 MB)"))
                            {
                                const std::string name = ps2_stubs::newMemoryCard();
                                if (name.empty())
                                    message = "The card could not be made.";
                                else
                                    pick(name);
                            }
                            ImGui::EndCombo();
                        }
                        if (!chosen.empty())
                        {
                            const auto status = ps2_stubs::memoryCardStatus(port);
                            if (!status.present)
                                ImGui::TextUnformatted("Not usable");
                            else if (!status.formatted)
                                ImGui::TextUnformatted("Not formatted");
                            else
                                ImGui::Text("%u KB free", status.freeKb);
                        }
                        ImGui::PopID();
                    }
                    ImGui::TextWrapped("PCSX2 .ps2 files in the memcards folder. A backup goes to memcards/backups "
                                       "before the first save of each session.");
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("SDL input"))
                {
                    changed |= ImGui::SliderInt("Stick deadzone", &settings.input.deadzone, 0, 30000);
                    constexpr std::array labels{"Select", "L3", "R3", "Start", "Up", "Right", "Down", "Left",
                                                "L2", "R2", "L1", "R1", "Triangle", "Circle", "Cross", "Square"};
                    if (ImGui::BeginTable("Bindings", 3, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg))
                    {
                        ImGui::TableSetupColumn("PS2");
                        ImGui::TableSetupColumn("SDL scancode");
                        ImGui::TableSetupColumn("SDL button");
                        ImGui::TableHeadersRow();
                        for (unsigned i = 0; i < labels.size(); ++i)
                        {
                            ImGui::PushID(int(i));
                            ImGui::TableNextRow();
                            ImGui::TableSetColumnIndex(0);
                            ImGui::TextUnformatted(labels[i]);
                            ImGui::TableSetColumnIndex(1);
                            ImGui::SetNextItemWidth(-1);
                            changed |= ImGui::InputInt("##key", &settings.input.keys[i], 0);
                            settings.input.keys[i] = std::clamp(settings.input.keys[i], -1, 511);
                            ImGui::TableSetColumnIndex(2);
                            ImGui::SetNextItemWidth(-1);
                            changed |= ImGui::InputInt("##button", &settings.input.buttons[i], 0);
                            settings.input.buttons[i] = std::clamp(settings.input.buttons[i], -1, 25);
                            ImGui::PopID();
                        }
                        ImGui::EndTable();
                    }
                    ImGui::TextUnformatted("-1 unbinds a control. Button IDs 24 and 25 are the triggers.");
                    ImGui::EndTabItem();
                }
                if (const auto &game = runtime.gameMenu(); game.draw && ImGui::BeginTabItem(game.title.c_str()))
                {
                    game.draw();
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
            if (changed)
                runtime.applyHostSettings();
            if (ImGui::Button("Save settings"))
                message = runtime.saveHostSettings();
            ImGui::TextWrapped("%s", message.c_str());
        }
        ImGui::End();
    }
}
