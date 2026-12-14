/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ==================
#include "pch.h"
#include "ResourceCache.h"
#include "IconAtlas.h"
#include "../rhi/RHI_Texture.h"
#include "../rendering/Renderer.h"
#include "../core/Window.h"
#include "../core/ThreadPool.h"
#include "../core/GameManifest.h"
#include "../file_system/FileSystem.h"
#include <unordered_map>
#include <algorithm>
#include <vector>
#include <utility>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <cctype>
#include <filesystem>
SP_WARNINGS_OFF
#include "../io/pugixml.hpp"
#include <SDL3/SDL_platform.h>
SP_WARNINGS_ON
//=============================

//= NAMESPACES ================
using namespace std;
using namespace spartan::math;
//=============================

namespace spartan
{
    namespace
    {
        array<string, 6> m_standard_resource_directories;
        char m_project_directory[256] = {};
        vector<shared_ptr<IResource>> m_resources;
        unordered_map<string, shared_ptr<IResource>> m_resources_by_path;
        unordered_map<string, string> material_name_claims;
        recursive_mutex m_mutex;
        atomic<bool> shutting_down = false;
        // default on, running stale shaders out of binaries while editing the source tree is silent
        // and costs hours, a shipped build finds no source tree and falls back with one warning
        bool use_root_shader_directory = true;
        bool root_shader_directory_resolved = false;
        string root_shader_directory;

        string resource_path_key(const string& path)
        {
            string key =
                filesystem::path(path).lexically_normal().generic_string();
            static const bool is_windows =
                strcmp(SDL_GetPlatform(), "Windows") == 0;
            if (is_windows)
            {
                transform(
                    key.begin(),
                    key.end(),
                    key.begin(),
                    [](const unsigned char character)
                    {
                        return static_cast<char>(tolower(character));
                    }
                );
            }
            return key;
        }

        string resource_key(const IResource& resource)
        {
            const string& path = resource.GetResourceFilePath();
            return resource_path_key(path.empty() ? string("runtime:") + resource.GetResourceTypeCstr() + ":" + resource.GetObjectName() : path);
        }
        unordered_map<string, unique_ptr<mutex>> m_in_flight_mutexes;
        mutex m_in_flight_map_mutex;

        // walk up from an anchor looking for the repo root (source/core + data/shaders)
        string find_root_shader_directory_from(const string& anchor)
        {
            if (anchor.empty())
            {
                return "";
            }

            string current = filesystem::path(anchor).lexically_normal().generic_string();
            for (uint32_t level = 0; level < 16; level++)
            {
                const string candidate = current + "/data/shaders";
                if (FileSystem::IsDirectory(current + "/source/core") &&
                    FileSystem::IsDirectory(candidate))
                {
                    return candidate;
                }

                const string parent = FileSystem::GetParentDirectory(current);
                if (parent == current)
                {
                    break;
                }
                current = parent;
            }

            return "";
        }

        // exe dir first, cwd second, so vs debugdir and double click behave the same
        string resolve_root_shader_directory()
        {
            const string exe_dir = FileSystem::GetExecutableDirectory();
            string resolved = find_root_shader_directory_from(exe_dir);
            if (!resolved.empty())
            {
                return resolved;
            }

            const string cwd = FileSystem::GetWorkingDirectory();
            if (cwd != exe_dir)
            {
                resolved = find_root_shader_directory_from(cwd);
            }
            return resolved;
        }

        // resolve once, eagerly, so renderer init gets the root path before Settings runs and so a
        // failed walk is logged instead of silently compiling whatever sits in binaries
        void ensure_root_shader_directory_resolved()
        {
            if (!use_root_shader_directory || root_shader_directory_resolved)
            {
                return;
            }

            // a shipped game compiles the shaders it was packaged with, never a source tree it happens to sit in
            if (GameManifest::IsPackaged())
            {
                root_shader_directory_resolved = true;
                return;
            }

            root_shader_directory          = resolve_root_shader_directory();
            root_shader_directory_resolved = true;
            if (root_shader_directory.empty())
            {
                SP_LOG_WARNING(
                    "UseRootShaderDirectory is on but no source tree was found from exe '%s' or cwd '%s', using binaries",
                    FileSystem::GetExecutableDirectory().c_str(),
                    FileSystem::GetWorkingDirectory().c_str()
                );
            }
            else
            {
                SP_LOG_INFO("Using root shader directory: %s", root_shader_directory.c_str());
            }
        }
    }

