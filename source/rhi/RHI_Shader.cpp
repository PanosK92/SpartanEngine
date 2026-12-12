/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================
#include "pch.h"
#include <fstream>
#include "RHI_Shader.h"
#include "RHI_InputLayout.h"
#include "RHI_Device.h"
#include "RHI_Compiler.h"
#include "../core/Engine.h"
//=============================

//= NAMESPACES =====
using namespace std;
//==================

namespace
{
    string to_lower(const string& input)
    {
        string result = input;
        transform(result.begin(), result.end(), result.begin(), [](unsigned char c) { return tolower(c); });
        return result;
    }
}

namespace spartan
{
    RHI_Shader::RHI_Shader() : SpartanObject()
    {

    }

    RHI_Shader::~RHI_Shader()
    {
        if (m_compile_task.valid())
        {
            m_compile_task.wait();
        }
        if (m_optimize_task.valid())
        {
            m_optimize_task.wait();
        }
    }

    void RHI_Shader::OwnResource()
    {
        m_resource_owner = shared_ptr<void>(m_rhi_resource, [](void* resource)
        {
            if (resource)
                RHI_Device::DeletionQueueAdd(RHI_Resource_Type::Shader, resource);
        });
    }

    shared_ptr<RHI_Shader> RHI_Shader::CreateSnapshot() const
    {
        SP_ASSERT(IsCompiled());
        auto snapshot = make_shared<RHI_Shader>();
        snapshot->m_resource_owner = m_resource_owner;
        snapshot->m_rhi_resource = m_rhi_resource;
        snapshot->m_object_size = m_object_size;
        snapshot->m_shader_type = m_shader_type;
        snapshot->m_vertex_type = m_vertex_type;
        snapshot->m_input_layout = m_input_layout;
        snapshot->m_descriptors = m_descriptors;
        snapshot->m_hash = m_hash;
        snapshot->m_is_fast_pass = m_is_fast_pass;
        snapshot->m_compilation_state = RHI_ShaderCompilationState::Succeeded;
        return snapshot;
    }

    void RHI_Shader::CompileSync(const RHI_Shader_Type shader_type, const string& file_path, const RHI_Vertex_Type vertex_type, bool allow_fast_pass)
    {
        m_input_layout = nullptr;
        m_descriptors.clear();

        m_shader_type = shader_type;
        m_vertex_type = vertex_type;
        if (m_shader_type == RHI_Shader_Type::Vertex)
        {
            m_input_layout = make_shared<RHI_InputLayout>();
        }

        m_object_name = FileSystem::GetFileNameWithoutExtensionFromFilePath(file_path);
        m_file_path   = file_path;

        // load
        LoadFromDrive(file_path);

        // Source identity is the fallback for backends without compiled bytecode.
        // Loading editor text alone must never change a live module's key.
        {
            hash<string> hasher;
            m_hash = 0;
            m_hash = rhi_hash_combine(m_hash, static_cast<uint64_t>(hasher(m_preprocessed_source)));
            for (const auto& it : m_defines)
            {
                m_hash = rhi_hash_combine(m_hash, static_cast<uint64_t>(hasher(it.first)));
                m_hash = rhi_hash_combine(m_hash, static_cast<uint64_t>(hasher(it.second)));
            }
        }

        // compile
        m_compilation_state = RHI_ShaderCompilationState::Compiling;
        m_allow_fast_pass   = allow_fast_pass;
        m_is_fast_pass      = false;
        void* resource      = RHI_Compile();
        m_rhi_resource      = resource;
        OwnResource();
        if (m_rhi_resource && m_is_fast_pass)
        {
            // salt fast-pass (-Od) bytecode hash so PSOs automatically rebuild once pass 2 swaps in
            m_hash = rhi_hash_combine(m_hash, 0xFA57FA57ULL);
        }
        m_compilation_state = m_rhi_resource ? RHI_ShaderCompilationState::Succeeded : RHI_ShaderCompilationState::Failed;

        // log failure
        if (m_compilation_state != RHI_ShaderCompilationState::Succeeded)
        {
            string defines_str;
            for (const auto& define : m_defines)
            {
                if (!defines_str.empty())
                {
                    defines_str += ", ";
                }

                defines_str += define.first + " = " + define.second;
            }

            if (defines_str.empty())
            {
                SP_LOG_ERROR("Failed to compile shader \"%s\".", m_object_name.c_str());
            }
            else
            {
                SP_LOG_ERROR("Failed to compile shader \"%s\" with definitions \"%s\".", m_object_name.c_str(), defines_str.c_str());
            }
        }
    }

