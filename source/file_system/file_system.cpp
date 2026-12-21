/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ================
#include "pch.h"
#include <fstream>
#include <filesystem>
#include <system_error>
#include <thread>
#include <codecvt>
#include <locale>
#include <cctype>
#ifdef _WIN32
#include <Windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
SP_WARNINGS_OFF
#include <SDL3/SDL_stdinc.h>
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_misc.h>
#include <SDL3/SDL_process.h>
#include "archive_7z.h"
SP_WARNINGS_ON
//===========================

//= NAMESPACES =====
using namespace std;
//==================

// a browser tab can't spawn processes and sdl's emscripten port leaves the api out, every spawn fails like a missing binary would
#if defined(__EMSCRIPTEN__)
extern "C"
{
    SDL_Process* SDL_CreateProcessWithProperties(SDL_PropertiesID)
    {
        SDL_SetError("processes aren't available in the browser");
        return nullptr;
    }

    void* SDL_ReadProcess(SDL_Process*, size_t*, int*)
    {
        return nullptr;
    }

    SDL_IOStream* SDL_GetProcessOutput(SDL_Process*)
    {
        return nullptr;
    }

    bool SDL_WaitProcess(SDL_Process*, bool, int* exit_code)
    {
        if (exit_code)
        {
            *exit_code = -1;
        }
        return true;
    }

    void SDL_DestroyProcess(SDL_Process*)
    {
    }
}
#endif

namespace spartan
{
    namespace
    {
        const vector<string> supported_formats_image
        {
            ".jpg",
            ".png",
            ".bmp",
            ".tga",
            ".dds",
            ".exr",
            ".raw",
            ".gif",
            ".hdr",
            ".ico",
            ".iff",
            ".jng",
            ".jpeg",
            ".koala",
            ".kodak",
            ".mng",
            ".pcx",
            ".pbm",
            ".pgm",
            ".ppm",
            ".pfm",
            ".pict",
            ".psd",
            ".raw",
            ".sgi",
            ".targa",
            ".tiff",
            ".tif", // tiff can also be tif
            ".wbmp",
            ".webp",
            ".xbm",
            ".xpm"
        };

        const vector<string> supported_formats_audio
        {
            ".aiff",
            ".asf",
            ".asx",
            ".dls",
            ".flac",
            ".fsb",
            ".it",
            ".m3u",
            ".midi",
            ".mod",
            ".mp2",
            ".mp3",
            ".ogg",
            ".pls",
            ".s3m",
            ".vag", // PS2/PSP
            ".wav",
            ".wax",
            ".wma",
            ".xm",
            ".xma" // XBOX 360
        };

        const vector<string> supported_formats_model
        {
            ".3ds",
            ".obj",
            ".fbx",
            ".blend",
            ".dae",
            ".gltf",
            ".glb",
            ".lwo",
            ".c4d",
            ".ase",
            ".dxf",
            ".hmp",
            ".md2",
            ".md3",
            ".md5",
            ".mdc",
            ".mdl",
            ".nff",
            ".ply",
            ".stl",
            ".x",
            ".smd",
            ".lxo",
            ".lws",
            ".ter",
            ".ac3d",
            ".ms3d",
            ".cob",
            ".q3bsp",
            ".xgl",
            ".csm",
            ".bvh",
            ".b3d",
            ".ndo"
        };

        const vector<string> supported_formats_shader
        {
            ".hlsl"
        };

        const vector<string> supported_formats_font
        {
            ".ttf",
            ".ttc",
            ".cff",
            ".woff",
            ".otf",
            ".otc",
            ".pfa",
            ".pfb",
            ".fnt",
            ".bdf",
            ".pfr"
        };

        // starts a windowless process without waiting, the caller must SDL_WaitProcess and SDL_DestroyProcess
        SDL_Process* create_silent_process(const vector<string>& args)
        {
            vector<const char*> c_args;
            for (const auto& arg : args)
                c_args.push_back(arg.c_str());
            c_args.push_back(nullptr);

            SDL_PropertiesID props = SDL_CreateProperties();
            SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, const_cast<char**>(c_args.data()));
            SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
            SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
            SDL_SetBooleanProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_TO_STDOUT_BOOLEAN, true);
            // background processes discard the exit status; on windows the windowless console attached in main keeps console tools hidden