    void ResourceCache::Initialize()
    {
        // create project directory
        SetProjectDirectory("project/");

        // add engine standard resource directories
        const string data_dir = string(GetDataDirectory()) + "/";
        AddResourceDirectory(ResourceDirectory::Environment, string(m_project_directory) + "environment");
        AddResourceDirectory(ResourceDirectory::Fonts, data_dir + "fonts");
        AddResourceDirectory(ResourceDirectory::Icons, data_dir + "icons");
        AddResourceDirectory(ResourceDirectory::ShaderCompiler, data_dir + "shader_compiler");
        AddResourceDirectory(ResourceDirectory::Shaders, data_dir + "shaders");
        AddResourceDirectory(ResourceDirectory::Textures, data_dir + "textures");

        // the default is on, settings may later flip it, either way the shader path is known here
        ensure_root_shader_directory_resolved();
    }

    void ResourceCache::Shutdown()
    {
        shutting_down.store(true, memory_order_release);

        // clear texture references from materials owned by renderer before destroying cached textures
        // this prevents dangling pointers since those materials outlive ResourceCache resources
        Renderer::ClearMaterialTextureReferences();

        {
            lock_guard<recursive_mutex> guard(m_mutex);
            uint32_t resource_count = static_cast<uint32_t>(m_resources.size());
            m_resources.clear();
            m_resources_by_path.clear();
            material_name_claims.clear();
            if (resource_count != 0)
            {
                SP_LOG_INFO("%d resources have been cleared", resource_count);
            }
        }

        // world reloads call shutdown then load again, reopen the cache for the next load
        shutting_down.store(false, memory_order_release);
    }

    void ResourceCache::LoadDefaultResources()
    {
        Window::PumpEvents();
        IconAtlas::Build();
        Window::PumpEvents();
    }

    void ResourceCache::UnloadDefaultResources()
    {
        IconAtlas::Shutdown();
    }

    shared_ptr<IResource> ResourceCache::GetByName(const string& name, const ResourceType type)
    {
        lock_guard<recursive_mutex> guard(m_mutex);
        for (const shared_ptr<IResource>& resource : m_resources)
        {
            if (!resource)
            {
                continue;
            }

            if ((type == ResourceType::Max || resource->GetResourceType() == type) && name == resource->GetObjectName())
            {
                return resource;
            }
        }

        return nullptr;
    }

    vector<shared_ptr<IResource>> ResourceCache::GetByType(const ResourceType type /*= ResourceType::Unknown*/)
    {
        lock_guard<recursive_mutex> guard(m_mutex);
        vector<shared_ptr<IResource>> resources;
        for (shared_ptr<IResource>& resource : m_resources)
        {
            if (resource->GetResourceType() == type || type == ResourceType::Max)
            {
                resources.emplace_back(resource);
            }
        }
        return resources;
    }

    uint64_t ResourceCache::GetMemoryUsage(ResourceType type /*= Resource_Unknown*/)
    {
        lock_guard<recursive_mutex> guard(m_mutex);
        uint64_t size = 0;
        for (shared_ptr<IResource>& resource : m_resources)
        {
            if (resource->GetResourceType() == type || type == ResourceType::Max)
            {
                if (SpartanObject* object = dynamic_cast<SpartanObject*>(resource.get()))
                {
                    size += object->GetObjectSize();
                }
            }
        }
        return size;
    }

    uint32_t ResourceCache::GetResourceCount(const ResourceType type)
    {
        return static_cast<uint32_t>(GetByType(type).size());
    }

