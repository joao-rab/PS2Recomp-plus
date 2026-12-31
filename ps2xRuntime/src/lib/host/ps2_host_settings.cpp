#include "runtime/ps2_host_settings.h"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string_view>
#include <system_error>
#include <type_traits>

namespace
{
    using namespace ps2host;
    namespace fs = std::filesystem;

    // The host schema uses flat TOML keys with scalar values and arrays of integers.
    using Values = std::map<std::string, std::string>;
    constexpr size_t kMaxSettings = 128u * 1024u;

    std::string_view trim(std::string_view text)
    {
        const size_t first = text.find_first_not_of(" \t\r\n");
        return first == std::string_view::npos ? std::string_view{} :
               text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1u);
    }

    std::string_view uncomment(std::string_view text)
    {
        char quote = 0;
        bool escaped = false;
        for (size_t at = 0; at < text.size(); ++at)
        {
            const char c = text[at];
            if (escaped)
                escaped = false;
            else if (quote == '"' && c == '\\')
                escaped = true;
            else if (quote && c == quote)
                quote = 0;
            else if (!quote && (c == '"' || c == '\''))
                quote = c;
            else if (!quote && c == '#')
                return text.substr(0, at);
        }
        return text;
    }

    bool integer(std::string_view text, int &out)
    {
        text = trim(text);
        if (text.starts_with('+'))
            text.remove_prefix(1);
        if (text.empty())
            return false;
        auto result = std::from_chars(text.data(), text.data() + text.size(), out);
        return result.ec == std::errc{} && result.ptr == text.data() + text.size();
    }

    bool stringValue(std::string_view text, std::string &out)
    {
        if (text.size() < 2 || (text.front() != '"' && text.front() != '\'') || text.back() != text.front())
            return false;
        out.clear();
        const char quote = text.front();
        for (size_t i = 1; i + 1 < text.size(); ++i)
        {
            char c = text[i];
            if (c == quote)
                return false;
            if (c == '\\' && quote == '"')
            {
                if (++i + 1 >= text.size())
                    return false;
                c = text[i];
                switch (c)
                {
                case 't': c = '\t'; break;
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case '\\': case '"': break;
                default: return false;
                }
            }
            out += c;
        }
        return true;
    }

    template <size_t N>
    bool arrayValue(std::string_view text, std::array<int, N> &out, int low, int high)
    {
        if (text.size() < 2 || text.front() != '[' || text.back() != ']')
            return false;
        text = trim(text.substr(1, text.size() - 2));
        for (size_t index = 0; index < N; ++index)
        {
            const size_t comma = text.find(',');
            if (!integer(text.substr(0, comma), out[index]) || out[index] < low || out[index] > high)
                return false;
            if (comma == std::string_view::npos)
                return index + 1u == N;
            text = trim(text.substr(comma + 1u));
        }
        return text.empty();
    }

    bool decode(const Values &values, Settings &settings, std::string &error)
    {
        const auto get = [&](const char *key, auto assign)
        {
            const auto entry = values.find(key);
            if (entry != values.end() && !assign(std::string_view(entry->second)) && error.empty())
                error = std::string("Invalid setting ") + key;
        };
        const auto number = [&](const char *key, int &value, int low, int high)
        {
            get(key, [&](std::string_view text)
            {
                int next = 0;
                if (!integer(text, next) || next < low || next > high)
                    return false;
                value = next;
                return true;
            });
        };
        const auto flag = [&](const char *key, bool &value)
        {
            get(key, [&](std::string_view text)
            {
                if (text != "true" && text != "false")
                    return false;
                value = text == "true";
                return true;
            });
        };
        const auto choice = [&](const char *key, auto &value, std::initializer_list<const char *> names)
        {
            get(key, [&](std::string_view raw)
            {
                std::string text;
                if (!stringValue(raw, text))
                    return false;
                const auto match = std::find(names.begin(), names.end(), text);
                if (match == names.end())
                    return false;
                value = static_cast<std::remove_reference_t<decltype(value)>>(match - names.begin());
                return true;
            });
        };
        choice("aspect", settings.present.aspect, {"source", "tv", "wide", "fill", "ultrawide", "superwide"});
        choice("vsync", settings.present.sync, {"off", "fifo", "mailbox"});
        choice("anti_aliasing", settings.present.antiAliasing, {"off", "fxaa", "smaa"});
        number("width", settings.width, 0, 7680);
        number("height", settings.height, 0, 4320);
        number("window_x", settings.x, -32768, 32767);
        number("window_y", settings.y, -32768, 32767);
        flag("remember_position", settings.rememberPosition);
        flag("fullscreen", settings.fullscreen);
        flag("sharp", settings.present.sharp);
        flag("fsr", settings.present.fsr);
        number("fsr_sharpness", settings.present.fsrSharpness, 0, 100);
        flag("show_fps", settings.showFps);
        number("scale", settings.scale, 1, 4);
        if (settings.scale == 3 && error.empty())
            error = "Scale must be 1, 2, or 4";
        number("texture_filter", settings.textureFilter, 0, 2);
        number("speed", settings.speed, 100, 800);
        number("fast_speed", settings.fastSpeed, 100, 800);
        number("volume", settings.volume, 0, 100);
        number("deadzone", settings.input.deadzone, 0, 30000);
        flag("mute", settings.mute);
        flag("pause_unfocused", settings.pauseUnfocused);
        flag("texture_replace", settings.textureReplace);
        flag("texture_dump", settings.textureDump);
        flag("state_backup", settings.stateBackup);
        flag("vu_thread", settings.vuThread);
        get("language", [&](auto text) { return stringValue(text, settings.language); });
        flag("swap_confirm", settings.swapConfirm);
        std::array<int, Actions> shortcutKeys{}, shortcutPads{};
        for (int i = 0; i < Actions; ++i)
        {
            shortcutKeys[i] = settings.shortcuts[i].key;
            shortcutPads[i] = settings.shortcuts[i].pad;
        }
        get("shortcut_keys", [&](auto text) { return arrayValue(text, shortcutKeys, 0, 511); });
        get("shortcut_buttons", [&](auto text) { return arrayValue(text, shortcutPads, 0, (1 << 26) - 1); });
        for (int i = 0; i < Actions; ++i)
            settings.shortcuts[i] = {shortcutKeys[i], shortcutPads[i]};
        get("boot_elf", [&](auto text) { return stringValue(text, settings.bootElf); });
        get("disc_image", [&](auto text) { return stringValue(text, settings.discImage); });
        get("texture_root", [&](auto text) { return stringValue(text, settings.textureRoot) && !settings.textureRoot.empty(); });
        get("state_root", [&](auto text) { return stringValue(text, settings.stateRoot) && !settings.stateRoot.empty(); });
        for (int i = 0; i < 2; ++i)
        {
            const std::string key = "memory_card_" + std::to_string(i + 1);
            get(key.c_str(), [&](std::string_view text)
            {
                std::string name;
                // A file name only: the card always lives in the memcards folder.
                if (!stringValue(text, name) || name.find_first_of("/\\:") != std::string::npos)
                    return false;
                if (!name.empty()) // older files could choose a folder: the default card takes its place
                    settings.memoryCards[i] = name;
                return true;
            });
        }
        get("keyboard", [&](auto text) { return arrayValue(text, settings.input.keys, -1, 511); });
        get("controller", [&](auto text) { return arrayValue(text, settings.input.buttons, -1, 25); });
        return error.empty();
    }

    void quoted(std::ostream &out, std::string_view value)
    {
        out << '"';
        for (const char c : value)
        {
            switch (c)
            {
            case '"': out << "\\\""; break;
            case '\\': out << "\\\\"; break;
            case '\n': out << "\\n"; break;
            case '\r': out << "\\r"; break;
            case '\t': out << "\\t"; break;
            default: out << c; break;
            }
        }
        out << '"';
    }

    template <size_t N>
    void printArray(std::ostream &out, const char *name, const std::array<int, N> &array)
    {
        out << name << " = [";
        for (size_t i = 0; i < N; ++i)
        {
            if (i)
                out << ", ";
            out << array[i];
        }
        out << "]\n";
    }
}

