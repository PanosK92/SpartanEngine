/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include "../error_handling/CrashHandler.h"
#include "../geometry/Mesh.h"
#ifdef SP_RUNTIME
#include "runtime/Runtime.h"
#else
#include "editor/Editor.h"
#endif
#include <vector>
#include <string>
#include <filesystem>
#include <system_error>
#ifdef _WIN32 // windows
#include <Windows.h>
#include <shellapi.h>
#endif

// force the working directory to the executable's own, the shell can hand us a different cwd
static void set_working_directory_to_executable()
{
    const std::string exe_dir = spartan::FileSystem::GetExecutableDirectory();
    if (!exe_dir.empty())
    {
        std::error_code ec;
        std::filesystem::current_path(exe_dir, ec);
    }
}

// Resolve a project root against the caller's directory before changing it. World and
// asset paths then have their usual layout relative to the project's binaries folder.
static std::string select_working_directory(const std::vector<std::string>& args)
{
    namespace fs = std::filesystem;
    constexpr std::string_view prefix = "--project-root=";
    fs::path root;
    for (const std::string& arg : args)
    {
        if (arg == "--project-root" || arg == prefix)
            return "Expected --project-root=<directory>.";
        if (arg.starts_with(prefix))
        {
            if (!root.empty())
                return "Specify --project-root only once.";
            const std::string value = arg.substr(prefix.size());
            root = std::u8string(value.begin(), value.end());
        }
    }

    if (root.empty())
    {
        set_working_directory_to_executable();
        return {};
    }

    std::error_code ec;
    root = fs::canonical(root, ec);
    const auto inside_project = [&](const fs::path& path)
    {
        const fs::path relative = fs::canonical(path, ec).lexically_relative(root);
        return !ec && !relative.empty() && *relative.begin() != "..";
    };
    if (ec || !inside_project(root / "binaries/project") || !fs::is_directory(root / "binaries/project", ec) ||
        !inside_project(root / "worlds") || !fs::is_directory(root / "worlds", ec))
        return "Invalid --project-root. Expected binaries/project and worlds directories inside the project.";
    const fs::path binaries = root / "binaries";
    if (!fs::is_directory(binaries / "data/shaders", ec))
        return "Missing project runtime data. Stage the engine data in <project-root>/binaries/data.";

    for (size_t i = 0; i < args.size(); ++i)
    {
        if (args[i] != "--world")
            continue;
        if (++i == args.size())
            return "Expected a file after --world.";
        const fs::path world = binaries / std::u8string(args[i].begin(), args[i].end());
        if (!inside_project(world) || !fs::is_regular_file(world, ec))
            return "The --world file must exist inside the selected project: " + args[i];
    }

    fs::current_path(binaries, ec);
    if (ec)
        return "Could not open the selected project's binaries directory.";
    return {};
}

// Keep writable state separate from shipped files. Never overwrite newer settings during migration.
static bool initialize_runtime_directories()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    for (const char* directory : { "settings", "logs", "cache" })
    {
        fs::create_directories(directory, ec);
        if (ec) return false;
    }
    const std::pair<const char*, const char*> migrations[] = {
        { "spartan.xml", "settings/spartan.xml" },
        { "editor.ini", "settings/editor.ini" },
        { "imgui_style_user.bin", "settings/imgui_style_user.bin" },
        { "spartan_worlds.xml", "settings/spartan_worlds.xml" },
        { "spartan_update.txt", "settings/spartan_update.txt" },
        { "game_build.xml", "settings/game_build.xml" },
        { "log.txt", "logs/log.txt" },
        { "log_previous.txt", "logs/log_previous.txt" },
        { "log_headless.txt", "logs/log_headless.txt" },
        { "log_headless_previous.txt", "logs/log_headless_previous.txt" },
        { "pipeline_cache.bin", "cache/pipeline_cache.bin" },
        { "pipeline_cache_d3d12.bin", "cache/pipeline_cache_d3d12.bin" },
        { "pipeline_cache_d3d12_v2.bin", "cache/pipeline_cache_d3d12_v2.bin" },
        { "generated_cache", "cache/generated_cache" }
    };
    for (const auto& [source, destination] : migrations)
    {
        if (fs::exists(source, ec) && !fs::exists(destination, ec))
        {
            fs::rename(source, destination, ec);
            if (ec) return false;
        }
    }