    void ResourceCache::AddResourceDirectory(const ResourceDirectory type, const string& directory)
    {
        m_standard_resource_directories[static_cast<uint32_t>(type)] = directory;
    }

    string ResourceCache::GetResourceDirectory(const ResourceDirectory resource_directory_type)
    {
        string directory = m_standard_resource_directories[static_cast<uint32_t>(resource_directory_type)];
        if (use_root_shader_directory &&
            resource_directory_type == ResourceDirectory::Shaders &&
            !root_shader_directory.empty())
        {
            return root_shader_directory;
        }
        return directory;
    }

    void ResourceCache::SetProjectDirectory(const char* directory)
    {
        if (!FileSystem::Exists(directory))
        {
            FileSystem::CreateDirectory_(directory);
        }

        strcpy_s(m_project_directory, sizeof(m_project_directory), directory);
        m_project_directory[sizeof(m_project_directory) - 1] = '\0'; // ensure null-termination
    }

    string ResourceCache::GetProjectDirectoryAbsolute()
    {
        return FileSystem::GetWorkingDirectory() + "/" + m_project_directory;
    }

    const char* ResourceCache::GetProjectDirectory()
    {
        return m_project_directory;
    }

    const char* ResourceCache::GetDataDirectory()
    {
        if (FileSystem::IsDirectory("data"))
        {
            return "data";
        }
        if (FileSystem::IsDirectory("Data"))
        {
            return "Data";
        }
        return "data";
    }

    vector<shared_ptr<IResource>> ResourceCache::GetResourcesSnapshot()
    {
        lock_guard<recursive_mutex> guard(m_mutex);
        return m_resources;
    }

    bool ResourceCache::IsShuttingDown()
    {
        return shutting_down.load(memory_order_acquire);
    }

    shared_ptr<IResource> ResourceCache::GetByPathInternal(
        const string& path
    )
    {
        lock_guard<recursive_mutex> guard(m_mutex);

        const auto it = m_resources_by_path.find(
            resource_path_key(path)
        );
        return
            it != m_resources_by_path.end() ?
            it->second :
            nullptr;
    }

    shared_ptr<IResource> ResourceCache::CacheInternal(
        const shared_ptr<IResource>& resource
    )
    {
        lock_guard<recursive_mutex> guard(m_mutex);

        const string path = resource_key(*resource);
        const auto it = m_resources_by_path.find(path);
        if (it != m_resources_by_path.end())
        {
            return it->second;
        }

        m_resources.push_back(resource);
        m_resources_by_path.emplace(path, resource);
        return resource;
    }

    void ResourceCache::RemoveInternal(IResource* resource)
    {
        lock_guard<recursive_mutex> guard(m_mutex);
        if (!resource)
        {
            return;
        }

        const auto indexed = m_resources_by_path.find(resource_key(*resource));
        if (indexed != m_resources_by_path.end() && indexed->second.get() == resource)
            m_resources_by_path.erase(indexed);
        m_resources.erase(
            remove_if(
                m_resources.begin(),
                m_resources.end(),
                [resource](const shared_ptr<IResource>& existing)
                {
                    return existing.get() == resource;
                }
            ),
            m_resources.end()
        );
    }

    void ResourceCache::SetResourcePath(IResource& resource, const string& path)
    {
        lock_guard<recursive_mutex> lock(m_mutex);
        const string relative = FileSystem::GetRelativePath(path);
        if (relative == resource.m_resource_file_path)
        {
            SetResourceLabel(resource, FileSystem::GetFileNameWithoutExtensionFromFilePath(relative));
            return;
        }
        const auto old = m_resources_by_path.find(resource_key(resource));
        shared_ptr<IResource> cached = old != m_resources_by_path.end() && old->second.get() == &resource ? old->second : nullptr;
        const string key = resource_path_key(relative.empty() ? string("runtime:") + resource.GetResourceTypeCstr() + ":" : relative);
        const auto existing = m_resources_by_path.find(key);
        if (cached && existing != m_resources_by_path.end() && existing->second != cached)
        {
            SP_LOG_ERROR("Resource path already cached: %s", relative.c_str());
            return;
        }
        if (cached) m_resources_by_path.erase(old);
        resource.m_resource_file_path = relative;
        resource.SpartanObject::SetObjectName(FileSystem::GetFileNameWithoutExtensionFromFilePath(relative));
        if (cached) m_resources_by_path.emplace(resource_key(resource), cached);
    }