std::filesystem::path ps2host::settingsPath()
{
    const char *path = std::getenv("PS2X_SETTINGS");
    return path && *path ? fs::path(path) : fs::path("settings.toml");
}

bool ps2host::load(Settings &settings, const fs::path &path, std::string &error)
{
    error.clear();
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec == std::errc::no_such_file_or_directory)
        return true;
    if (ec || size > kMaxSettings)
    {
        error = "Cannot read settings";
        return false;
    }
    std::ifstream file(path, std::ios::binary);
    std::string contents(static_cast<size_t>(size), '\0');
    if (!file || !file.read(contents.data(), static_cast<std::streamsize>(contents.size())) ||
        file.peek() != std::char_traits<char>::eof())
    {
        error = "Cannot read settings";
        return false;
    }
    std::istringstream input(std::move(contents));
    Values values;
    std::string line;
    unsigned lineNumber = 0;
    while (std::getline(input, line))
    {
        ++lineNumber;
        if (lineNumber == 1u && line.starts_with("\xEF\xBB\xBF"))
            line.erase(0, 3);
        const auto field = trim(uncomment(line));
        if (field.empty())
            continue;
        const size_t equal = field.find('=');
        const auto key = trim(field.substr(0, equal));
        if (equal == std::string_view::npos || key.empty() ||
            key.find_first_not_of("abcdefghijklmnopqrstuvwxyz_0123456789") != std::string_view::npos ||
            !values.emplace(key, trim(field.substr(equal + 1u))).second)
        {
            error = "Invalid settings line " + std::to_string(lineNumber);
            return false;
        }
    }
    Settings parsed = settings;
    if (!input.eof() || !decode(values, parsed, error))
    {
        if (error.empty())
            error = "Cannot read settings";
        return false;
    }
    settings = std::move(parsed);
    return true;
}