            SDL_Process* process = SDL_CreateProcessWithProperties(props);
            SDL_DestroyProperties(props);
            return process;
        }

        // the exit codes a download realistically ends with, in words that say what to check
        const char* describe_curl_exit_code(int exit_code)
        {
            switch (exit_code)
            {
                case 5:
                case 6:  return "the server name could not be resolved, check the internet connection and the dns";
                case 7:  return "the server could not be connected to, a firewall or a proxy may be blocking it";
                case 18: return "the connection closed before the file was complete";
                case 22: return "the server refused the request";
                case 23: return "the file could not be written, the disk may be full or the folder read-only";
                case 28: return "the connection timed out or stalled";
                case 33: return "the server refused to resume the partial download";
                case 35:
                case 60: return "the secure connection failed, check the system clock and any antivirus or proxy that inspects https";
                case 52:
                case 55:
                case 56: return "the connection was reset while transferring";
                default: return "the transfer failed";
            }
        }

        // run a process silently (no visible console window) and wait for completion
        void run_silent_process(const vector<string>& args, string* output = nullptr)
        {
            vector<const char*> c_args;
            for (const auto& arg : args)
                c_args.push_back(arg.c_str());
            c_args.push_back(nullptr);

            SDL_PropertiesID props = SDL_CreateProperties();
            SDL_SetPointerProperty(props, SDL_PROP_PROCESS_CREATE_ARGS_POINTER, const_cast<char**>(c_args.data()));
            SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDIN_NUMBER, SDL_PROCESS_STDIO_NULL);
            SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDOUT_NUMBER, SDL_PROCESS_STDIO_APP);
            SDL_SetNumberProperty(props, SDL_PROP_PROCESS_CREATE_STDERR_NUMBER, SDL_PROCESS_STDIO_APP);
            // not a background process, on apple sdl loses the pid of a background process so the wait below would
            // never return, on windows the windowless console attached in main keeps it hidden

            SDL_Process* process = SDL_CreateProcessWithProperties(props);
            SDL_DestroyProperties(props);

            if (process)
            {
                // read and wait - this drains stdout/stderr and waits for completion
                size_t output_size   = 0;
                int exit_code        = 0;
                char* process_output = static_cast<char*>(SDL_ReadProcess(process, &output_size, &exit_code));
                if (output && process_output && output_size > 0)
                {
                    *output = string(process_output, output_size);
                }

                if (process_output)
                {
                    SDL_free(process_output);
                }

                SDL_DestroyProcess(process);
            }
        }
    }

    bool FileSystem::IsEmptyOrWhitespace(const string& var)
    {
        // Check if it's empty
        if (var.empty())
        {
            return true;
        }

        // Check if it's made out of whitespace characters
        for (char _char : var)
        {
            if (!isspace(_char))
            {
                return false;
            }
        }

        return true;
    }

    string FileSystem::ConvertToUppercase(const string& lower)
    {
        const locale loc;
        string upper;
        for (const auto& character : lower)
        {
            upper += toupper(character, loc);
        }

        return upper;
    }

    wstring FileSystem::StringToWstring(const string& str)
    {
        SP_WARNINGS_OFF
        wstring_convert<codecvt_utf8_utf16<wchar_t>> converter;
        return converter.from_bytes(str);
        SP_WARNINGS_ON
    }

    bool FileSystem::Exists(const string& path)
    {
        try
        {
            if (filesystem::exists(path))
            {
                return true;
            }
        }
        catch (filesystem::filesystem_error& e)
        {
            SP_LOG_WARNING("%s, %s", e.what(), path.c_str());
        }

        return false;
    }

    bool FileSystem::IsDirectoryEmpty(const string& path)
    {
        try
        {
            if (!filesystem::exists(path))
            {
                return false;
            } // directory doesn't exist

            if (!filesystem::is_directory(path))
            {
                return false;
            } // path exists but is not a directory

            // check if the directory is empty
            return filesystem::directory_iterator(path) == filesystem::directory_iterator();
        }
        catch (const filesystem::filesystem_error& e)
        {
            SP_LOG_WARNING("%s, %s", e.what(), path.c_str());
            return false;
        }
    }

    bool FileSystem::IsDirectory(const string& path)
    {
        try
        {
            if (filesystem::exists(path) && filesystem::is_directory(path))
            {
                return true;
            }
        }
        catch (filesystem::filesystem_error& e)
        {
            SP_LOG_WARNING("%s, %s", e.what(), path.c_str());
        }

        return false;
    }

    bool FileSystem::IsFile(const string& path)
    {
        if (path.empty())
        {
            return false;
        }

        try
        {
            if (filesystem::exists(path) && filesystem::is_regular_file(path))
            {
                return true;
            }
        }
        catch (filesystem::filesystem_error& e)
        {
            SP_LOG_WARNING("%s, %s", e.what(), path.c_str());
        }

        return false;
    }

    string FileSystem::GetFileNameFromFilePath(const string& path)
    {
        return filesystem::path(path).filename().generic_string();
    }

    string FileSystem::ToSnakeCase(const string& text)
    {
        if (text.empty())
        {
            return "unnamed";
        }

        // treat gltf as one word so NewSponza_Curtains_glTF becomes new_sponza_curtains_gltf
        string source = text;
        const string gltf_tokens[] = { "glTF", "GLTF", "Gltf" };
        for (const string& token : gltf_tokens)
        {
            size_t pos = 0;
            while ((pos = source.find(token, pos)) != string::npos)
            {
                source.replace(pos, token.size(), "gltf");
                pos += 4;
            }
        }

        string result;
        result.reserve(source.size() * 2);
        for (size_t i = 0; i < source.size(); i++)
        {
            const unsigned char c = static_cast<unsigned char>(source[i]);
            // 0xE0C657 stays 0xe0c657, not 0x_e0c657
            const bool hex_digit = i >= 2 &&
                source[i - 2] == '0' &&
                (source[i - 1] == 'x' || source[i - 1] == 'X') &&
                isupper(c);
            if (i > 0 && isupper(c) && islower(static_cast<unsigned char>(source[i - 1])) && !hex_digit)
            {
                result.push_back('_');
            }

            if (isalnum(c))
            {
                result.push_back(static_cast<char>(tolower(c)));
            }
            else if (result.empty() || result.back() != '_')
            {
                result.push_back('_');
            }
        }

        while (!result.empty() && result.front() == '_')
        {
            result.erase(result.begin());
        }
        while (!result.empty() && result.back() == '_')
        {
            result.pop_back();
        }

        // already-split hex prefixes: 0x_e0c657 -> 0xe0c657
        size_t hex_pos = 0;
        while ((hex_pos = result.find("0x_", hex_pos)) != string::npos)
        {
            result.erase(hex_pos + 2, 1);
        }

        return result.empty() ? "unnamed" : result;
    }

    string FileSystem::GetFileNameWithoutExtensionFromFilePath(const string& path)
    {
        const auto file_name    = GetFileNameFromFilePath(path);
        const size_t last_index = file_name.find_last_of('.');

        if (last_index != string::npos)
        {
            return file_name.substr(0, last_index);
        }

        return "";
    }

    string FileSystem::GetDirectoryFromFilePath(const string& path)
    {
        const size_t last_index = path.find_last_of("\\/");

        if (last_index != string::npos)
        {
            return path.substr(0, last_index + 1);
        }

        return "";
    }

    string FileSystem::GetFilePathWithoutExtension(const string& path)
    {
        return GetDirectoryFromFilePath(path) + GetFileNameWithoutExtensionFromFilePath(path);
    }

    string FileSystem::ReplaceExtension(const string& path, const string& extension)
    {
        return GetDirectoryFromFilePath(path) + GetFileNameWithoutExtensionFromFilePath(path) + extension;
    }

    string FileSystem::GetExtensionFromFilePath(const string& path)
    {
        string extension;

        // A system_error is possible if the characters are
        // something that can't be converted, like Russian.
        try
        {
            extension = filesystem::path(path).extension().generic_string();
        }
        catch (system_error & e)
        {
            SP_LOG_WARNING("Failed. %s", e.what());

        }

        return extension;
    }

    vector<string> FileSystem::GetDirectoriesInDirectory(const string& path)
    {
        vector<string> directories;
        const filesystem::directory_iterator it_end; // default construction yields past-the-end
        for (filesystem::directory_iterator it(path); it != it_end; ++it)
        {
            if (!filesystem::is_directory(it->status()))
            {
                continue;
            }

            string path_it;

            // A system_error is possible if the characters are
            // something that can't be converted, like Russian.
            try
            {
                path_it = it->path().string();
            }
            catch (system_error& e)
            {
                SP_LOG_WARNING("Failed to read a directory path. %s", e.what());
            }

            if (!path_it.empty())
            {
                // finally, save
                directories.emplace_back(path_it);
            }
        }


        return directories;
    }

    vector<string> FileSystem::GetFilesInDirectory(const string& path)
    {
        vector<string> file_paths;
        const filesystem::directory_iterator it_end; // default construction yields past-the-end
        for (filesystem::directory_iterator it(path); it != it_end; ++it)
        {
            if (!filesystem::is_regular_file(it->status()))
            {
                continue;
            }

            try
            {
                // a crash is possible if the characters are
                // something that can't be converted, like Russian.
                file_paths.emplace_back(it->path().string());
            }
            catch (system_error& e)
            {
                SP_LOG_WARNING("Failed to read a file path. %s", e.what());
            }
        }

        return file_paths;
    }

    string FileSystem::GetLastWriteTime(const string& path)
    {
        try
        {
            namespace fs = filesystem;
            auto last_write_time = fs::last_write_time(path);
            auto time_point = chrono::time_point_cast<chrono::system_clock::duration>(last_write_time - fs::file_time_type::clock::now() + chrono::system_clock::now());
            time_t time = chrono::system_clock::to_time_t(time_point);
            std::tm tm_local{};
            localtime_s(&tm_local, &time);

            stringstream ss;
            ss << put_time(&tm_local, "%Y-%m-%d %H:%M:%S");
            return ss.str();
        }
        catch (const filesystem::filesystem_error& e)
        {
            SP_LOG_ERROR("Failed to get last write time for %s: %s", path.c_str(), e.what());
            return "Unknown";
        }
    }

    void FileSystem::Rename(const std::string& old_name, const std::string& new_name)
    {
        try
        {
            filesystem::rename(old_name, new_name);
        }
        catch (const filesystem::filesystem_error& e)
        {
            SP_LOG_ERROR("Failed to rename %s to %s: %s", old_name.c_str(), new_name.c_str(), e.what());
        }
    }

    bool FileSystem::IsSupportedAudioFile(const string& path)
    {
        const string extension = GetExtensionFromFilePath(path);

        for (const auto& format : supported_formats_audio)
        {
            if (extension == format || extension == ConvertToUppercase(format))
            {
                return true;
            }
        }

        return false;
    }

    bool FileSystem::IsSupportedImageFile(const string& path)
    {
        const string extension = GetExtensionFromFilePath(path);

        for (const auto& format : supported_formats_image)
        {
            if (extension == format || extension == ConvertToUppercase(format))
            {
                return true;
            }
        }

        return false;
    }

    bool FileSystem::IsSupportedModelFile(const string& path)
    {
        const string extension = GetExtensionFromFilePath(path);

        for (const auto& format : supported_formats_model)
        {
            if (extension == format || extension == ConvertToUppercase(format))
            {
                return true;
            }
        }

        return false;
    }

    bool FileSystem::IsSupportedShaderFile(const string& path)
    {
        const string extension = GetExtensionFromFilePath(path);

        for (const auto& format : supported_formats_shader)
        {
            if (extension == format || extension == ConvertToUppercase(format))
            {
                return true;
            }
        }

        return false;
    }

    bool FileSystem::IsSupportedFontFile(const string& path)
    {
        const string extension = GetExtensionFromFilePath(path);

        for (const auto& format : supported_formats_font)
        {
            if (extension == format || extension == ConvertToUppercase(format))
            {
                return true;
            }
        }

        return false;
    }

    bool FileSystem::IsEnginePrefabFile(const string& path)
    {
        return GetExtensionFromFilePath(path) == EXTENSION_PREFAB;
    }

    bool FileSystem::IsEngineMaterialFile(const string& path)
    {
        return GetExtensionFromFilePath(path) == EXTENSION_MATERIAL;
    }

    bool FileSystem::IsEngineLuaFile(const std::string& path)
    {
        const string extension = GetExtensionFromFilePath(path);
        return extension == EXTENSION_LUA || extension == EXTENSION_LUAU;
    }

    bool FileSystem::IsEngineMeshFile(const string& path)
    {
        return GetExtensionFromFilePath(path) == EXTENSION_MESH;
    }

    bool FileSystem::IsEngineSceneFile(const string& path)
    {
        return GetExtensionFromFilePath(path) == EXTENSION_WORLD;
    }

    bool FileSystem::IsEngineAudioFile(const string& path)
    {
        return GetExtensionFromFilePath(path) == EXTENSION_AUDIO;
    }

    bool FileSystem::IsEngineShaderFile(const string& path)
    {
        return GetExtensionFromFilePath(path) == EXTENSION_SHADER;
    }

    bool FileSystem::IsEngineTextureFile(const string& path)
    {
        return GetExtensionFromFilePath(path) == EXTENSION_TEXTURE;
    }

    bool FileSystem::IsEngineWorldFile(const string& path)
    {
        return GetExtensionFromFilePath(path) == EXTENSION_WORLD;
    }

    string FileSystem::GetRelativePath(const string& path)
    {
        if (filesystem::path(path).is_relative())
        {
            return path;
        }

        // create absolute paths
        const filesystem::path p = filesystem::absolute(path);
        const filesystem::path r = filesystem::absolute(GetWorkingDirectory());

        // if root paths are different, return absolute path
        if( p.root_path() != r.root_path())
        {
            return p.generic_string();
        }

        // initialize relative path
        filesystem::path result;

        // find out where the two paths diverge
        filesystem::path::const_iterator itr_path = p.begin();
        filesystem::path::const_iterator itr_relative_to = r.begin();
        while (itr_path != p.end() && itr_relative_to != r.end() && *itr_path == *itr_relative_to)
        {
            ++itr_path;
            ++itr_relative_to;
        }

        // add "../" for each remaining token in relative_to
        if( itr_relative_to != r.end() )
        {
            ++itr_relative_to;
            while( itr_relative_to != r.end() )
            {
                result /= "..";
                ++itr_relative_to;
            }
        }

        // add remaining path
        while( itr_path != p.end() )
        {
            result /= *itr_path;
            ++itr_path;
        }

        return result.generic_string();
    }

    string FileSystem::GetWorkingDirectory()
    {
        return filesystem::current_path().generic_string();
    }