#ifdef _WIN32
    // The import libraries use /DELAYLOAD so this runs before any vendor DLL is needed.
    // Exclude the working directory and PATH from dependency searches.
    const fs::path libraries = fs::path(spartan::FileSystem::GetExecutableDirectory()) / "third_party";
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS) || !AddDllDirectory(libraries.c_str()))
        return false;
#endif
    return true;
}

#ifdef _WIN32 // windows
// a gui process has no console, so every console tool it starts (curl, cmd, powershell, git) pops its own
// window for a moment, a console without a window is inherited by all of them instead
static void attach_windowless_console()
{
    struct alloc_console_options
    {
        int  mode;
        BOOL use_show_window;
        WORD show_window;
    };
    using alloc_console_with_options_fn = HRESULT(WINAPI*)(alloc_console_options*, int*);
    const int alloc_console_mode_no_window = 2;

    // windows 11 24h2 and later, older systems keep the previous behaviour
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    auto alloc_console_with_options = kernel32 ? reinterpret_cast<alloc_console_with_options_fn>(GetProcAddress(kernel32, "AllocConsoleWithOptions")) : nullptr;
    if (!alloc_console_with_options)
    {
        return;
    }

    alloc_console_options options = {};
    options.mode = alloc_console_mode_no_window;
    int result   = 0;
    alloc_console_with_options(&options, &result);
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow)
{
    const int reporter_result = spartan::CrashHandler::RunReporterIfRequested(lpCmdLine);
    if (reporter_result >= 0)
        return reporter_result;
    spartan::CrashHandler::Initialize();
    attach_windowless_console();
    // convert command line to argv-like format
    int argc;
    LPWSTR* argv_w = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::string> args;
    args.reserve(argc);
    for (int i = 0; i < argc; ++i)
    {
        const int size = WideCharToMultiByte(CP_UTF8, 0, argv_w[i], -1, nullptr, 0, nullptr, nullptr);
        if (size <= 0)
        {
            LocalFree(argv_w);
            return 1;
        }
        std::string arg(size, '\0');
        WideCharToMultiByte(CP_UTF8, 0, argv_w[i], -1, arg.data(), size, nullptr, nullptr);
        arg.pop_back();
        args.push_back(std::move(arg));
    }
    LocalFree(argv_w);
#else // linux
int main(int argc, char** argv)
{
    spartan::CrashHandler::Initialize();
    std::vector<std::string> args(argv, argv + argc);
#endif
    const auto has_argument = [&](const char* argument) { return std::find(args.begin(), args.end(), argument) != args.end(); };
    const bool interactive = !(has_argument("--headless") || has_argument("-headless") || has_argument("--ci-smoke-test") ||
        has_argument("--bake-shaders") || (has_argument("--mcp-control") && has_argument("--mcp-hidden")));
    spartan::CrashHandler::SetInteractive(interactive);
    std::string error_message = select_working_directory(args);
    if (error_message.empty() && !initialize_runtime_directories())
        error_message = "Unable to initialize Spartan runtime directories.";
    if (!error_message.empty())
    {
        std::fprintf(stderr, "%s\n", error_message.c_str());
#ifdef _WIN32
        if (interactive)
            MessageBoxA(nullptr, error_message.c_str(), "Spartan", MB_ICONERROR | MB_OK);
#endif
        return 1;
    }

    auto upgrade = std::find(args.begin(), args.end(), "--upgrade-geometry");
    if (upgrade != args.end())
    {
        spartan::CrashHandler::SetInteractive(false);
        return ++upgrade != args.end() ? spartan::Mesh::UpgradeGeometryDirectory(*upgrade) : 1;
    }
#ifdef SP_RUNTIME
    return spartan::RunRuntime(args);
#else
    try
    {
        #if defined(__EMSCRIPTEN__)
        Editor* editor = new Editor(args);
        editor->Tick();
        #else
        {
            Editor editor(args);
            editor.Tick();
        }
        #endif
        // Only report success after the editor and engine have finished shutting down.
        if (spartan::Engine::IsStartupSmokeTest())
            SP_LOG_INFO("STARTUP_SMOKE_TEST_PASSED");
    }
    catch (const std::exception& error)
    {
        spartan::CrashHandler::Terminate(error.what());
    }

    return 0;
#endif
}