bool ps2host::save(const Settings &s, const fs::path &path, std::string &error)
{
    error.clear();
    std::error_code ec;
    const auto parent = path.has_parent_path() ? path.parent_path() : fs::path(".");
    fs::create_directories(parent, ec);
    const fs::path staging = fs::path(path).concat(".writing");
    if (ec || !fs::create_directory(staging, ec))
    {
        error = "Cannot stage settings";
        return false;
    }

    const auto temporary = staging / "settings.toml";
    {
        static constexpr const char *aspect[] = {"source", "tv", "wide", "fill", "ultrawide", "superwide"};
        static constexpr const char *sync[] = {"off", "fifo", "mailbox"};
        static constexpr const char *aa[] = {"off", "fxaa", "smaa"};
        std::ofstream out(temporary);
        out << std::boolalpha
            << "width = " << s.width << "\nheight = " << s.height << '\n'
            << "window_x = " << s.x << "\nwindow_y = " << s.y << '\n'
            << "remember_position = " << s.rememberPosition << "\nfullscreen = " << s.fullscreen << '\n'
            << "aspect = \"" << aspect[static_cast<unsigned>(s.present.aspect)] << "\"\n"
            << "vsync = \"" << sync[static_cast<unsigned>(s.present.sync)] << "\"\n"
            << "anti_aliasing = \"" << aa[static_cast<unsigned>(s.present.antiAliasing)] << "\"\n"
            << "sharp = " << s.present.sharp << "\nfsr = " << s.present.fsr
            << "\nfsr_sharpness = " << s.present.fsrSharpness << "\nshow_fps = " << s.showFps << '\n'
            << "scale = " << s.scale << "\ntexture_filter = " << s.textureFilter << '\n'
            << "speed = " << s.speed << "\nfast_speed = " << s.fastSpeed << '\n'
            << "volume = " << s.volume << "\nmute = " << s.mute << '\n'
            << "pause_unfocused = " << s.pauseUnfocused << '\n'
            << "texture_replace = " << s.textureReplace << "\ntexture_dump = " << s.textureDump << '\n'
            << "vu_thread = " << s.vuThread << "\nstate_backup = " << s.stateBackup << "\ndeadzone = " << s.input.deadzone << '\n';
        if (!s.bootElf.empty()) { out << "boot_elf = "; quoted(out, s.bootElf); out << '\n'; }
        if (!s.discImage.empty()) { out << "disc_image = "; quoted(out, s.discImage); out << '\n'; }
        out << "texture_root = "; quoted(out, s.textureRoot); out << '\n';
        out << "state_root = "; quoted(out, s.stateRoot); out << '\n';
        out << "memory_card_1 = "; quoted(out, s.memoryCards[0]); out << '\n';
        out << "memory_card_2 = "; quoted(out, s.memoryCards[1]); out << '\n';
        out << "language = "; quoted(out, s.language); out << '\n';
        out << "swap_confirm = " << s.swapConfirm << '\n';
        std::array<int, Actions> shortcutKeys{}, shortcutPads{};
        for (int i = 0; i < Actions; ++i)
        {
            shortcutKeys[i] = s.shortcuts[i].key;
            shortcutPads[i] = s.shortcuts[i].pad;
        }
        printArray(out, "shortcut_keys", shortcutKeys);
        printArray(out, "shortcut_buttons", shortcutPads);
        printArray(out, "keyboard", s.input.keys);
        printArray(out, "controller", s.input.buttons);
        out.close();
        if (!out)
            error = "Cannot write settings";
    }
    if (error.empty())
    {
        fs::rename(temporary, path, ec);
        if (ec)
            error = "Cannot publish settings";
    }
    fs::remove(temporary, ec);
    fs::remove(staging, ec);
    return error.empty();
}

void ps2host::applyEnvironment(Settings &s)
{
    if (const char *host = std::getenv("PS2X_HOST"))
        s.host = std::string_view(host) == "sdl" ? WindowHost::Sdl : WindowHost::Raylib;
    if (const char *renderer = std::getenv("PS2X_GS"))
        s.backend = std::string_view(renderer) == "vulkan" ? Backend::Vulkan : Backend::Cpu;

    const auto flag = [](const char *name, bool &value)
    {
        if (const char *text = std::getenv(name))
            value = std::string_view(text) == "1";
    };
    const auto number = [](const char *name, int &value, int low, int high)
    {
        int next = 0;
        const char *text = std::getenv(name);
        if (text && integer(text, next))
            value = std::clamp(next, low, high);
    };
    number("PS2X_SPEED", s.speed, 100, 800);
    number("PS2X_VOLUME", s.volume, 0, 100);
    number("PS2X_SCALE", s.scale, 1, 4);
    if (s.scale == 3)
        s.scale = 2;
    number("PS2X_VK_TEXTURE_FILTER", s.textureFilter, 0, 2);
    flag("PS2X_TEXTURE_DUMP", s.textureDump);
    flag("PS2X_TEXTURE_REPLACE", s.textureReplace);
    flag("PS2X_STATE_BACKUP", s.stateBackup);
    flag("PS2X_MTVU", s.vuThread);
    if (const char *root = std::getenv("PS2X_TEXTURE_ROOT"); root && *root)
        s.textureRoot = root;
    if (const char *root = std::getenv("PS2X_STATE_ROOT"); root && *root)
        s.stateRoot = root;
}