    void RHI_Shader::QueueOptimizationPass()
    {
        if (m_reloading.exchange(true))
        {
            return;
        }

        shared_ptr<RHI_Shader> staged = make_shared<RHI_Shader>();
        staged->m_defines             = m_defines;
        const RHI_Shader_Type type    = m_shader_type;
        const string path             = m_file_path;
        const RHI_Vertex_Type vtype   = m_vertex_type;

        m_optimize_task = RHI_Compiler::Shaders().SubmitBackground([this, staged, type, path, vtype]()
        {
            // pass 2 compiles with full optimization and writes the result to the disk cache
            staged->CompileSync(type, path, vtype, false);
            m_reload       = staged;
            m_reload_ready = true;
        });
    }

    void RHI_Shader::Compile(const RHI_Shader_Type shader_type, const string& file_path, bool async, const RHI_Vertex_Type vertex_type)
    {
        if (m_compilation_state == RHI_ShaderCompilationState::Compiling)
            return;

        if (!FileSystem::IsFile(file_path))
        {
            SP_LOG_ERROR("\"%s\" doesn't exist.", file_path.c_str());
            return;
        }

        // A preview RT library would trigger another expensive state object build.
        const bool ray_library = shader_type == RHI_Shader_Type::RayGeneration || shader_type == RHI_Shader_Type::RayMiss || shader_type == RHI_Shader_Type::RayHit;
        const bool allow_fast_pass = async && !ray_library && !Engine::HasArgument("--bake-shaders") && !Engine::IsStartupSmokeTest();

        // a live shader must never be seen half compiled: clearing its reflection or changing its hash
        // mid frame caches pipelines built from the old module under the new hash, which then never rebuild
        if (m_compilation_state == RHI_ShaderCompilationState::Succeeded && m_rhi_resource)
        {
            if (m_reloading.exchange(true))
            {
                return;
            }

            shared_ptr<RHI_Shader> staged = make_shared<RHI_Shader>();
            staged->m_defines = m_defines;
            auto reload = [this, staged, shader_type, file_path, vertex_type]()
            {
                // The current pipeline remains usable. Publish only the final module.
                staged->CompileSync(shader_type, file_path, vertex_type, false);
                m_reload       = staged;
                m_reload_ready = true;
            };

            if (async)
            {
                m_compile_task = RHI_Compiler::Shaders().Submit(move(reload));
            }
            else
            {
                reload();
            }
            return;
        }

        // compile
        {
            m_compilation_state = RHI_ShaderCompilationState::Compiling;
            m_shader_type       = shader_type;
            m_vertex_type       = vertex_type;
            m_object_name       = FileSystem::GetFileNameWithoutExtensionFromFilePath(file_path);
            m_file_path         = file_path;

            // resolving the includes is part of the job, done serially it dominated startup
            auto compile = [this, shader_type, file_path, vertex_type, allow_fast_pass]()
            {
                CompileSync(shader_type, file_path, vertex_type, allow_fast_pass);

                if (m_compilation_state == RHI_ShaderCompilationState::Succeeded && m_is_fast_pass)
                {
                    QueueOptimizationPass();
                }
            };

            if (async)
            {
                m_compile_task = RHI_Compiler::Shaders().Submit(move(compile));
            }
            else
            {
                compile();
            }
        }
    }

