#include "lib/host/host_menu.h"
#include "lib/session_log.h"
#include "ps2_runtime.h"
#include "games_database.h"
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
#include "ps2_debug_panel.h"
#endif

#ifdef _DEBUG
#include "ps2_log.h"
#endif

#include <iostream>
#include <string>
#include <filesystem>
#include <cstdio>
#include <vector>
#include <fstream>
#include <exception>
#include <algorithm>
#include <cstdlib>

#if defined(__ANDROID__)
#include <android/log.h>
#include <unistd.h>
#include <thread>
#include <cstdio>
#include <cstring>
#endif

namespace
{
#if defined(__ANDROID__)
    int g_logcatPipeFds[2]{-1, -1};
    std::thread g_logcatThread;

    void stopLogcatRedirect()
    {
        std::fflush(stdout);
        std::fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        if (g_logcatPipeFds[1] >= 0)
        {
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
        }
        if (g_logcatThread.joinable())
        {
            g_logcatThread.join();
        }
    }

    void redirectStdioToLogcat()
    {
        if (pipe(g_logcatPipeFds) != 0)
        {
            return;
        }

        setvbuf(stdout, nullptr, _IOLBF, 0);
        setvbuf(stderr, nullptr, _IONBF, 0);
        dup2(g_logcatPipeFds[1], STDOUT_FILENO);
        dup2(g_logcatPipeFds[1], STDERR_FILENO);

        g_logcatThread = std::thread([]()
                                     {
                                         FILE *reader = fdopen(g_logcatPipeFds[0], "r");
                                         if (!reader)
                                         {
                                             return;
                                         }
                                         char line[1024];
                                         while (fgets(line, sizeof(line), reader))
                                         {
                                             size_t len = std::strlen(line);
                                             if (len > 0 && line[len - 1] == '\n')
                                             {
                                                 line[len - 1] = '\0';
                                             }
                                             __android_log_write(ANDROID_LOG_INFO, "ps2x", line);
                                         }
                                         fclose(reader);
                                         g_logcatPipeFds[0] = -1;
                                     });
        if (std::atexit(stopLogcatRedirect) != 0)
        {
            close(STDOUT_FILENO);
            close(STDERR_FILENO);
            close(g_logcatPipeFds[1]);
            g_logcatPipeFds[1] = -1;
            if (g_logcatThread.joinable())
            {
                g_logcatThread.join();
            }
        }
    }
#endif

    void setupTerminateLogger() // to help on release build crashs
    {
        std::set_terminate([]()
                           {
                               std::cerr << "[terminate] unhandled exception" << std::endl;
                               ps2session::writeGameState();
                               const std::exception_ptr ep = std::current_exception();
                               if (ep)
                               {
                                   try
                                   {
                                       std::rethrow_exception(ep);
                                   }
                                   catch (const std::system_error &e)
                                   {
                                       std::cerr << "[terminate] std::system_error code=" << e.code().value()
                                                 << " category=" << e.code().category().name()
                                                 << " message=" << e.what() << std::endl;
                                   }
                                   catch (const std::exception &e)
                                   {
                                       std::cerr << "[terminate] std::exception: " << e.what() << std::endl;
                                   }
                                   catch (...)
                                   {
                                       std::cerr << "[terminate] non-std exception" << std::endl;
                                   }
                               }
                               std::abort(); });
    }

    std::filesystem::path getExecutablePath(int argc, char *argv[])
    {
        if (argc >= 2 && argv[1] && argv[1][0] != '\0')
        {
            std::cout << "Using argv boot path" << std::endl;
            return std::filesystem::path(argv[1]);
        }
#if defined(PS2X_DEFAULT_BOOT_ELF)
        std::cout << "Using default boot file" << std::endl;
        const std::filesystem::path configuredPath = std::filesystem::path(PS2X_DEFAULT_BOOT_ELF);
#if defined(PLATFORM_VITA)
        return configuredPath;
#endif
        if (configuredPath.is_absolute())
        {
            return configuredPath;
        }
        return (std::filesystem::current_path() / configuredPath).lexically_normal();
#else
        throw std::runtime_error("Unable to determine executable path. Pass the guest ELF as argv[1] or define PS2X_DEFAULT_BOOT_ELF.");
#endif
    }

#if !defined(__ANDROID__) && !defined(PLATFORM_VITA)
    // Started with no arguments (double click): settings.toml gives the guest ELF (boot_elf) and, optionally,
    // the disc image (disc_image). The log then goes to logs/log.txt.
    std::vector<std::filesystem::path> readBootSettings()
    {
        std::vector<std::filesystem::path> paths;
        ps2host::Settings settings;
        std::string error;
        if (ps2host::load(settings, ps2host::settingsPath(), error) && !settings.bootElf.empty())
        {
            paths.push_back(std::filesystem::u8path(settings.bootElf));
            if (!settings.discImage.empty())
                paths.push_back(std::filesystem::u8path(settings.discImage));
        }
        return paths;
    }
#endif
}

