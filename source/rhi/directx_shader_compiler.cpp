/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include "directx_shader_compiler.h"
#include "shader_fingerprint.h"
#include "../file_system/file_system.h"
#include "../geometry/generated_cache.h"
#include <algorithm>
#include <sstream>
//=======================================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan
{
    namespace
    {
        // dxcompiler.dll has global mutable state across concurrent in-process spir-v compiles and
        // spirv-tools redundancy elimination multiplies memory across parallel g_buffer compiles.
        // keep per-thread interfaces (dxc requires thread affinity) while serializing spir-v calls;
        // dxil compiles, include preprocessing, cache hashing/io, module creation and reflection run in parallel.
        thread_local IDxcUtils* dxc_utils    = nullptr;
        thread_local IDxcCompiler3* compiler = nullptr;
        mutex dxc_mutex;
        once_flag version_initialization;
        string compiler_version;

        // forwards whatever dxc has to say to the log and returns the compile status
        bool log_diagnostics(IDxcResult* dxc_result)
        {
            IDxcBlobEncoding* error_buffer = nullptr;
            HRESULT result                 = dxc_result->GetErrorBuffer(&error_buffer);

            if (SUCCEEDED(result))
            {
                stringstream stream(string(static_cast<char*>(error_buffer->GetBufferPointer()), error_buffer->GetBufferSize()));
                string line;
                while (getline(stream, line, '\n'))
                {
                    if (line.find("error") != string::npos)
                    {
                        SP_LOG_ERROR(line.c_str());
                    }
                    else if (line.find("warning") != string::npos)
                    {
                        SP_LOG_WARNING(line.c_str());
                    }
                    else if (!FileSystem::IsEmptyOrWhitespace(line))
                    {
                        SP_LOG_INFO(line.c_str());
                    }
                }
            }
            else
            {
                SP_LOG_ERROR("Failed to get error buffer");
            }

            if (error_buffer)
            {
                error_buffer->Release();
            }

            dxc_result->GetStatus(&result);

            return result == S_OK;
        }

        bool has_argument(const vector<string>& arguments, const char* argument)
        {
            return find(arguments.begin(), arguments.end(), argument) != arguments.end();
        }

        string get_argument_value(const vector<string>& arguments, const char* argument)
        {
            const auto it = find(arguments.begin(), arguments.end(), argument);
            return it != arguments.end() && it + 1 != arguments.end() ? *(it + 1) : string();
        }

        generated_cache::Hash create_hash(const char* kind)
        {
            generated_cache::Hash hash;
            hash.Add(string(kind));
#ifdef _WIN32
            hash.Add(string("windows"));
#else
            hash.Add(string("linux"));
#endif
            hash.Add(compiler_version);
            return hash;
        }

        filesystem::path get_cache_path(const char* folder, const uint64_t key)
        {
            return filesystem::path(FileSystem::GetExecutableDirectory()) / "cache/shaders" / folder / (to_string(key) + ".bin");
        }

        // spir-v calls have to hold dxc_mutex
        IDxcResult* run_dxc(const string& source, const vector<string>& arguments)
        {
            // dxc takes wide strings, the arguments are built as utf8 everywhere else
            vector<wstring> arguments_wide(arguments.size());
            vector<LPCWSTR> arguments_pointers(arguments.size());
            for (size_t i = 0; i < arguments.size(); i++)
            {
                arguments_wide[i]     = FileSystem::StringToWstring(arguments[i]);
                arguments_pointers[i] = arguments_wide[i].c_str();
            }

            DxcBuffer buffer = {};
            buffer.Ptr       = source.data();
            buffer.Size      = source.size();
            buffer.Encoding  = DXC_CP_UTF8;

            IDxcResult* result = nullptr;
            if (FAILED(compiler->Compile(&buffer, arguments_pointers.data(), static_cast<uint32_t>(arguments_pointers.size()), nullptr, IID_PPV_ARGS(&result))) && result)
            {
                result->Release();
                result = nullptr;
            }
            return result;
        }

        // Names the code that the entry point reaches, so an edit elsewhere in the shared headers finds the bytecode it had before.
        // Zero when the preprocessor fails, the compile that follows then reports the error.
        uint64_t create_program_key(const string& source, const vector<string>& arguments)
        {
            vector<string> preprocess_arguments = arguments;
            preprocess_arguments.emplace_back("-P");

            uint64_t key       = 0;
            IDxcResult* result = run_dxc(source, preprocess_arguments);
            IDxcBlobUtf8* text = nullptr;
            HRESULT status     = E_FAIL;
            if (result && SUCCEEDED(result->GetStatus(&status)) && SUCCEEDED(status) && SUCCEEDED(result->GetOutput(DXC_OUT_HLSL, IID_PPV_ARGS(&text), nullptr)) && text && text->GetStringLength() > 0)
            {
                // a library exports every function, and spir-v reflection lists the resources that are not used too
                const bool is_library    = get_argument_value(arguments, "-T").starts_with("lib_");
                const string entry_point = is_library ? string() : get_argument_value(arguments, "-E");

                generated_cache::Hash hash = create_hash("shader_program_v1");
                hash.Add(shader_fingerprint::reachable_source(string_view(text->GetStringPointer(), text->GetStringLength()), entry_point, has_argument(arguments, "-spirv")));
                for (size_t i = 0; i < arguments.size(); i++)
                {
                    // the preprocessor already expanded the defines
                    if (arguments[i] == "-D")
                    {
                        i++;
                        continue;
                    }
                    hash.Add(arguments[i]);
                }
                key = hash.value;
            }

            if (text)
            {
                text->Release();
            }
            if (result)
            {
                result->Release();
            }
            return key;
        }

        IDxcBlob* load_bytecode(const uint64_t key)
        {
            // dxc_utils is thread_local, so cached bytecode blobs can be wrapped in parallel without taking dxc_mutex
            vector<uint8_t> bytecode;
            IDxcBlobEncoding* blob = nullptr;
            if (generated_cache::Load(get_cache_path("dxc", key), key, bytecode) && !bytecode.empty())
            {
                dxc_utils->CreateBlob(bytecode.data(), static_cast<uint32_t>(bytecode.size()), DXC_CP_ACP, &blob);
            }
            return blob;
        }
    }

    IDxcBlob* DirectXShaderCompiler::Compile(const string& source, vector<string>& arguments, const string& name)
    {
        if (!compiler || !dxc_utils)
        {
            lock_guard<mutex> lock(dxc_mutex);
            if (!compiler && FAILED(DxcCreateInstance(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler))))
            {
                SP_LOG_ERROR("Failed to create DirectXShaderCompiler interface");
                return nullptr;
            }
            if (!dxc_utils && FAILED(DxcCreateInstance(CLSID_DxcUtils, IID_PPV_ARGS(&dxc_utils))))
            {
                SP_LOG_ERROR("Failed to create DirectXShaderCompiler utils interface");
                return nullptr;
            }

            // the version is part of every cache key, so all workers must agree on it before their first lookup
            call_once(version_initialization, []
            {
                IDxcVersionInfo2* version = nullptr;
                if (SUCCEEDED(compiler->QueryInterface(IID_PPV_ARGS(&version))))
                {
                    UINT32 major = 0, minor = 0, flags = 0, commits = 0;
                    char* commit = nullptr;
                    if (SUCCEEDED(version->GetVersion(&major, &minor)) && SUCCEEDED(version->GetFlags(&flags)) && SUCCEEDED(version->GetCommitInfo(&commits, &commit)) && commit && *commit)
                    {
                        compiler_version = to_string(major) + ":" + to_string(minor) + ":" + to_string(flags) + ":" + to_string(commits) + ":" + commit;
                    }
                    CoTaskMemFree(commit);
                    version->Release();
                }
                IDxcVersionInfo3* custom_version = nullptr;
                if (SUCCEEDED(compiler->QueryInterface(IID_PPV_ARGS(&custom_version))))
                {
                    char* custom = nullptr;
                    if (SUCCEEDED(custom_version->GetCustomVersionString(&custom)) && custom && !compiler_version.empty())
                    {
                        compiler_version += string(":") + custom;
                    }
                    CoTaskMemFree(custom);
                    custom_version->Release();
                }
            });
        }

        const bool is_spirv  = has_argument(arguments, "-spirv");
        const bool use_cache = !compiler_version.empty();

        // The raw source finds the program without running the preprocessor, the program finds the bytecode. Source already
        // contains every include, and debug information has to follow every edit, so those builds are keyed on the raw source.
        uint64_t source_key  = 0;
        uint64_t program_key = 0;
        if (use_cache)
        {
            generated_cache::Hash hash = create_hash("shader_source_v1");
            hash.Add(source);
            for (const string& argument : arguments)
            {
                hash.Add(argument);
            }
            source_key = hash.value;

            vector<uint64_t> cached_key;
            if (has_argument(arguments, "-Zi"))
            {
                program_key = source_key;
            }
            else if (generated_cache::Load(get_cache_path("source", source_key), source_key, cached_key) && cached_key.size() == 1)
            {
                program_key = cached_key[0];
            }
            else
            {
                unique_lock<mutex> lock(dxc_mutex, defer_lock);
                if (is_spirv)
                {
                    lock.lock();
                }
                program_key = create_program_key(source, arguments);
                if (program_key != 0)
                {
                    cached_key = { program_key };
                    generated_cache::Save(get_cache_path("source", source_key), source_key, cached_key);
                }
            }

            if (program_key != 0)
            {
                if (IDxcBlob* cached = load_bytecode(program_key))
                {
                    return cached;
                }
            }
        }

        string variant;
        for (size_t i = 0; i + 1 < arguments.size(); ++i)
        {
            if (arguments[i] == "-T" || arguments[i] == "-E" || arguments[i] == "-D")
            {
                variant += (variant.empty() ? "" : ", ") + arguments[i + 1];
            }
        }

        IDxcBlob* shader      = nullptr;
        float compile_time_ms = 0.0f;
        {
            unique_lock<mutex> lock(dxc_mutex, defer_lock);
            if (is_spirv)
            {
                lock.lock();
            }

            const Stopwatch compile_timer;
            IDxcResult* dxc_result = run_dxc(source, arguments);
            compile_time_ms        = compile_timer.GetElapsedTimeMs();
            if (!dxc_result || !log_diagnostics(dxc_result))
            {
                SP_LOG_ERROR("Shader '%s' (%s) compilation failed after %.2f ms", name.c_str(), variant.c_str(), compile_time_ms);
            }
            else
            {
                dxc_result->GetResult(&shader);
            }

            if (dxc_result)
            {
                dxc_result->Release();
            }
        }

        if (!shader)
        {
            return nullptr;
        }

        // progress is on screen, only the outliers worth optimizing are logged
        if (compile_time_ms >= 1000.0f)
        {
            SP_LOG_INFO("Compiled shader '%s' (%s) in %.2f ms", name.c_str(), variant.c_str(), compile_time_ms);
        }

        if (program_key != 0)
        {
            const auto* bytes = static_cast<const uint8_t*>(shader->GetBufferPointer());
            const vector<uint8_t> bytecode(bytes, bytes + shader->GetBufferSize());
            generated_cache::Save(get_cache_path("dxc", program_key), program_key, bytecode);
        }
        return shader;
    }
}