    void ResourceCache::SetResourceName(IResource& resource, const string& name)
    {
        lock_guard<recursive_mutex> lock(m_mutex);
        const string file_name = FileSystem::GetFileNameFromFilePath(name);
        string object_name = FileSystem::GetFileNameWithoutExtensionFromFilePath(file_name);
        if (object_name.empty()) object_name = file_name;
        const string directory = resource.GetResourceDirectory();
        if (!directory.empty())
        {
            string extension = FileSystem::GetExtensionFromFilePath(file_name);
            if (extension.empty()) extension = FileSystem::GetExtensionFromFilePath(resource.GetResourceFilePath());
            SetResourcePath(resource, directory + object_name + extension);
            return;
        }
        SetResourceLabel(resource, object_name);
    }

    void ResourceCache::SetResourceLabel(IResource& resource, const string& name)
    {
        lock_guard<recursive_mutex> lock(m_mutex);
        if (resource.GetObjectName() == name) return;
        // A file-backed resource's identity is its path; a label edit must not rename the file.
        if (!resource.GetResourceFilePath().empty())
        {
            resource.SpartanObject::SetObjectName(name);
            return;
        }
        const auto old = m_resources_by_path.find(resource_key(resource));
        shared_ptr<IResource> cached = old != m_resources_by_path.end() && old->second.get() == &resource ? old->second : nullptr;
        const string key = resource_path_key(string("runtime:") + resource.GetResourceTypeCstr() + ":" + name);
        const auto existing = m_resources_by_path.find(key);
        if (cached && existing != m_resources_by_path.end() && existing->second != cached)
        {
            SP_LOG_ERROR("Resource name already cached: %s", name.c_str());
            return;
        }
        if (cached) m_resources_by_path.erase(old);
        resource.SpartanObject::SetObjectName(name);
        if (cached) m_resources_by_path.emplace(key, cached);
    }

    bool ResourceCache::ReserveMaterialName(const string& name, const string& path)
    {
        lock_guard<recursive_mutex> lock(m_mutex);
        const string key = resource_path_key(FileSystem::GetRelativePath(path));
        if (auto existing = GetByName<Material>(name); existing && resource_key(*existing) != key) return false;
        const auto [it, inserted] = material_name_claims.emplace(name, key);
        return inserted || it->second == key;
    }
    void ResourceCache::EnsureTextureData(RHI_Texture& texture)
    {
        const string path = texture.GetResourceFilePath();
        lock_guard<mutex> guard(GetInFlightMutex(path));
        if (!texture.HasData()) texture.LoadFromFile(path);
    }

    mutex& ResourceCache::GetInFlightMutex(const string& path)
    {
        lock_guard<mutex> lock(m_in_flight_map_mutex);
        const string key = resource_path_key(path);
        auto it = m_in_flight_mutexes.find(key);
        if (it == m_in_flight_mutexes.end())
        {
            it = m_in_flight_mutexes.emplace(
                key,
                make_unique<mutex>()
            ).first;
        }
        return *it->second;
    }

    bool ResourceCache::GetUseRootShaderDirectory()
    {
        return use_root_shader_directory;
    }

    void ResourceCache::SetUseRootShaderDirectory(const bool _use_root_shader_directory)
    {
        if (use_root_shader_directory != _use_root_shader_directory)
        {
            root_shader_directory.clear();
            root_shader_directory_resolved = false;
        }
        use_root_shader_directory = _use_root_shader_directory;
        ensure_root_shader_directory_resolved();
    }