#ifdef __APPLE__
    string FileSystem::GetExecutablePath()
    {
        // dyld can report a symlink or a path longer than PATH_MAX.
        uint32_t size = 1024;
        vector<char> path(size);
        if (_NSGetExecutablePath(path.data(), &size) != 0)
        {
            path.resize(size);
            if (_NSGetExecutablePath(path.data(), &size) != 0)
                return {};
        }
        error_code ec;
        const auto executable = filesystem::canonical(path.data(), ec);
        return ec ? string(path.data()) : executable.generic_string();
    }
#endif

    string FileSystem::GetExecutableDirectory()
    {
#ifdef _WIN32
        wchar_t path[MAX_PATH];
        const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (length == 0 || length >= MAX_PATH)
        {
            return GetWorkingDirectory();
        }
        return filesystem::path(path).parent_path().generic_string();
#elif defined(__APPLE__)
        const auto executable = GetExecutablePath();
        return executable.empty() ? GetWorkingDirectory() : filesystem::path(executable).parent_path().generic_string();
#else
        error_code ec;
        filesystem::path exe = filesystem::canonical("/proc/self/exe", ec);
        if (ec || exe.empty())
        {
            return GetWorkingDirectory();
        }
        return exe.parent_path().generic_string();
#endif
    }

    string FileSystem::GetParentDirectory(const string& path)
    {
        auto parent_path = filesystem::path(path).parent_path();

        // If there is not parent path, return path as is
        if (parent_path.empty())
        {
            return path;
        }

        return parent_path.generic_string();
    }

    void FileSystem::OpenUrl(const string& url)
    {
        SDL_OpenURL(url.c_str());
    }

    bool FileSystem::Delete(const string& path)
    {
        try
        {
            if (filesystem::exists(path) && filesystem::remove_all(path))
            {
                return true;
            }
        }
        catch (filesystem::filesystem_error& e)
        {
            SP_LOG_ERROR("%s, %s", e.what(), path.c_str());
        }

        return false;
    }

    bool FileSystem::CreateDirectory_(const string& path)
    {
        try
        {
            if (filesystem::create_directories(path))
            {
                return true;
            }
        }
        catch (filesystem::filesystem_error& e)
        {
            SP_LOG_ERROR("%s, %s", e.what(), path.c_str());
        }

        return false;
    }

    bool FileSystem::CopyFileFromTo(const string& source, const string& destination)
    {
        if (source == destination)
        {
            return true;
        }

        // In case the destination path doesn't exist, create it
        if (!Exists(GetDirectoryFromFilePath(destination)))
        {
            CreateDirectory_(GetDirectoryFromFilePath(destination));
        }

        try
        {
            return filesystem::copy_file(source, destination, filesystem::copy_options::overwrite_existing);
        }
        catch (filesystem::filesystem_error& e)
        {
            SP_LOG_ERROR("%s", e.what());
            return true;
        }
    }

    bool FileSystem::WriteFile(std::string_view path, std::string_view data)
    {
        std::ofstream File(path.data(), std::ios::binary | std::ios::trunc);
        if (!File)
        {
            return false;
        }

        File.write(data.data(), static_cast<std::streamsize>(data.size()));
        return File.good();
    }

    bool FileSystem::ReadFile(std::string_view path, std::string& data)
    {
        std::ifstream File(path.data(), std::ios::binary);
        if (!File)
        {
            return false;
        }

        File.seekg(0, std::ios::end);
        std::streamsize Size = File.tellg();
        File.seekg(0, std::ios::beg);

        if (Size < 0)
        {
            return false;
        }

        data.resize(static_cast<size_t>(Size));

        if (!File.read(data.data(), Size))
        {
            return false;
        }

        return true;
    }

    bool FileSystem::DownloadFile(const string& url, const string& destination, function<void(float)> progress_callback, string* error)
    {
        namespace fs = filesystem;
        error_code ec;
        const auto megabytes = [](size_t bytes)
        {
            return to_string(bytes / (1024 * 1024));
        };

        // ensure destination directory exists
        string dest_dir = GetDirectoryFromFilePath(destination);
        if (!dest_dir.empty() && !Exists(dest_dir))
        {
            CreateDirectory_(dest_dir);
        }

        // check if partial download exists (for resume support)
        size_t existing_size = 0;
        if (fs::exists(destination, ec))
        {
            existing_size = fs::file_size(destination, ec);
            if (ec)
            {
                SP_LOG_ERROR("Failed to inspect download destination: %s", ec.message().c_str());
                if (error)
                {
                    *error = "the partial download " + destination + " could not be read: " + ec.message() + " (error " + to_string(ec.value()) + ")";
                }
                return false;
            }
            if (existing_size > 0)
            {
                SP_LOG_INFO("Resuming download from %zu bytes", existing_size);
            }
        }

        SP_LOG_INFO("Downloading: %s", destination.c_str());

        // first, get file size with a head request
        string size_file = destination + ".size";
        run_silent_process({"curl", "-sI", "-L", "--connect-timeout", "15", "--max-time", "30", "-o", size_file, url});

        // parse content-length from headers
        size_t expected_size = 0;
        if (fs::exists(size_file, ec))
        {
            ifstream header_file(size_file);
            if (header_file.is_open())
            {
                string line;
                while (getline(header_file, line))
                {
                    string lower_line = line;
                    transform(lower_line.begin(), lower_line.end(), lower_line.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
                    // only use the final response's length, never a redirect body's size
                    if (lower_line.rfind("http/", 0) == 0)
                    {
                        expected_size = 0;
                    }
                    if (lower_line.rfind("content-length:", 0) == 0)
                    {
                        size_t pos = line.find(':');
                        if (pos != string::npos)
                        {
                            string size_str = line.substr(pos + 1);
                            size_str.erase(0, size_str.find_first_not_of(" \t\r\n"));
                            size_str.erase(size_str.find_last_not_of(" \t\r\n") + 1);
                            try { expected_size = stoull(size_str); } catch (...) {}
                        }
                    }
                }
                header_file.close();
            }
            fs::remove(size_file, ec);
        }

        // start download process with resume support for unreliable connections
        // -C - : auto-resume from where it left off
        // --retry 10 : retry up to 10 times
        // --retry-delay 3 : wait 3 seconds between retries
        // --retry-all-errors : retry on all errors, not just transient ones
        SDL_Process* process = create_silent_process({
            "curl", "-L", "-sS", "-f",
            "-C", "-",
            "--connect-timeout", "15",
            "--speed-limit", "1", "--speed-time", "60",
            "--retry", "10",
            "--retry-delay", "3",
            "--retry-all-errors",
            "-o", destination, url
        });

        if (!process)
        {
            const string sdl_error = SDL_GetError();
            SP_LOG_ERROR("Failed to start download: %s", sdl_error.c_str());
            if (error)
            {
                *error = "curl could not be started, it has to be installed and on the PATH: " + sdl_error;
            }
            return false;
        }

        // stderr is merged into stdout so errors cannot fill an unread pipe
        SDL_IOStream* stdout_stream = SDL_GetProcessOutput(process);
        string diagnostics;
        const auto drain_output = [&]()
        {
            if (stdout_stream)
            {
                char buffer[1024];
                size_t count;
                while ((count = SDL_ReadIO(stdout_stream, buffer, sizeof(buffer))) > 0)
                {
                    diagnostics.append(buffer, count);
                    if (diagnostics.size() > 4096)
                        diagnostics.erase(0, diagnostics.size() - 4096);
                }
            }
        };

        // poll file size for progress while process runs
        int exit_code = -1;
        while (true)
        {
            drain_output();
            if (SDL_WaitProcess(process, false, &exit_code))
            {
                drain_output();
                break;
            }

            if (progress_callback && expected_size > 0 && fs::exists(destination, ec))
            {
                size_t current_size = fs::file_size(destination, ec);
                if (!ec)
                {
                    float progress = static_cast<float>(current_size) / static_cast<float>(expected_size);
                    progress_callback(progress > 1.0f ? 1.0f : progress);
                }
            }
            this_thread::sleep_for(chrono::milliseconds(100));
        }
        SDL_DestroyProcess(process);

        // curl validates transfer completion, including responses with no content-length
        size_t final_size = fs::exists(destination, ec) ? fs::file_size(destination, ec) : 0;
        bool success = exit_code == 0 && !ec && final_size > 0;

        if (success)
        {
            if (progress_callback)
            {
                progress_callback(1.0f);
            }
            SP_LOG_INFO("Downloaded: %s (%zu bytes)", destination.c_str(), final_size);
            return true;
        }
        else
        {
            // keep partial data so the next attempt can resume a multi-gigabyte archive
            SP_LOG_ERROR("Failed to download: %s (curl exit code %d, %zu bytes retained). %s", url.c_str(), exit_code, final_size, diagnostics.c_str());
            if (error)
            {
                // curl's own last message carries what the exit code alone does not, the http status for instance
                string curl_message;
                const size_t message_start = diagnostics.rfind("curl: (");
                if (message_start != string::npos)
                {
                    curl_message = diagnostics.substr(message_start, diagnostics.find_first_of("\r\n", message_start) - message_start);
                }

                *error  = exit_code == 0 ? "the download finished but the file is empty" : describe_curl_exit_code(exit_code);
                *error += " (curl exit code " + to_string(exit_code) + ", " + megabytes(final_size) + (expected_size > 0 ? " of " + megabytes(expected_size) : "") + " MB downloaded)";
                if (!curl_message.empty())
                {
                    *error += ", " + curl_message;
                }
            }
            return false;
        }
    }

    bool FileSystem::DownloadToString(const string& url, string& contents)
    {
        contents.clear();

        string result;
        run_silent_process({
            "curl", "-sL", "-f",
            "--connect-timeout", "5",
            "--max-time", "10",
            "-A", "SpartanEngine",
            url
        }, &result);

        if (result.empty())
        {
            return false;
        }

        contents = result;
        return true;
    }

    bool FileSystem::ExtractArchive(const string& archive_path, const string& destination_path, string* error)
    {
        if (!Exists(destination_path))
        {
            CreateDirectory_(destination_path);
        }

        SP_LOG_INFO("Extracting: %s", archive_path.c_str());

        char reason[1024] = {};
        if (archive_7z_extract(archive_path.c_str(), destination_path.c_str(), reason, static_cast<int>(sizeof(reason))) != 0)
        {
            SP_LOG_ERROR("Failed to extract archive: %s, %s", archive_path.c_str(), reason);
            if (error)
            {
                *error = reason;
            }
            return false;
        }

        if (IsDirectoryEmpty(destination_path))
        {
            SP_LOG_ERROR("Failed to extract archive: %s (destination empty)", archive_path.c_str());
            if (error)
            {
                *error = "the archive " + archive_path + " holds no files";
            }
            return false;
        }

        SP_LOG_INFO("Extracted to: %s", destination_path.c_str());
        return true;
    }

    bool FileSystem::CreateArchive(const string& archive_path, const vector<string>& paths_to_include)
    {
        if (paths_to_include.empty())
        {
            SP_LOG_ERROR("No paths provided to archive");
            return false;
        }

        if (Exists(archive_path))
        {
            Delete(archive_path);
        }

        SP_LOG_INFO("Creating archive: %s", archive_path.c_str());

        vector<const char*> paths;
        paths.reserve(paths_to_include.size());
        for (const string& path : paths_to_include)
        {
            paths.push_back(path.c_str());
        }

        if (archive_7z_create(archive_path.c_str(), paths.data(), static_cast<int>(paths.size())) != 0)
        {
            SP_LOG_ERROR("Failed to create archive: %s", archive_path.c_str());
            return false;
        }

        if (!Exists(archive_path))
        {
            SP_LOG_ERROR("Failed to create archive: %s", archive_path.c_str());
            return false;
        }

        SP_LOG_INFO("Archive created: %s", archive_path.c_str());
        return true;
    }

    string FileSystem::ComputeFileSha256(const string& path)
    {
        // hashed in-process, a system tool like certutil or sha256sum can be missing and that must not read as a bad file
        char hash[65] = {};
        if (archive_7z_sha256_file(path.c_str(), hash) != 0)
        {
            return "";
        }

        return hash;
    }

    bool FileSystem::IsExecutableInPath(const string& executable)
    {
        // get PATH using sdl's cross-platform environment api
        const char* path_env = SDL_GetEnvironmentVariable(SDL_GetEnvironment(), "PATH");
        if (!path_env)
        {
            return false;
        }

        string path_str = path_env;

        // detect delimiter and suffix based on COMSPEC presence (runtime detection)
        const char* comspec = SDL_GetEnvironmentVariable(SDL_GetEnvironment(), "COMSPEC");
        char delimiter      = comspec ? ';' : ':';
        string exe_suffix   = comspec ? ".exe" : "";

        // split PATH and search for executable
        vector<string> paths;
        size_t start = 0;
        size_t end;
        while ((end = path_str.find(delimiter, start)) != string::npos)
        {
            paths.emplace_back(path_str.substr(start, end - start));
            start = end + 1;
        }
        paths.emplace_back(path_str.substr(start));

        for (const auto& dir : paths)
        {
            filesystem::path exe_path = filesystem::path(dir) / (executable + exe_suffix);
            error_code ec;
            if (filesystem::exists(exe_path, ec) && filesystem::is_regular_file(exe_path, ec))
            {
                return true;
            }
        }

        return false;
    }
}