int main(int argc, char *argv[])
{
#if defined(__ANDROID__)
    redirectStdioToLogcat();
#endif
    setupTerminateLogger();
    ps2session::installCrashHandler();

    try
    {
        std::vector<std::filesystem::path> boot;
#if !defined(__ANDROID__) && !defined(PLATFORM_VITA)
        if (argc < 2)
            boot = readBootSettings();
        if (!boot.empty())
        {
            ps2session::begin(boot[0].filename().string());
        }
#endif
        std::filesystem::path pathObj = boot.empty() ? getExecutablePath(argc, argv) : boot[0];

        if (argc > 3)
        {
            std::cerr << "Usage: ps2EntryRunner [guest.elf [disc.iso]]" << std::endl;
            return 1;
        }

        std::filesystem::path discImage;
        if (argc == 3 || boot.size() == 2)
        {
            discImage = boot.size() == 2 ? boot[1] : std::filesystem::path(argv[2]);
            std::error_code error;
            if (!std::filesystem::is_regular_file(discImage, error) ||
                !std::ifstream(discImage, std::ios::binary))
            {
                std::cerr << "Cannot read disc image " << discImage << std::endl;
                return 1;
            }
        }

        std::string filePathStr = pathObj.string();
        std::string elfName = pathObj.filename().string();
        const std::string normalizedId = normalizeDiscSerial(elfName);

        std::string windowTitle = "PS2-Recomp | ";
        const char *gameName = getGameName(normalizedId);
        ps2host::menu().title = gameName ? gameName : elfName;

#if !defined(PLATFORM_VITA)
        if (gameName)
        {
            windowTitle += std::string(gameName) + " | " + elfName;
        }
        else
#endif
        {
            windowTitle += elfName;
        }

#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        PS2DebugPanel debugPanel;
#endif
        PS2Runtime runtime;
#if defined(PS2X_ENABLE_DEBUG_UI) && !defined(PLATFORM_VITA)
        runtime.setDebugUiCallbacks(
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->initialize();
            },
            [](PS2Runtime &rt, void *userData)
            {
                static_cast<PS2DebugPanel *>(userData)->draw(rt);
            },
            [](PS2Runtime &rt, void *userData)
            {
                (void)rt;
                static_cast<PS2DebugPanel *>(userData)->shutdown();
            },
            &debugPanel);
#endif
        if (!runtime.initialize(windowTitle.c_str()))
        {
            std::cerr << "Failed to initialize PS2 runtime" << std::endl;
            return 1;
        }

        if (!runtime.loadELF(filePathStr))
        {
            std::cerr << "Failed to load ELF file: " << filePathStr << std::endl;
            return 1;
        }

        if (!discImage.empty())
        {
            auto paths = PS2Runtime::getIoPaths();
            paths.cdImage = discImage;
            PS2Runtime::setIoPaths(paths);
            std::cout << "Disc image " << PS2Runtime::getIoPaths().cdImage.filename() << std::endl; // no folders: logs get published
        }

        runtime.run();
        ps2session::end();

#ifdef _DEBUG
        ps2_log::print_saved_location();
#endif
        if (ps2host::menu().restart)
            ps2host::startAgain(argv);
        return 0;
    }
    catch (const std::exception &e)
    {
        std::cerr << "[main] fatal exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[main] fatal exception: unknown" << std::endl;
    }

    std::cout.flush();
    std::cerr.flush();
    std::_Exit(1);
}