    const Icon& ResourceCache::GetIcon(IconType type)
    {
        return IconAtlas::Get(type);
    }

    // gui icon atlas, defined here so it lives in an existing translation unit
    namespace
    {
        shared_ptr<RHI_Texture>       atlas_texture;
        unordered_map<IconType, Icon> atlas_icons;
        Icon                          atlas_fallback;

        constexpr uint32_t atlas_width = 1024; // fixed width, height grows to fit
        constexpr uint32_t atlas_pad   = 2;    // gutter between icons to avoid bilinear bleeding

        // a decoded source icon waiting to be packed
        struct source_icon
        {
            IconType        type   = IconType::Undefined;
            uint32_t        width  = 0;
            uint32_t        height = 0;
            vector<uint8_t> rgba; // tightly packed rgba8
            uint32_t        x      = 0;
            uint32_t        y      = 0;
        };

        vector<source_icon> decoded_sources;

        // single source of truth, icon type to source file
        const vector<pair<IconType, string>>& icon_table()
        {
            static const vector<pair<IconType, string>> table =
            {
                { IconType::Console,       "icons/console.png"          },
                { IconType::File,          "icons/file.png"             },
                { IconType::Folder,        "icons/folder.png"           },
                { IconType::Model,         "icons/model.png"            },
                { IconType::World,         "icons/world.png"            },
                { IconType::Material,      "icons/material.png"         },
                { IconType::Shader,        "icons/shader.png"           },
                { IconType::Xml,           "icons/xml.png"              },
                { IconType::Dll,           "icons/dll.png"              },
                { IconType::Txt,           "icons/txt.png"              },
                { IconType::Ini,           "icons/ini.png"              },
                { IconType::Exe,           "icons/exe.png"              },
                { IconType::Font,          "icons/font.png"             },
                { IconType::Screenshot,    "icons/screenshot.png"       },
                { IconType::Gear,          "icons/gear.png"             },
                { IconType::Play,          "icons/play.png"             },
                { IconType::Pause,         "icons/pause.png"            },
                { IconType::Profiler,      "icons/timer.png"            },
                { IconType::ResourceCache, "icons/resource_viewer.png"  },
                { IconType::RenderDoc,     "icons/renderdoc.png"        },
                { IconType::Texture,       "icons/texture.png"          },
                { IconType::Minimize,      "icons/window_minimise.png"  },
                { IconType::Maximize,      "icons/window_maximise.png"  },
                { IconType::X,             "icons/window_close.png"     },
                { IconType::Entity,        "icons/entity.png"           },
                { IconType::Hybrid,        "icons/hybrid.png"           },
                { IconType::Audio,         "icons/audio.png"            },
                { IconType::Terrain,       "icons/terrain.png"          },
                { IconType::Light,         "icons/light.png"            },
                { IconType::Camera,        "icons/camera.png"           },
                { IconType::Particle,      "icons/particle.png"         },
                { IconType::Physics,       "icons/physics.png"          },
                { IconType::Volume,        "icons/volume.png"           },
                { IconType::Script,        "icons/script.png"           },
                { IconType::Spline,        "icons/spline.png"           },
                { IconType::SplineFollower,"icons/spline_follower.png"  },
                { IconType::SkidMarks,     "icons/skid_marks.png"       },
                { IconType::Water,         "icons/water.png"            },
                { IconType::Traffic,       "icons/traffic.png"          },
                { IconType::Pedestrians,   "icons/pedestrians.png"      },
                { IconType::SpawnPoint,    "icons/spawn_point.png"      },
                { IconType::CarReset,      "icons/car_reset.png"        },
                { IconType::Text3D,        "icons/text_3d.png"          },
                { IconType::Animator,      "icons/animator.png"         },
                { IconType::Ragdoll,       "icons/ragdoll.png"          },
                { IconType::Compressed,    "icons/compressed.png"       },
                { IconType::ArrowLeft,     "icons/arrow_left.png"       },
                { IconType::ArrowRight,    "icons/arrow_right.png"      },
                { IconType::ArrowUp,       "icons/arrow_up.png"         },
                { IconType::Refresh,       "icons/refresh.png"          },
                { IconType::Logo,          "logo.ico"                   },
                { IconType::Mcp,           "icons/mcp.png"              },
                { IconType::Snap,          "icons/snap.png"             },
                { IconType::Memory,        "icons/memory.png"           },
                { IconType::LightDirectional, "icons/light_directional.png" },
                { IconType::LightPoint,    "icons/light_point.png"      },
                { IconType::LightSpot,     "icons/light_spot.png"       },
                { IconType::Sequencer,     "icons/sequencer.png"        },
                { IconType::Tree,          "icons/tree.png"             }
            };
            return table;
        }