    void RHI_Shader::ApplyReload()
    {
        if (!m_reload_ready)
        {
            return;
        }

        shared_ptr<RHI_Shader> staged = move(m_reload);
        m_reload_ready  = false;
        m_reload_failed = !staged->IsCompiled();

        // the sources always follow the disk, so a failed reload is not retried until the file changes again
        m_names               = move(staged->m_names);
        m_file_paths          = move(staged->m_file_paths);
        m_sources             = move(staged->m_sources);
        m_file_paths_multiple = move(staged->m_file_paths_multiple);

        // a failed reload keeps serving the last good module
        if (!m_reload_failed)
        {
            m_resource_owner       = move(staged->m_resource_owner);
            m_rhi_resource          = staged->m_rhi_resource;
            staged->m_rhi_resource  = nullptr;
            // d3d12 psos read the bytecode length from here, a stale size makes every reloaded pso invalid
            m_object_size           = staged->m_object_size;
            m_descriptors           = move(staged->m_descriptors);
            m_descriptor_lookup.clear();
            m_descriptor_lookup_hash = 0;
            m_input_layout          = move(staged->m_input_layout);
            m_preprocessed_source   = move(staged->m_preprocessed_source);
            m_hash                  = staged->m_hash;
            m_is_fast_pass          = staged->m_is_fast_pass;
        }

        m_reloading = false;
    }

    void RHI_Shader::PreprocessIncludeDirectives(const string& file_path, set<string>& processed_files)
    {
        const string include_prefix = "#include \"";
    
        // nrmalize file path to lowercase for case-insensitive tracking
        string file_path_lower = to_lower(file_path);
    
        // skip if already processed (prevents circular includes)
        if (processed_files.count(file_path_lower) > 0)
        {
            return;
        }
        processed_files.insert(file_path_lower);
    
        // try opening the file with the exact path
        ifstream file_stream(file_path);
        string resolved_path = file_path;
    
        // if exact path fails, attempt case-insensitive lookup
        if (!file_stream.is_open())
        {
            string directory         = FileSystem::GetDirectoryFromFilePath(file_path);
            string filename          = FileSystem::GetFileNameFromFilePath(file_path);
            string filename_lower    = to_lower(filename);
            vector<string> dir_files = FileSystem::GetFilesInDirectory(directory);

            for (const string& candidate : dir_files)
            {
                if (to_lower(candidate) == filename_lower)
                {
                    resolved_path = directory + candidate;
                    file_stream.open(resolved_path);
                    if (file_stream.is_open())
                    {
                        break;
                    }
                }
            }
    
            if (!file_stream.is_open())
            {
                SP_LOG_ERROR("Failed to locate include file: %s", file_path.c_str());
                return;
            }
        }
    
        // read the entire file into a string
        stringstream file_content;
        file_content << file_stream.rdbuf();
        string source = file_content.str();
        file_stream.close();
    
        // process the file line by line
        istringstream line_stream(source);
        string line;
        while (getline(line_stream, line))
        {
            // windows text streams drop the carriage return, other platforms keep it, the source has to hash the same everywhere
            if (!line.empty() && line.back() == '\r')
            {
                line.pop_back();
            }

            // check for #include directive
            size_t include_start = line.find(include_prefix);
            if (include_start != string::npos)
            {
                size_t quote_start = include_start + include_prefix.length();
                size_t quote_end = line.find("\"", quote_start);
                if (quote_end != string::npos)
                {
                    string include_name = line.substr(quote_start, quote_end - quote_start);
                    string include_path = FileSystem::GetDirectoryFromFilePath(resolved_path) + include_name;
    
                    // recursively process the included file
                    PreprocessIncludeDirectives(include_path, processed_files);
                }
                else
                {
                    SP_LOG_ERROR("Malformed #include in %s: %s", resolved_path.c_str(), line.c_str());
                }
            }
            else
            {
                // append non-include lines to the preprocessed source
                m_preprocessed_source += line + "\n";
            }
        }
    
        // store metadata for debugging or inspection
        m_names.push_back(FileSystem::GetFileNameFromFilePath(resolved_path));
        m_file_paths.push_back(resolved_path);
        m_sources.push_back(source);
    }

    void RHI_Shader::LoadFromDrive(const string& file_path)
    {
        // initialize a couple of things
        m_object_name = FileSystem::GetFileNameWithoutExtensionFromFilePath(file_path);
        m_file_path   = file_path;
        m_preprocessed_source.clear();
        m_names.clear();
        m_file_paths.clear();
        m_sources.clear();
        m_file_paths_multiple.clear();

        // construct the source by recursively processing all include directives, starting from the actual file path.
        set<string> processed_files;
        PreprocessIncludeDirectives(file_path, processed_files);

        // reverse the vectors so they have the main shader before the subsequent include directives.
        // this also helps with the editor's shader editor where you are interested more in the first source.
        reverse(m_names.begin(), m_names.end());
        reverse(m_file_paths.begin(), m_file_paths.end());
        reverse(m_sources.begin(), m_sources.end());
    }