        // decodes an image file to rgba8 cpu pixels without uploading it to the gpu
        bool load_icon_pixels(const string& path, source_icon& out)
        {
            if (!FileSystem::Exists(path))
            {
                SP_LOG_WARNING("icon atlas: \"%s\" doesn't exist", path.c_str());
                return false;
            }

            RHI_Texture atlas;
            atlas.SetFlags(RHI_Texture_Srv | RHI_Texture_DeferUpload); // defer skips the auto gpu upload, we only want cpu bytes
            atlas.LoadFromFile(path);

            const uint32_t width    = atlas.GetWidth();
            const uint32_t height   = atlas.GetHeight();
            const uint32_t channels = atlas.GetChannelCount();
            if (width == 0 || height == 0 || !atlas.HasData() || atlas.GetBytesPerChannel() != 1)
            {
                SP_LOG_WARNING("icon atlas: \"%s\" has an unsupported pixel layout", path.c_str());
                return false;
            }

            RHI_Texture_Mip* mip = atlas.GetMip(0, 0);
            if (!mip)
            {
                return false;
            }

            const uint8_t* src = reinterpret_cast<const uint8_t*>(mip->bytes.data());
            out.width          = width;
            out.height         = height;
            out.rgba.resize(static_cast<size_t>(width) * height * 4);

            const uint32_t pixel_count = width * height;
            for (uint32_t i = 0; i < pixel_count; i++)
            {
                uint8_t r = 0, g = 0, b = 0, a = 255;
                if (channels >= 4)
                {
                    r = src[i * channels + 0];
                    g = src[i * channels + 1];
                    b = src[i * channels + 2];
                    a = src[i * channels + 3];
                }
                else if (channels == 3)
                {
                    r = src[i * channels + 0];
                    g = src[i * channels + 1];
                    b = src[i * channels + 2];
                }
                else // grayscale
                {
                    r = g = b = src[i * channels + 0];
                }

                out.rgba[i * 4 + 0] = r;
                out.rgba[i * 4 + 1] = g;
                out.rgba[i * 4 + 2] = b;
                out.rgba[i * 4 + 3] = a;
            }

            return true;
        }
    }

    void IconAtlas::DecodeSources()
    {
        decoded_sources.clear();

        const vector<string> logo_dirs = { FileSystem::GetExecutableDirectory() + "/data/" };
        const vector<string> data_dirs =
        {
            string(ResourceCache::GetDataDirectory()) + "/",
            "data/",
            "Data/",
            "../data/",
            "../Data/"
        };

        const vector<pair<IconType, string>>& table = icon_table();
        const uint32_t count = static_cast<uint32_t>(table.size());
        vector<source_icon> slots(count);

        ThreadPool::ParallelLoop([&](uint32_t start, uint32_t end)
        {
            for (uint32_t i = start; i < end; i++)
            {
                source_icon icon;
                icon.type = table[i].first;

                string file_path;
                for (const string& data_dir : icon.type == IconType::Logo ? logo_dirs : data_dirs)
                {
                    const string candidate = data_dir + table[i].second;
                    if (FileSystem::Exists(candidate))
                    {
                        file_path = candidate;
                        break;
                    }
                }

                if (!file_path.empty() && load_icon_pixels(file_path, icon))
                {
                    slots[i] = move(icon);
                }
            }
        }, count);

        decoded_sources.reserve(count);
        for (source_icon& icon : slots)
        {
            if (!icon.rgba.empty())
            {
                decoded_sources.push_back(move(icon));
            }
        }
    }