    void RHI_Shader::SetSource(const uint32_t index, const string& source)
    {
        if (index >= m_sources.size())
        {
            SP_LOG_ERROR("No source with index %d exists.", index);
            return;
        }

        m_sources[index] = source;
    }

    uint32_t RHI_Shader::GetVertexSize() const
    {
        return m_input_layout->GetVertexSize();
    }

    bool RHI_Shader::FindDescriptor(const char* name, uint32_t& slot, RHI_Descriptor_Type& type) const
    {
        if (!name || m_descriptors.empty())
        {
            return false;
        }

        const uint64_t expected_hash = m_hash != 0 ? m_hash : 1ull;
        if (m_descriptor_lookup_hash != expected_hash)
        {
            m_descriptor_lookup.clear();
            m_descriptor_lookup.reserve(m_descriptors.size());
            for (const RHI_Descriptor& descriptor : m_descriptors)
            {
                if (descriptor.IsBindless())
                {
                    continue;
                }

                uint32_t unshifted = descriptor.slot;
                switch (descriptor.type)
                {
                case RHI_Descriptor_Type::Image:
                case RHI_Descriptor_Type::AccelerationStructure:
                    unshifted = descriptor.slot - rhi_shader_register_shift_t;
                    break;
                case RHI_Descriptor_Type::TextureStorage:
                    unshifted = descriptor.slot - rhi_shader_register_shift_u;
                    break;
                case RHI_Descriptor_Type::ConstantBuffer:
                    unshifted = descriptor.slot - rhi_shader_register_shift_b;
                    break;
                case RHI_Descriptor_Type::StructuredBuffer:
                    unshifted = descriptor.slot >= rhi_shader_register_shift_t
                        ? (descriptor.slot - rhi_shader_register_shift_t)
                        : (descriptor.slot - rhi_shader_register_shift_u);
                    break;
                default:
                    break;
                }

                m_descriptor_lookup.emplace(std::string_view(descriptor.name), std::make_pair(unshifted, descriptor.type));
            }
            m_descriptor_lookup_hash = expected_hash;
        }

        auto it = m_descriptor_lookup.find(std::string_view(name));
        if (it == m_descriptor_lookup.end())
        {
            return false;
        }

        slot = it->second.first;
        type = it->second.second;
        return true;
    }

    const char* RHI_Shader::GetEntryPoint() const
    {
        switch (m_shader_type)
        {
            case RHI_Shader_Type::Vertex:        return "main_vs";
            case RHI_Shader_Type::Hull:          return "main_hs";
            case RHI_Shader_Type::Domain:        return "main_ds";
            case RHI_Shader_Type::Pixel:         return "main_ps";
            case RHI_Shader_Type::Compute:       return "main_cs";
            case RHI_Shader_Type::MeshShader:          return "main_ms";
            case RHI_Shader_Type::RayGeneration: return "ray_gen";
            case RHI_Shader_Type::RayMiss:       return "miss";
            case RHI_Shader_Type::RayHit:        return "closest_hit";
            default: return nullptr;
        }
    }
    
    const char* RHI_Shader::GetTargetProfile() const
    {
        switch (m_shader_type)
        {
            case RHI_Shader_Type::Vertex:        return "vs_6_8";
            case RHI_Shader_Type::Hull:          return "hs_6_8";
            case RHI_Shader_Type::Domain:        return "ds_6_8";
            case RHI_Shader_Type::Pixel:         return "ps_6_8";
            case RHI_Shader_Type::Compute:       return "cs_6_8";
            case RHI_Shader_Type::MeshShader:          return "ms_6_8";
            case RHI_Shader_Type::RayGeneration:
            case RHI_Shader_Type::RayMiss:
            case RHI_Shader_Type::RayHit:        return "lib_6_8";
            default: return nullptr;
        }
    }
}