    void IconAtlas::Build()
    {
        // take ownership of any pre-decoded sources before clearing atlas state
        vector<source_icon> sources = move(decoded_sources);
        decoded_sources.clear();

        atlas_icons.clear();
        atlas_fallback = Icon();
        atlas_texture.reset();

        if (sources.empty())
        {
            DecodeSources();
            sources = move(decoded_sources);
            decoded_sources.clear();
        }

        if (sources.empty())
        {
            SP_LOG_ERROR("icon atlas: no icons were loaded");
            return;
        }

        // shelf pack, tallest first for tighter rows
        sort(sources.begin(), sources.end(), [](const source_icon& a, const source_icon& b)
        {
            return a.height > b.height;
        });

        uint32_t cursor_x     = atlas_pad;
        uint32_t cursor_y     = atlas_pad;
        uint32_t shelf_height = 0;
        for (source_icon& icon : sources)
        {
            if (cursor_x + icon.width + atlas_pad > atlas_width)
            {
                cursor_x     = atlas_pad;
                cursor_y    += shelf_height + atlas_pad;
                shelf_height = 0;
            }

            icon.x       = cursor_x;
            icon.y       = cursor_y;
            cursor_x    += icon.width + atlas_pad;
            shelf_height = max(shelf_height, icon.height);
        }
        const uint32_t atlas_height = cursor_y + shelf_height + atlas_pad;

        // blit into a transparent rgba8 buffer
        vector<byte> pixels(static_cast<size_t>(atlas_width) * atlas_height * 4, byte{0});
        for (const source_icon& icon : sources)
        {
            for (uint32_t row = 0; row < icon.height; row++)
            {
                byte* dst        = pixels.data() + (static_cast<size_t>(icon.y + row) * atlas_width + icon.x) * 4;
                const uint8_t* s = icon.rgba.data() + static_cast<size_t>(row) * icon.width * 4;
                memcpy(dst, s, static_cast<size_t>(icon.width) * 4);
            }
        }

        // upload the packed atlas as a single gpu texture
        vector<RHI_Texture_Slice> slices;
        slices.emplace_back().mips.emplace_back().bytes = move(pixels);
        atlas_texture = make_shared<RHI_Texture>(
            RHI_Texture_Type::Type2D, atlas_width, atlas_height, 1, 1,
            RHI_Format::R8G8B8A8_Unorm, RHI_Texture_Srv, "gui_icon_atlas", slices
        );

        // resolve uv rects
        const float inv_w = 1.0f / static_cast<float>(atlas_width);
        const float inv_h = 1.0f / static_cast<float>(atlas_height);
        for (const source_icon& icon : sources)
        {
            Icon entry;
            entry.texture    = atlas_texture.get();
            entry.uv_min     = math::Vector2(icon.x * inv_w, icon.y * inv_h);
            entry.uv_max     = math::Vector2((icon.x + icon.width) * inv_w, (icon.y + icon.height) * inv_h);
            atlas_icons[icon.type] = entry;
        }

        // fallback used when a requested icon is missing
        auto it_file   = atlas_icons.find(IconType::File);
        atlas_fallback = it_file != atlas_icons.end() ? it_file->second : atlas_icons.begin()->second;
    }

    void IconAtlas::Shutdown()
    {
        atlas_icons.clear();
        atlas_fallback = Icon();
        atlas_texture.reset();
        decoded_sources.clear();
    }

    const Icon& IconAtlas::Get(IconType type)
    {
        auto it = atlas_icons.find(type);
        if (it != atlas_icons.end())
        {
            return it->second;
        }

        return atlas_fallback;
    }

    RHI_Texture* IconAtlas::GetTexture()
    {
        return atlas_texture.get();
    }

}
