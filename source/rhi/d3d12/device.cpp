/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =====================
#include "pch.h"
#include "../compiler.h"
#include "../implementation.h"
#include "../device.h"
#include "../pipeline.h"
#include "../buffer.h"
#include "../texture.h"
#include "../command_list.h"
#include "../acceleration_structure.h"
#include "../../memory/gpu_memory.h"
#include "../../core/engine.h"
#include "../sampler.h"
#include <wrl/client.h>
#include "../queue.h"
#include "../../rendering/render_thread.h"
#include "internal.h"
#include <unordered_map>
#include <mutex>
#include <atomic>
#include <vector>
#include "../../geometry/generated_cache.h"
//================================

// pix3blob marker encoding constants, hard-coded so we don't need the winpixeventruntime header pack
// PIX, Renderdoc and the d3d12 debug layer all accept these via ID3D12GraphicsCommandList::BeginEvent etc.
#ifndef PIX_EVENT_ANSI_VERSION
#define PIX_EVENT_ANSI_VERSION 1
#endif
#ifndef PIX_COLOR
#define PIX_COLOR(r, g, b) static_cast<UINT64>(0xff000000u | (static_cast<UINT32>(r) << 16) | (static_cast<UINT32>(g) << 8) | static_cast<UINT32>(b))
#endif

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    namespace validation
    {
        ID3D12InfoQueue*  info_queue      = nullptr;
        ID3D12InfoQueue1* info_queue1     = nullptr;
        DWORD             callback_cookie = 0;

        void load_debug_runtime()
        {
            // preload from the executable directory before dxgi/d3d12 probe the system installation.
            // keep this module loaded until process exit: the debug layer can use it during teardown.
            static HMODULE dxgi_debug = nullptr;
            if (dxgi_debug)
                return;

            wchar_t executable_path[32768];
            const DWORD length = GetModuleFileNameW(nullptr, executable_path, _countof(executable_path));
            if (length == 0 || length >= _countof(executable_path))
            {
                SP_LOG_WARNING("Could not resolve the executable path for local DXGI debug services");
                return;
            }

            const wstring path = wstring(executable_path).substr(0, wstring(executable_path).find_last_of(L"\\/") + 1) + L"dxgidebug.dll";
            dxgi_debug = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (dxgi_debug)
            {
                SP_LOG_INFO("Loaded app-local DXGI debug services");
            }
            else
            {
                SP_LOG_WARNING("Could not load app-local dxgidebug.dll (error %lu), trying system debug services", GetLastError());
            }
        }

        static void __stdcall message_callback(
            D3D12_MESSAGE_CATEGORY,
            D3D12_MESSAGE_SEVERITY severity,
            D3D12_MESSAGE_ID,
            LPCSTR description,
            void*)
        {
            switch (severity)
            {
                case D3D12_MESSAGE_SEVERITY_CORRUPTION:
                case D3D12_MESSAGE_SEVERITY_ERROR:
                    SP_LOG_ERROR("D3D12: %s", description);
                    break;
                case D3D12_MESSAGE_SEVERITY_WARNING:
                    SP_LOG_WARNING("D3D12: %s", description);
                    break;
                case D3D12_MESSAGE_SEVERITY_INFO:
                case D3D12_MESSAGE_SEVERITY_MESSAGE:
                default:
                    SP_LOG_INFO("D3D12: %s", description);
                    break;
            }
        }

        void initialize()
        {
            if (!cvar_debug_validation_layer.GetValue() && !cvar_debug_gpu_assisted_validation.GetValue())
            {
                return;
            }

            if (!d3d12_utility::error::check(RHI_Context::device->QueryInterface(IID_PPV_ARGS(&info_queue))))
            {
                return;
            }

            const BOOL break_on_error = IsDebuggerPresent() ? TRUE : FALSE;
            info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, break_on_error);
            info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR,      break_on_error);
            info_queue->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING,    FALSE);

            // suppress noisy or false-positive ids that aren't actionable
            D3D12_MESSAGE_ID deny_ids[] =
            {
                D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE,
                D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE,
                D3D12_MESSAGE_ID_MAP_INVALID_NULLRANGE,
                D3D12_MESSAGE_ID_UNMAP_INVALID_NULLRANGE,
                // imgui emits draws with fully-clipped (zero-area) scissor rects for hidden ui elements,
                // d3d12 correctly draws nothing in that case so the warning is informational only
                D3D12_MESSAGE_ID_DRAW_EMPTY_SCISSOR_RECTANGLE,
            };

            D3D12_INFO_QUEUE_FILTER filter = {};
            filter.DenyList.NumIDs         = static_cast<UINT>(sizeof(deny_ids) / sizeof(deny_ids[0]));
            filter.DenyList.pIDList        = deny_ids;
            info_queue->AddStorageFilterEntries(&filter);

            // prefer a callback (info queue 1) so messages flow into the engine log,
            // fall back to the basic info queue when the runtime doesn't support it
            if (SUCCEEDED(RHI_Context::device->QueryInterface(IID_PPV_ARGS(&info_queue1))))
            {
                if (!d3d12_utility::error::check(info_queue1->RegisterMessageCallback(
                    &message_callback,
                    D3D12_MESSAGE_CALLBACK_FLAG_NONE,
                    nullptr,
                    &callback_cookie)))
                {
                    info_queue1->Release();
                    info_queue1     = nullptr;
                    callback_cookie = 0;
                }
            }

            SP_LOG_INFO("D3D12 info queue active (break-on-error enabled)");
        }

        void destroy()
        {
            if (info_queue1)
            {
                if (callback_cookie != 0)
                {
                    info_queue1->UnregisterMessageCallback(callback_cookie);
                    callback_cookie = 0;
                }
                info_queue1->Release();
                info_queue1 = nullptr;
            }

            if (info_queue)
            {
                info_queue->Release();
                info_queue = nullptr;
            }
        }
    }

    namespace queues
    {
        // raw d3d12 command queues
        ID3D12CommandQueue* graphics = nullptr;
        ID3D12CommandQueue* compute  = nullptr;
        ID3D12CommandQueue* copy     = nullptr;
        ID3D12CommandQueue* present  = nullptr;

        // command allocators (one per queue type)
        ID3D12CommandAllocator* allocator_graphics = nullptr;
        ID3D12CommandAllocator* allocator_compute  = nullptr;
        ID3D12CommandAllocator* allocator_copy     = nullptr;
        ID3D12CommandAllocator* allocator_present  = nullptr;

        // rhi queue wrappers
        array<shared_ptr<RHI_Queue>, static_cast<uint32_t>(RHI_Queue_Type::Max)> regular;

        // per-queue fences for queue-side wait/signal, separate from the rhi sync primitives
        ID3D12Fence* fence_graphics = nullptr;
        ID3D12Fence* fence_compute  = nullptr;
        ID3D12Fence* fence_copy     = nullptr;
        ID3D12Fence* fence_present  = nullptr;
        uint64_t fence_value_graphics = 0;
        uint64_t fence_value_compute  = 0;
        uint64_t fence_value_copy     = 0;
        uint64_t fence_value_present  = 0;

        ID3D12CommandQueue* get_d3d_queue(RHI_Queue_Type type)
        {
            if (type == RHI_Queue_Type::Graphics)
            {
                return graphics;
            }
            if (type == RHI_Queue_Type::Compute)
            {
                return compute;
            }
            if (type == RHI_Queue_Type::Copy)
            {
                return copy;
            }
            if (type == RHI_Queue_Type::Present)
            {
                return present;
            }
            return nullptr;
        }

        ID3D12Fence* get_fence(RHI_Queue_Type type)
        {
            if (type == RHI_Queue_Type::Graphics)
            {
                return fence_graphics;
            }
            if (type == RHI_Queue_Type::Compute)
            {
                return fence_compute;
            }
            if (type == RHI_Queue_Type::Copy)
            {
                return fence_copy;
            }
            if (type == RHI_Queue_Type::Present)
            {
                return fence_present;
            }
            return nullptr;
        }

        uint64_t& get_fence_value(RHI_Queue_Type type)
        {
            if (type == RHI_Queue_Type::Compute)
            {
                return fence_value_compute;
            }
            if (type == RHI_Queue_Type::Copy)
            {
                return fence_value_copy;
            }
            if (type == RHI_Queue_Type::Present)
            {
                return fence_value_present;
            }
            return fence_value_graphics;
        }

        void destroy()
        {
            for (auto& queue : regular)
            {
                queue = nullptr;
            }

            if (fence_graphics) { fence_graphics->Release(); fence_graphics = nullptr; }
            if (fence_compute)  { fence_compute->Release();  fence_compute  = nullptr; }
            if (fence_copy)     { fence_copy->Release();     fence_copy     = nullptr; }
            if (fence_present)  { fence_present->Release();  fence_present  = nullptr; }

            if (allocator_graphics)
            {
                allocator_graphics->Release();
                allocator_graphics = nullptr;
            }

            if (allocator_compute)
            {
                allocator_compute->Release();
                allocator_compute = nullptr;
            }

            if (allocator_copy)
            {
                allocator_copy->Release();
                allocator_copy = nullptr;
            }

            if (allocator_present)
            {
                allocator_present->Release();
                allocator_present = nullptr;
            }
        }
    }

    // deferred resource destruction, gated by submission completion
    namespace deletion
    {
        struct Entry { RHI_Resource_Type type; void* resource; std::shared_ptr<const RHI_PendingWork> completion; };
        std::vector<Entry> queue;
        std::mutex         mutex;

        // per-resource destructor switch, called after the recorded GPU work completes
        void destroy_resource(RHI_Resource_Type type, void* resource);
    }

    // D3D12 borrows the serialized bytes for the library lifetime. Keep its
    // immutable key index separate from additions made by pipeline workers.
    namespace pipeline_library
    {
        ID3D12PipelineLibrary* lib = nullptr;
        std::vector<uint8_t>   cache_bytes;
        std::once_flag         init_flag;
        vector<uint64_t>       disk_keys;
        vector<uint64_t>       new_keys;
        constexpr uint64_t     cache_version = 3;
        // The NVAPI traversal option is baked into PSOs but absent from the D3D12 descriptor.
        const char* cache_path()
        {
            return RHI_Device::Caps().ray_tracing_clusters
                ? "cache/pipeline_cache_d3d12_clusters_v3.bin"
                : "cache/pipeline_cache_d3d12_v3.bin";
        }

        void save()
        {
            if (!lib || new_keys.empty())
                return;

            const SIZE_T size = lib->GetSerializedSize();
            if (size == 0)
            {
                return;
            }

            vector<uint8_t> blob(size);
            if (FAILED(lib->Serialize(blob.data(), size)))
            {
                return;
            }

            disk_keys.insert(disk_keys.end(), new_keys.begin(), new_keys.end());
            sort(disk_keys.begin(), disk_keys.end());
            generated_cache::Save(cache_path(), cache_version, disk_keys, blob);
        }
    }

    bool d3d12_pipeline_library::can_load(uint64_t hash)
    {
        const auto& keys = pipeline_library::disk_keys;
        return binary_search(keys.begin(), keys.end(), hash);
    }

    void d3d12_pipeline_library::record_store(uint64_t hash)
    {
        // Called under the pipeline library's exclusive store lock.
        pipeline_library::new_keys.push_back(hash);
    }

    namespace descriptors
    {
        // heap sizes
        constexpr uint32_t rtv_heap_size            = 512;
        constexpr uint32_t dsv_heap_size            = 256;
        constexpr uint32_t cbv_srv_uav_heap_size    = 1000000;
        constexpr uint32_t sampler_heap_size        = 2048;

        // bindless zone sizes within cbv_srv_uav heap
        constexpr uint32_t bindless_textures_count  = 16384;
        constexpr uint32_t bindless_buffers_count   = 16; // material, light, aabb, draw_data, geometry verts/indices/instances etc.

        // bindless zone sizes within sampler heap
        constexpr uint32_t bindless_samplers_compare_count = 64;
        constexpr uint32_t bindless_samplers_count         = 64;

        constexpr uint32_t bindless_count = bindless_textures_count + bindless_buffers_count;
        constexpr uint32_t sampler_count = bindless_samplers_compare_count + bindless_samplers_count;
        constexpr uint32_t bindless_version_count = 16;
        struct BindlessVersion
        {
            vector<RHI_Work> consumers;
            bool textures_dirty = true;
        };
        uint32_t texture_extent = bindless_textures_count;
        array<BindlessVersion, bindless_version_count> bindless_versions;
        uint32_t bindless_version = UINT32_MAX;
        bool bindless_dirty = true;
        atomic<uint64_t> bindless_revision = 1;
        mutex bindless_mutex;

        // descriptor heaps
        ID3D12DescriptorHeap* heap_rtv         = nullptr;
        ID3D12DescriptorHeap* heap_dsv         = nullptr;
        ID3D12DescriptorHeap* heap_cbv_srv_uav = nullptr;
        ID3D12DescriptorHeap* heap_sampler     = nullptr;

        // non-shader-visible cpu staging heaps for copying descriptors into the visible ring
        ID3D12DescriptorHeap* heap_cbv_srv_uav_cpu = nullptr;
        ID3D12DescriptorHeap* heap_sampler_cpu     = nullptr;

        uint32_t rtv_descriptor_size         = 0;
        uint32_t dsv_descriptor_size         = 0;
        uint32_t cbv_srv_uav_descriptor_size = 0;
        uint32_t sampler_descriptor_size     = 0;

        // current allocation offsets
        atomic<uint32_t> rtv_offset                       = 0;
        atomic<uint32_t> dsv_offset                       = 0;
        atomic<uint32_t> cbv_srv_uav_cpu_offset           = 0; // monotonic, used by static allocations (texture init etc)
        atomic<uint32_t> cbv_srv_uav_cpu_transient_offset = 0; // wraps inside the transient zone, used by per-frame transient views
        atomic<uint32_t> sampler_cpu_offset               = 0;

        // cpu staging heap layout (cbv/srv/uav)
        // [0, cpu_static_size)                            static views (texture/buffer creation)
        // [cpu_static_size, cpu_static_size + cpu_transient_size) transient views (set_texture mip views, set_acceleration_structure, set_buffer_uav)
        constexpr uint32_t cbv_srv_uav_cpu_static_size    = 100000;
        constexpr uint32_t cbv_srv_uav_cpu_transient_size = 200000;
        constexpr uint32_t cbv_srv_uav_cpu_total_size     = cbv_srv_uav_cpu_static_size + cbv_srv_uav_cpu_transient_size + bindless_count;

        // sampler cpu heap free list, populated when samplers are destroyed so the slot can be reused
        std::vector<uint32_t> sampler_free_list;
        std::mutex            sampler_free_list_mutex;
        vector<uint32_t>       cpu_view_free_list;
        mutex                  cpu_view_mutex;

        // zone bases inside the shader-visible heaps
        uint32_t zone_bindless_textures_base   = 0;
        uint32_t zone_bindless_buffers_base    = 0;
        uint32_t zone_ring_base                = 0;
        uint32_t zone_ring_size                = 0;
        atomic<uint32_t> zone_ring_offset      = 0;
        constexpr uint32_t ring_page_size = 4096;
        struct RingPage { uint32_t offset; uint32_t used; };
        unordered_map<ID3D12GraphicsCommandList*, vector<RingPage>> ring_pages;
        vector<uint32_t> ring_free_pages;
        mutex ring_mutex;
        mutex attachment_mutex;
        vector<uint32_t> free_rtvs;
        vector<uint32_t> free_dsvs;

        uint32_t zone_samplers_compare_base    = 0;
        uint32_t zone_samplers_base            = 0;

        // pipeline cache
        unordered_map<uint64_t, shared_ptr<RHI_Pipeline>> pipelines;
        mutex pipeline_mutex;

        void destroy()
        {
            pipelines.clear();
            bindless_versions = {};
            texture_extent = bindless_textures_count;
            bindless_version = UINT32_MAX;
            bindless_dirty = true;
            ring_pages.clear();
            ring_free_pages.clear();
            {
                lock_guard<mutex> lock(attachment_mutex);
                free_rtvs.clear();
                free_dsvs.clear();
                rtv_offset = 0;
                dsv_offset = 0;
                if (heap_rtv) { heap_rtv->Release(); heap_rtv = nullptr; }
                if (heap_dsv) { heap_dsv->Release(); heap_dsv = nullptr; }
            }
            {
                lock_guard<mutex> lock(cpu_view_mutex);
                cpu_view_free_list.clear();
                cbv_srv_uav_cpu_offset = 0;
                if (heap_cbv_srv_uav_cpu) { heap_cbv_srv_uav_cpu->Release(); heap_cbv_srv_uav_cpu = nullptr; }
            }
            if (heap_cbv_srv_uav)     { heap_cbv_srv_uav->Release();     heap_cbv_srv_uav = nullptr; }
            if (heap_sampler)         { heap_sampler->Release();         heap_sampler = nullptr; }
            if (heap_sampler_cpu)     { heap_sampler_cpu->Release();     heap_sampler_cpu = nullptr; }
        }
    }

    namespace device_physical
    { 
        void detect_all()
        {
            // create directx graphics interface factory
            IDXGIFactory1* factory;
            const auto result = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
            if (FAILED(result))
            {
                SP_LOG_ERROR("Failed to create a DirectX graphics interface factory, %s.", d3d12_utility::error::dxgi_error_to_string(result));
                SP_ASSERT(false);
            }

            const auto get_available_adapters = [](IDXGIFactory1* factory)
            {
                uint32_t i = 0;
                IDXGIAdapter* adapter;
                vector<IDXGIAdapter*> adapters;
                while (factory->EnumAdapters(i, &adapter) != DXGI_ERROR_NOT_FOUND)
                {
                    adapters.emplace_back(adapter);
                    ++i;
                }

                return adapters;
            };

            // get all available adapters
            vector<IDXGIAdapter*> adapters = get_available_adapters(factory);
            factory->Release();
            factory = nullptr;
            SP_ASSERT(adapters.size() > 0);

            // save all available adapters
            for (IDXGIAdapter* display_adapter : adapters)
            {
                IDXGIAdapter1* adapter1 = nullptr;
                DXGI_ADAPTER_DESC1 adapter_desc1 = {};
                
                if (SUCCEEDED(display_adapter->QueryInterface(IID_PPV_ARGS(&adapter1))))
                {
                    adapter1->GetDesc1(&adapter_desc1);
                    adapter1->Release();
                }
                else
                {
                    DXGI_ADAPTER_DESC adapter_desc;
                    if (FAILED(display_adapter->GetDesc(&adapter_desc)))
                    {
                        SP_LOG_ERROR("Failed to get adapter description");
                        continue;
                    }
                    wcscpy_s(adapter_desc1.Description, adapter_desc.Description);
                    adapter_desc1.VendorId = adapter_desc.VendorId;
                    adapter_desc1.DedicatedVideoMemory = adapter_desc.DedicatedVideoMemory;
                    adapter_desc1.Flags = 0;
                }

                char name[128];
                auto def_char = ' ';
                WideCharToMultiByte(CP_ACP, 0, adapter_desc1.Description, -1, name, 128, &def_char, nullptr);

                RHI_PhysicalDevice_Type device_type = RHI_PhysicalDevice_Type::Discrete;
                if (adapter_desc1.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                {
                    device_type = RHI_PhysicalDevice_Type::Cpu;
                }
                else if (adapter_desc1.DedicatedVideoMemory == 0)
                {
                    device_type = RHI_PhysicalDevice_Type::Integrated;
                }

                // probe the highest feature level this adapter supports, encoded vulkan-style as major.minor
                uint32_t api_version = 12 << 22;
                {
                    const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_12_2, D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0 };
                    for (D3D_FEATURE_LEVEL level : levels)
                    {
                        if (SUCCEEDED(D3D12CreateDevice(display_adapter, level, _uuidof(ID3D12Device), nullptr)))
                        {
                            const uint32_t major = (static_cast<uint32_t>(level) >> 12) & 0xf;
                            const uint32_t minor = (static_cast<uint32_t>(level) >> 8)  & 0xf;
                            api_version          = (major << 22) | (minor << 12);
                            break;
                        }
                    }
                }

                // query the windows umd driver version via dxgi
                char driver_version_str[64] = {};
                LARGE_INTEGER umd_version   = {};
                if (SUCCEEDED(display_adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd_version)))
                {
                    const uint32_t product = HIWORD(umd_version.HighPart);
                    const uint32_t version = LOWORD(umd_version.HighPart);
                    const uint32_t sub     = HIWORD(umd_version.LowPart);
                    const uint32_t build   = LOWORD(umd_version.LowPart);
                    if (adapter_desc1.VendorId == 0x10DE)
                    {
                        snprintf(driver_version_str, sizeof(driver_version_str), "%u.%02u", (sub % 10) * 100 + build / 100, build % 100);
                    }
                    else
                    {
                        snprintf(driver_version_str, sizeof(driver_version_str), "%u.%u.%u.%u", product, version, sub, build);
                    }
                }

                RHI_Device::PhysicalDeviceRegister(RHI_PhysicalDevice
                (
                    api_version,
                    0,
                    driver_version_str[0] != '\0' ? driver_version_str : nullptr,
                    adapter_desc1.VendorId,
                    device_type,
                    &name[0],
                    static_cast<uint64_t>(adapter_desc1.DedicatedVideoMemory),
                    static_cast<void*>(display_adapter))
                );
            }
        }
        
        void select_primary()
        {
            RHI_Device::PhysicalDeviceSetPrimary(0);
            if (const RHI_PhysicalDevice* gpu = RHI_Device::GetPrimaryPhysicalDevice())
            {
                static char api_version_short[32] = {};
                strncpy_s(api_version_short, sizeof(api_version_short), gpu->GetApiVersion(), _TRUNCATE);
                // trim trailing ".0" patch so feature level 12.2.0 displays as 12.2
                const size_t len = strlen(api_version_short);
                if (len > 2 && strcmp(api_version_short + len - 2, ".0") == 0)
                {
                    api_version_short[len - 2] = '\0';
                }
                RHI_Context::api_version_cstr = api_version_short;
            }
        }
    }

    namespace caps
    {
        uint32_t                    loaded_sdk_version         = 0;
        bool                        enhanced_barriers          = false;
        bool                        gpu_upload_heap            = false;
        bool                        discrete_memory            = false;
        uint64_t                    dedicated_mib              = 0;
        bool                        relaxed_format_casting     = false;
        D3D12_MESH_SHADER_TIER      mesh_shader_tier           = D3D12_MESH_SHADER_TIER_NOT_SUPPORTED;
        D3D12_RESOURCE_BINDING_TIER resource_binding_tier      = D3D12_RESOURCE_BINDING_TIER_1;
        D3D_ROOT_SIGNATURE_VERSION  highest_root_signature     = D3D_ROOT_SIGNATURE_VERSION_1_0;
        D3D_SHADER_MODEL            highest_shader_model       = D3D_SHADER_MODEL_6_0;

        void detect()
        {
            ID3D12Device* device = RHI_Context::device;
            discrete_memory = device->GetCustomHeapProperties(0, D3D12_HEAP_TYPE_DEFAULT).MemoryPoolPreference == D3D12_MEMORY_POOL_L1;

            // the loaded redist version, this is the ground truth for whether the agility exports took effect
            Microsoft::WRL::ComPtr<ID3D12DeviceConfiguration> device_configuration;
            if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device_configuration))))
            {
                loaded_sdk_version = device_configuration->GetDesc().SDKVersion;
            }

            D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))))
            {
                resource_binding_tier = options.ResourceBindingTier;
            }

            D3D12_FEATURE_DATA_D3D12_OPTIONS7 options7 = {};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &options7, sizeof(options7))))
            {
                mesh_shader_tier = options7.MeshShaderTier;
            }

            D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12 = {};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &options12, sizeof(options12))))
            {
                enhanced_barriers      = options12.EnhancedBarriersSupported == TRUE;
                relaxed_format_casting = options12.RelaxedFormatCastingSupported == TRUE;
            }

            D3D12_FEATURE_DATA_D3D12_OPTIONS16 options16 = {};
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &options16, sizeof(options16))))
            {
                gpu_upload_heap = options16.GPUUploadHeapSupported == TRUE;
            }

            // clamps the requested version down to the highest supported one
            D3D12_FEATURE_DATA_ROOT_SIGNATURE root_signature = { D3D_ROOT_SIGNATURE_VERSION_1_2 };
            if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_ROOT_SIGNATURE, &root_signature, sizeof(root_signature))))
            {
                highest_root_signature = root_signature.HighestVersion;
            }

            // a runtime that predates the requested model rejects the query outright, so probe downwards
            const D3D_SHADER_MODEL shader_models[] =
            {
                D3D_SHADER_MODEL_6_8, D3D_SHADER_MODEL_6_7, D3D_SHADER_MODEL_6_6, D3D_SHADER_MODEL_6_5,
                D3D_SHADER_MODEL_6_4, D3D_SHADER_MODEL_6_3, D3D_SHADER_MODEL_6_2, D3D_SHADER_MODEL_6_1
            };
            for (const D3D_SHADER_MODEL model : shader_models)
            {
                D3D12_FEATURE_DATA_SHADER_MODEL shader_model = { model };
                if (SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shader_model, sizeof(shader_model))))
                {
                    highest_shader_model = shader_model.HighestShaderModel;
                    break;
                }
            }
        }

        void log()
        {
            const uint32_t requested = d3d12_agility::requested_sdk_version();

            if (requested == 0)
            {
                SP_LOG_INFO("D3D12 runtime: in-box (agility sdk not compiled in), loaded sdk version %u", loaded_sdk_version);
            }
            else if (loaded_sdk_version >= requested)
            {
                SP_LOG_INFO("D3D12 runtime: agility sdk %u (requested %u)", loaded_sdk_version, requested);
            }
            else
            {
                SP_LOG_WARNING(
                    "D3D12 runtime: agility sdk %u requested but %u loaded, check that D3D12Core.dll sits next to the exe",
                    requested, loaded_sdk_version);
            }

            // D3D_ROOT_SIGNATURE_VERSION_1_0 is 1, so the minor number is the enum value minus one
            SP_LOG_INFO("D3D12 shader model %u.%u, root signature 1.%u, resource binding tier %d",
                (static_cast<uint32_t>(highest_shader_model) >> 4) & 0xf,
                static_cast<uint32_t>(highest_shader_model) & 0xf,
                static_cast<uint32_t>(highest_root_signature) - 1,
                static_cast<int>(resource_binding_tier));

            const char* barrier_state = d3d12_barriers::IsSupported() ? "active" : "unsupported";

            SP_LOG_INFO("D3D12 enhanced barriers: %s, gpu upload heap: %s, relaxed format casting: %s, mesh shader tier: %d",
                barrier_state,
                gpu_upload_heap        ? "yes" : "no",
                relaxed_format_casting ? "yes" : "no",
                static_cast<int>(mesh_shader_tier));
        }
    }

    namespace d3d12_caps
    {
        uint32_t                    GetLoadedSdkVersion()              { return caps::loaded_sdk_version; }
        bool                        IsEnhancedBarriersSupported()      { return caps::enhanced_barriers; }
        bool                        IsGpuUploadHeapSupported()         { return caps::gpu_upload_heap; }
        bool                        IsRelaxedFormatCastingSupported()  { return caps::relaxed_format_casting; }
        D3D12_MESH_SHADER_TIER      GetMeshShaderTier()                { return caps::mesh_shader_tier; }
        D3D12_RESOURCE_BINDING_TIER GetResourceBindingTier()           { return caps::resource_binding_tier; }
        D3D_ROOT_SIGNATURE_VERSION  GetHighestRootSignatureVersion()   { return caps::highest_root_signature; }
        D3D_SHADER_MODEL            GetHighestShaderModel()            { return caps::highest_shader_model; }

        D3D12_COMMAND_LIST_TYPE GetComputeQueueListType()
        {
            static const D3D12_COMMAND_LIST_TYPE type = cvar_debug_d3d12_async_compute.GetValue() ? D3D12_COMMAND_LIST_TYPE_COMPUTE : D3D12_COMMAND_LIST_TYPE_DIRECT;
            return type;
        }
    }

    void RHI_Device::Initialize()
    {
        // detect device limits, the rt and vrs caps below are queried from the d3d12 device
        m_caps.max_texture_2d_dimension   = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
        m_caps.max_push_constant_size     = 256;

        // alignment requirements, fixed by the d3d12 spec
        m_caps.min_uniform_buffer_offset_alignment      = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;       // 256
        m_caps.min_storage_buffer_offset_alignment      = 16;                                                  // structured buffers, conservative
        m_caps.min_acceleration_buffer_offset_alignment = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT; // 256
        m_caps.optimal_buffer_copy_offset_alignment     = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;              // 512

        // dxr shader binding table sizes, fixed by the d3d12 spec
        m_caps.shader_group_handle_size      = D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES;            // 32
        m_caps.shader_group_handle_alignment = D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT;    // 32
        m_caps.shader_group_base_alignment   = D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT;     // 64

        UINT dxgi_factory_flags = 0;
        if (cvar_debug_validation_layer.GetValue() || cvar_debug_gpu_assisted_validation.GetValue())
        {
            validation::load_debug_runtime();
            Microsoft::WRL::ComPtr<ID3D12Debug1> debug_interface;
            if (d3d12_utility::error::check(D3D12GetDebugInterface(IID_PPV_ARGS(&debug_interface))))
            {
                debug_interface->EnableDebugLayer();
                dxgi_factory_flags |= DXGI_CREATE_FACTORY_DEBUG;
                SP_LOG_INFO("D3D12 debug layer enabled");

                // gpu-based validation requires the debug layer and adds significant overhead,
                // so it is gated on its own flag and only enabled when explicitly requested
                if (cvar_debug_gpu_assisted_validation.GetValue())
                {
                    debug_interface->SetEnableGPUBasedValidation(TRUE);
                    debug_interface->SetEnableSynchronizedCommandQueueValidation(TRUE);
                    SP_LOG_INFO("D3D12 gpu-based validation enabled");
                }
            }
            else
            {
                SP_LOG_WARNING("D3D12 debug layer requested but unavailable, rerun project setup to restore D3D12Core.dll, d3d12SDKLayers.dll and dxgidebug.dll");
            }
        }

        device_physical::detect_all();
        device_physical::select_primary();

        Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
        SP_ASSERT_MSG(d3d12_utility::error::check(CreateDXGIFactory2(dxgi_factory_flags, IID_PPV_ARGS(&factory))), "Failed to create dxgi factory");

        D3D_FEATURE_LEVEL minimum_feature_level = D3D_FEATURE_LEVEL_12_0;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        {
            for (UINT adapter_index = 0; DXGI_ERROR_NOT_FOUND != factory->EnumAdapters1(adapter_index, &adapter); ++adapter_index)
            {
                DXGI_ADAPTER_DESC1 desc;
                adapter->GetDesc1(&desc);

                if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)
                {
                    continue;
                }

                if (SUCCEEDED(D3D12CreateDevice(adapter.Get(), minimum_feature_level, _uuidof(ID3D12Device), nullptr)))
                {
                    caps::dedicated_mib = desc.DedicatedVideoMemory / (1024ull * 1024);
                    break;
                }
            }
        }

        SP_ASSERT_MSG(d3d12_utility::error::check(D3D12CreateDevice(
            adapter.Get(),
            minimum_feature_level,
            IID_PPV_ARGS(&RHI_Context::device)
        )), "Failed to create device");

        // hook up the info queue so debug layer messages flow into the engine log
        validation::initialize();

        // resolve the agility sdk version actually in use plus the d3d12 only capability tiers
        caps::detect();
        m_caps.gpu_upload_heap = caps::gpu_upload_heap;

        // decides between enhanced and legacy barrier submission, needs the caps above, logged below
        d3d12_barriers::Initialize();

        caps::log();

        // query feature support for ray tracing, vrs, and timestamp period
        {
            D3D12_FEATURE_DATA_D3D12_OPTIONS1 options1 = {};
            if (SUCCEEDED(RHI_Context::device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &options1, sizeof(options1))))
            {
                m_caps.wave32 = caps::highest_shader_model >= D3D_SHADER_MODEL_6_6 && options1.WaveOps &&
                                options1.WaveLaneCountMin <= 32 && options1.WaveLaneCountMax >= 32;
            }

            D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
            if (SUCCEEDED(RHI_Context::device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5))))
            {
                // the argument shows what a gpu without ray tracing renders
                const bool allowed        = !Engine::HasArgument("--no-ray-tracing");
                m_caps.ray_tracing        = allowed && (options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0);
                m_caps.inline_ray_tracing = allowed && (options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1);
                if (m_caps.ray_tracing)
                {
                    SP_LOG_INFO("DXR raytracing tier %d supported", static_cast<int>(options5.RaytracingTier));
                    if (Engine::HasArgument("--mega-geometry"))
                    {
                        m_caps.ray_tracing_clusters = RHI_AccelerationStructure::InitializeClusters();
                        SP_LOG_INFO("RTX Mega Geometry: %s", m_caps.ray_tracing_clusters ? "cluster builds enabled" : "unsupported, using standard DXR");
                    }
                }
            }

            D3D12_FEATURE_DATA_D3D12_OPTIONS6 options6 = {};
            if (SUCCEEDED(RHI_Context::device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &options6, sizeof(options6))))
            {
                // tier 2 supports per-image vrs (RSSetShadingRateImage), tier 1 only per-draw, we need image vrs for parity
                m_caps.vrs                           = (options6.VariableShadingRateTier >= D3D12_VARIABLE_SHADING_RATE_TIER_2);
                m_caps.max_shading_rate_texel_size_x = options6.ShadingRateImageTileSize;
                m_caps.max_shading_rate_texel_size_y = options6.ShadingRateImageTileSize;
                if (m_caps.vrs)
                {
                    SP_LOG_INFO("Variable rate shading tier %d supported (tile size %u)", static_cast<int>(options6.VariableShadingRateTier), options6.ShadingRateImageTileSize);
                }
            }

            // SV_StartInstanceLocation evaluates to 0 under ExecuteIndirect even when D3D12_OPTIONS21::ExtendedCommandInfoSupported
            // reports true, which breaks indirect shadow-map draw indexing; keep base-instance batching disabled on D3D12
            m_caps.shader_base_instance = false;
            m_caps.shader_clip_distance = true;

            // xess requires shader model 6.4 or newer
            m_caps.xess = caps::highest_shader_model >= D3D_SHADER_MODEL_6_4;
            m_caps.dlss = GetPrimaryPhysicalDevice() && GetPrimaryPhysicalDevice()->IsNvidia();

            m_caps.mesh_shaders = (caps::mesh_shader_tier >= D3D12_MESH_SHADER_TIER_1);
            if (m_caps.mesh_shaders)
            {
                SP_LOG_INFO("D3D12 mesh shader tier %d supported", static_cast<int>(caps::mesh_shader_tier));
            }
        }

        // queue timestamp period: d3d12 uses GetTimestampFrequency on the queue (ticks/second)
        {
            // query graphics queue's timestamp frequency when the queue is created below
            // for now, leave m_timestamp_period 0 and patch it after queue creation
        }

        // create command queues
        {
            D3D12_COMMAND_QUEUE_DESC queue_desc = {};
            queue_desc.Flags                    = D3D12_COMMAND_QUEUE_FLAG_NONE;

            queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queues::graphics))),
                "Failed to create graphics queue");

            // dedicated present queue, same type as graphics so vsync wait does not stall the render queue
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queues::present))),
                "Failed to create present queue");

            // a real compute queue runs concurrently with graphics, a second direct queue is only time sliced with it
            // async passes record dispatches, ray tracing, uav clears and copies only, depth is handed over by graphics
            queue_desc.Type = d3d12_caps::GetComputeQueueListType();
            SP_LOG_INFO("D3D12 compute queue: %s", queue_desc.Type == D3D12_COMMAND_LIST_TYPE_COMPUTE ? "compute (async)" : "direct (time sliced with graphics)");
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queues::compute))),
                "Failed to create compute queue");

            queue_desc.Type = D3D12_COMMAND_LIST_TYPE_COPY;
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queues::copy))),
                "Failed to create copy queue");

            // sample the graphics queue's timestamp frequency
            // d3d12 returns ticks-per-second, vulkan-style m_timestamp_period is nanoseconds-per-tick
            UINT64 ticks_per_second = 0;
            if (SUCCEEDED(queues::graphics->GetTimestampFrequency(&ticks_per_second)) && ticks_per_second > 0)
            {
                m_caps.timestamp_period = 1e9f / static_cast<float>(ticks_per_second);
            }
        }

        // create command allocators
        {
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&queues::allocator_graphics))),
                "Failed to create graphics command allocator");

            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateCommandAllocator(
                d3d12_caps::GetComputeQueueListType(), IID_PPV_ARGS(&queues::allocator_compute))),
                "Failed to create compute command allocator");

            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&queues::allocator_copy))),
                "Failed to create copy command allocator");

            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&queues::allocator_present))),
                "Failed to create present command allocator");
        }

        // create fences for synchronization (one per queue so wait/signal across queues can be ordered)
        {
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateFence(
                0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&queues::fence_graphics))),
                "Failed to create graphics fence");

            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateFence(
                0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&queues::fence_compute))),
                "Failed to create compute fence");

            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateFence(
                0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&queues::fence_copy))),
                "Failed to create copy fence");

            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateFence(
                0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&queues::fence_present))),
                "Failed to create present fence");

            queues::fence_value_graphics = 1;
            queues::fence_value_compute  = 1;
            queues::fence_value_copy     = 1;
            queues::fence_value_present  = 1;
        }

        // create descriptor heaps
        {
            // rtv heap (cpu-only)
            D3D12_DESCRIPTOR_HEAP_DESC rtv_heap_desc = {};
            rtv_heap_desc.NumDescriptors = descriptors::rtv_heap_size;
            rtv_heap_desc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            rtv_heap_desc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateDescriptorHeap(&rtv_heap_desc, IID_PPV_ARGS(&descriptors::heap_rtv))),
                "Failed to create RTV descriptor heap");

            // dsv heap (cpu-only)
            D3D12_DESCRIPTOR_HEAP_DESC dsv_heap_desc = {};
            dsv_heap_desc.NumDescriptors = descriptors::dsv_heap_size;
            dsv_heap_desc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
            dsv_heap_desc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateDescriptorHeap(&dsv_heap_desc, IID_PPV_ARGS(&descriptors::heap_dsv))),
                "Failed to create DSV descriptor heap");

            // cbv/srv/uav heap (shader-visible) - layout: bindless_textures | bindless_buffers | ring
            D3D12_DESCRIPTOR_HEAP_DESC cbv_srv_uav_heap_desc = {};
            cbv_srv_uav_heap_desc.NumDescriptors = descriptors::cbv_srv_uav_heap_size;
            cbv_srv_uav_heap_desc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            cbv_srv_uav_heap_desc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateDescriptorHeap(&cbv_srv_uav_heap_desc, IID_PPV_ARGS(&descriptors::heap_cbv_srv_uav))),
                "Failed to create CBV/SRV/UAV descriptor heap");

            // sampler heap (shader-visible) - layout: samplers_compare | samplers
            D3D12_DESCRIPTOR_HEAP_DESC sampler_heap_desc = {};
            sampler_heap_desc.NumDescriptors = descriptors::sampler_heap_size;
            sampler_heap_desc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            sampler_heap_desc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateDescriptorHeap(&sampler_heap_desc, IID_PPV_ARGS(&descriptors::heap_sampler))),
                "Failed to create sampler descriptor heap");

            // cpu-only staging heaps for sources used by CopyDescriptors
            D3D12_DESCRIPTOR_HEAP_DESC cpu_cbv_heap_desc = {};
            cpu_cbv_heap_desc.NumDescriptors = descriptors::cbv_srv_uav_cpu_total_size;
            cpu_cbv_heap_desc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            cpu_cbv_heap_desc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateDescriptorHeap(&cpu_cbv_heap_desc, IID_PPV_ARGS(&descriptors::heap_cbv_srv_uav_cpu))),
                "Failed to create CPU staging CBV/SRV/UAV heap");

            D3D12_DESCRIPTOR_HEAP_DESC cpu_sampler_heap_desc = {};
            cpu_sampler_heap_desc.NumDescriptors = descriptors::sampler_heap_size;
            cpu_sampler_heap_desc.Type           = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            cpu_sampler_heap_desc.Flags          = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
            SP_ASSERT_MSG(d3d12_utility::error::check(RHI_Context::device->CreateDescriptorHeap(&cpu_sampler_heap_desc, IID_PPV_ARGS(&descriptors::heap_sampler_cpu))),
                "Failed to create CPU staging sampler heap");

            // get descriptor sizes
            descriptors::rtv_descriptor_size         = RHI_Context::device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            descriptors::dsv_descriptor_size         = RHI_Context::device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
            descriptors::cbv_srv_uav_descriptor_size = RHI_Context::device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            descriptors::sampler_descriptor_size     = RHI_Context::device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

            // compute zone bases (cbv/srv/uav)
            descriptors::zone_bindless_textures_base = 0;
            descriptors::zone_bindless_buffers_base  = descriptors::zone_bindless_textures_base + descriptors::bindless_textures_count;
            descriptors::zone_ring_base              = descriptors::bindless_count * descriptors::bindless_version_count;
            // Even a short reflected table must leave room for the root
            // signature's entire declared range before the end of the heap.
            descriptors::zone_ring_size              = descriptors::cbv_srv_uav_heap_size - descriptors::zone_ring_base - rhi_max_resource_slots;
            descriptors::zone_ring_offset            = 0;

            // compute zone bases (samplers)
            descriptors::zone_samplers_compare_base  = 0;
            descriptors::zone_samplers_base          = descriptors::zone_samplers_compare_base + descriptors::bindless_samplers_compare_count;
        }

        // create rhi queue wrappers
        // Every slot copied into a snapshot must contain a valid descriptor.
        D3D12_SHADER_RESOURCE_VIEW_DESC null_srv = {};
        null_srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        null_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        null_srv.Texture2D.MipLevels = 1;
        auto srv_handle = descriptors::heap_cbv_srv_uav_cpu->GetCPUDescriptorHandleForHeapStart();
        srv_handle.ptr += static_cast<SIZE_T>(descriptors::cbv_srv_uav_cpu_static_size + descriptors::cbv_srv_uav_cpu_transient_size) * descriptors::cbv_srv_uav_descriptor_size;
        for (uint32_t i = 0; i < descriptors::bindless_count; i++)
        {
            RHI_Context::device->CreateShaderResourceView(nullptr, &null_srv, srv_handle);
            srv_handle.ptr += descriptors::cbv_srv_uav_descriptor_size;
        }
        D3D12_SAMPLER_DESC default_sampler = {};
        default_sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        default_sampler.AddressU = default_sampler.AddressV = default_sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        default_sampler.MaxLOD = D3D12_FLOAT32_MAX;
        default_sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        auto sampler_handle = descriptors::heap_sampler_cpu->GetCPUDescriptorHandleForHeapStart();
        sampler_handle.ptr += static_cast<SIZE_T>(descriptors::sampler_heap_size - descriptors::sampler_count) * descriptors::sampler_descriptor_size;
        for (uint32_t i = 0; i < descriptors::sampler_count; i++)
        {
            RHI_Context::device->CreateSampler(&default_sampler, sampler_handle);
            sampler_handle.ptr += descriptors::sampler_descriptor_size;
        }

        queues::regular[static_cast<uint32_t>(RHI_Queue_Type::Graphics)] = make_shared<RHI_Queue>(RHI_Queue_Type::Graphics, "graphics");
        queues::regular[static_cast<uint32_t>(RHI_Queue_Type::Compute)]  = make_shared<RHI_Queue>(RHI_Queue_Type::Compute,  "compute");
        queues::regular[static_cast<uint32_t>(RHI_Queue_Type::Copy)]     = make_shared<RHI_Queue>(RHI_Queue_Type::Copy,     "copy");
        queues::regular[static_cast<uint32_t>(RHI_Queue_Type::Present)]  = make_shared<RHI_Queue>(RHI_Queue_Type::Present,  "present");

        SP_LOG_INFO("DirectX 12.0 initialized successfully");
    }

    RHI_TimestampCalibration RHI_Device::GetTimestampCalibration(RHI_Queue_Type type)
    {
        RHI_TimestampCalibration result;
        auto* queue = static_cast<ID3D12CommandQueue*>(GetQueueRhiResource(type));
        UINT64 frequency = 0, cpu_tick = 0;
        if (!queue || FAILED(queue->GetTimestampFrequency(&frequency)) || !frequency)
        {
            result.valid_bits = 0;
            return result;
        }
        result.period_ns = 1e9 / static_cast<double>(frequency);
        const double before = GetCpuTimestampMs();
        const HRESULT status = queue->GetClockCalibration(&result.gpu_tick, &cpu_tick);
        const double after = GetCpuTimestampMs();
        if (SUCCEEDED(status))
        {
            LARGE_INTEGER cpu_frequency;
            QueryPerformanceFrequency(&cpu_frequency);
            result.cpu_ms = static_cast<double>(cpu_tick) * 1000.0 / static_cast<double>(cpu_frequency.QuadPart);
            // D3D12 provides no maximum deviation; expose a conservative call bracket.
            result.deviation_ms = after - before;
            result.calibrated = true;
        }
        return result;
    }

    void RHI_Device::Tick(const uint64_t frame_count)
    {
        // retire resources whose GPU work has completed
        DeletionQueueParse();
    }

    namespace dxgi_memory { void destroy(); }

    void RHI_Device::Destroy()
    {
        RHI_Compiler::Shaders().Flush();
        RHI_Compiler::Pipelines().Flush();
        DestroySwapChain();
        QueueWaitAll();

        // flush the pipeline library to disk (best-effort, ignored on failure)
        if (pipeline_library::lib)
        {
            pipeline_library::save();
            pipeline_library::lib->Release();
            pipeline_library::lib = nullptr;
        }

        // force-retire any pending deletions, the gpu is guaranteed idle here
        RHI_AccelerationStructure::DestroyCompactionResources();
        DeletionQueueParse();

        queues::destroy();
        StagingBufferPoolDestroy();
        DeletionQueueFlush();
        descriptors::destroy();

        if (queues::graphics) { queues::graphics->Release(); queues::graphics = nullptr; }
        if (queues::compute)  { queues::compute->Release();  queues::compute  = nullptr; }
        if (queues::copy)     { queues::copy->Release();     queues::copy     = nullptr; }
        if (queues::present)  { queues::present->Release();  queues::present  = nullptr; }

        // release info queue before the device, since it holds a reference to it
        validation::destroy();
        dxgi_memory::destroy();

        GpuMemory::Clear();

        if (RHI_Context::device)
        {
            RHI_Context::device->Release();
            RHI_Context::device = nullptr;
        }
    }

    void RHI_Device::QueueWaitAll(const bool flush)
    {
        RenderThread::WaitForIdle();

        // Serialize callers that flush the same command-list pools. Queue::Wait also
        // fences the native queue, including uploads submitted outside the frame.
        static mutex wait_mutex;
        lock_guard<mutex> lock(wait_mutex);
        for (const auto& queue : queues::regular)
        {
            if (queue)
            {
                queue->Wait(flush);
            }
        }
    }

    uint32_t RHI_Device::GetQueueIndex(const RHI_Queue_Type type) { return 0; }

    bool RHI_Device::IsAsyncComputeConcurrent()
    {
        return d3d12_caps::GetComputeQueueListType() == D3D12_COMMAND_LIST_TYPE_COMPUTE;
    }

    bool RHI_Device::CanOverlapCompute()
    {
        return IsAsyncComputeConcurrent();
    }

    RHI_Queue* RHI_Device::GetQueue(const RHI_Queue_Type type)
    {
        if (type == RHI_Queue_Type::Graphics)
        {
            return queues::regular[static_cast<uint32_t>(RHI_Queue_Type::Graphics)].get();
        }
        if (type == RHI_Queue_Type::Compute)
        {
            return queues::regular[static_cast<uint32_t>(RHI_Queue_Type::Compute)].get();
        }
        if (type == RHI_Queue_Type::Copy)
        {
            return queues::regular[static_cast<uint32_t>(RHI_Queue_Type::Copy)].get();
        }
        if (type == RHI_Queue_Type::Present)
        {
            return queues::regular[static_cast<uint32_t>(RHI_Queue_Type::Present)].get();
        }
        return nullptr;
    }

    void* RHI_Device::GetQueueRhiResource(const RHI_Queue_Type type)
    {
        if (type == RHI_Queue_Type::Graphics)
        {
            return queues::graphics;
        }
        if (type == RHI_Queue_Type::Compute)
        {
            return queues::compute;
        }
        if (type == RHI_Queue_Type::Copy)
        {
            return queues::copy;
        }
        if (type == RHI_Queue_Type::Present)
        {
            return queues::present;
        }
        return nullptr;
    }

    void deletion::destroy_resource(RHI_Resource_Type type, void* resource)
    {
        if (!resource)
        {
            return;
        }

        switch (type)
        {
            case RHI_Resource_Type::Buffer:
            case RHI_Resource_Type::Image:
            {
                // both are ID3D12Resource, also evict from the global state tracker
                ID3D12Resource* d3d_res = static_cast<ID3D12Resource*>(resource);
                GpuMemory::Unregister(resource);
                d3d12_state::RemoveState(d3d_res);
                d3d_res->Release();
                break;
            }
            case RHI_Resource_Type::Shader:
            {
                // shader bytecode is backed by an IDxcBlob kept in the d3d12_shader registry, release it here
                d3d12_shader::release_bytecode_blob(resource);
                break;
            }
            case RHI_Resource_Type::Sampler:
            {
                // d3d12 samplers live in the cpu staging heap, the entry encodes (index << 1 | 1) so we can recover the slot
                uintptr_t encoded = reinterpret_cast<uintptr_t>(resource);
                if (encoded & 0x1ull)
                {
                    uint32_t index = static_cast<uint32_t>(encoded >> 1);
                    d3d12_descriptors::FreeSamplerCpu(index);
                }
                break;
            }
            case RHI_Resource_Type::Pipeline:
            {
                static_cast<ID3D12PipelineState*>(resource)->Release();
                break;
            }
            case RHI_Resource_Type::PipelineLayout:
            {
                // ID3D12RootSignature
                static_cast<IUnknown*>(resource)->Release();
                break;
            }
            case RHI_Resource_Type::DescriptorSetLayout:
            {
                // d3d12 dsl m_rhi_resource is a stable hash token, not a com object, drop without release
                break;
            }
            case RHI_Resource_Type::AccelerationStructure:
            {
                // dxr acceleration structures live inside an ID3D12Resource buffer, the result buffer enqueue handles release
                break;
            }
            case RHI_Resource_Type::Fence:
            case RHI_Resource_Type::Semaphore:
            {
                static_cast<ID3D12Fence*>(resource)->Release();
                break;
            }
            default:
                // best-effort: anything that came in as an IUnknown can be Release()-d, otherwise ignore
                break;
        }
    }

    void RHI_Device::DeletionQueueAdd(const RHI_Resource_Type resource_type, void* resource)
    {
        if (!resource) return;
        auto completion = RHI_CommandList::CapturePendingWork();
        std::lock_guard guard(deletion::mutex);
        deletion::queue.push_back({ resource_type, resource, std::move(completion) });
    }

    void RHI_Device::DeletionQueueParse()
    {
        std::vector<deletion::Entry> retired;
        {
            std::lock_guard guard(deletion::mutex);
            unordered_map<const RHI_PendingWork*, bool> completed;
            size_t retained = 0;
            for (size_t i = 0; i < deletion::queue.size(); i++)
            {
                auto& entry = deletion::queue[i];
                auto [it, inserted] = completed.try_emplace(entry.completion.get(), false);
                if (inserted) it->second = entry.completion->IsComplete();
                if (it->second)
                    retired.push_back(move(entry));
                else
                {
                    if (retained != i) deletion::queue[retained] = move(entry);
                    retained++;
                }
            }
            deletion::queue.resize(retained);
        }
        // Releasing completion records can enqueue their semaphore destruction.
        // Do not run destructors while holding the retirement mutex.
        for (const auto& entry : retired)
        {
            void* resource = entry.resource;
            RHI_Resource_Type resource_type = entry.type;
            deletion::destroy_resource(resource_type, resource);

        }
    }

    void RHI_Device::DeletionQueueFlush()
    {
        // Callers wait for the GPU first. Drain secondary deletions as well.
        do { DeletionQueueParse(); } while (DeletionQueueNeedsToParse());
    }

    bool RHI_Device::DeletionQueueNeedsToParse()
    {
        std::lock_guard guard(deletion::mutex);
        for (const auto& entry : deletion::queue)
            if (entry.completion->IsComplete()) return true;
        return false;
    }
}

// expose descriptor heap access for other d3d12 files - declared here, fully implemented below
namespace spartan::d3d12_descriptors
{
    ID3D12DescriptorHeap* GetRtvHeap()         { return spartan::descriptors::heap_rtv; }
    ID3D12DescriptorHeap* GetDsvHeap()         { return spartan::descriptors::heap_dsv; }
    ID3D12DescriptorHeap* GetCbvSrvUavHeap()   { return spartan::descriptors::heap_cbv_srv_uav; }
    ID3D12DescriptorHeap* GetSamplerHeap()     { return spartan::descriptors::heap_sampler; }
    ID3D12DescriptorHeap* GetCbvSrvUavHeapCpu(){ return spartan::descriptors::heap_cbv_srv_uav_cpu; }
    ID3D12DescriptorHeap* GetSamplerHeapCpu()  { return spartan::descriptors::heap_sampler_cpu; }

    uint32_t GetRtvDescriptorSize()         { return spartan::descriptors::rtv_descriptor_size; }
    uint32_t GetDsvDescriptorSize()         { return spartan::descriptors::dsv_descriptor_size; }
    uint32_t GetCbvSrvUavDescriptorSize()   { return spartan::descriptors::cbv_srv_uav_descriptor_size; }
    uint32_t GetSamplerDescriptorSize()     { return spartan::descriptors::sampler_descriptor_size; }

    D3D12_CPU_DESCRIPTOR_HANDLE GetBindlessCpuHandle(uint32_t index)
    {
        using namespace spartan::descriptors;
        auto handle = heap_cbv_srv_uav_cpu->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(cbv_srv_uav_cpu_static_size + cbv_srv_uav_cpu_transient_size + index) * cbv_srv_uav_descriptor_size;
        return handle;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE GetBindlessSamplerCpuHandle(uint32_t index)
    {
        using namespace spartan::descriptors;
        auto handle = heap_sampler_cpu->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += static_cast<SIZE_T>(sampler_heap_size - sampler_count + index) * sampler_descriptor_size;
        return handle;
    }

    // Publish an immutable version. An old version remains intact until every
    // command list that recorded its tables has finished. Unrelated recordings
    // can remain open indefinitely and must not pin descriptor versions.
    uint64_t GetBindlessRevision() { return spartan::descriptors::bindless_revision.load(memory_order_relaxed); }

    BindlessTables GetBindlessSnapshot(const RHI_Work& consumer)
    {
        using namespace spartan::descriptors;
        lock_guard<mutex> lock(bindless_mutex);
        if (bindless_dirty)
        {
            uint32_t next = UINT32_MAX;
            for (uint32_t i = 0; i < bindless_version_count; i++)
            {
                const auto& version = bindless_versions[i];
                if (i != bindless_version && all_of(version.consumers.begin(), version.consumers.end(),
                    [](const RHI_Work& work) { return work.IsComplete(); }))
                {
                    next = i;
                    break;
                }
            }
            SP_ASSERT_MSG(next != UINT32_MAX, "Bindless descriptor versions exhausted");
            bindless_versions[next].consumers.clear();
            auto destination = heap_cbv_srv_uav->GetCPUDescriptorHandleForHeapStart();
            destination.ptr += static_cast<SIZE_T>(next) * bindless_count * cbv_srv_uav_descriptor_size;
            // Rotating frame buffers change every frame. Reuse this version's texture
            // descriptors until the staging table receives a material or residency update.
            const uint32_t offset = bindless_versions[next].textures_dirty ? 0u : bindless_textures_count;
            destination.ptr += static_cast<SIZE_T>(offset) * cbv_srv_uav_descriptor_size;
            RHI_Context::device->CopyDescriptorsSimple(bindless_count - offset, destination, GetBindlessCpuHandle(offset), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            bindless_versions[next].textures_dirty = false;
            auto samplers = heap_sampler->GetCPUDescriptorHandleForHeapStart();
            samplers.ptr += static_cast<SIZE_T>(next) * sampler_count * sampler_descriptor_size;
            RHI_Context::device->CopyDescriptorsSimple(sampler_count, samplers, GetBindlessSamplerCpuHandle(0), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            bindless_version = next;
            bindless_dirty = false;
        }
        auto& consumers = bindless_versions[bindless_version].consumers;
        const auto existing = find_if(consumers.begin(), consumers.end(),
            [&consumer](const RHI_Work& work) { return work.timeline == consumer.timeline; });
        if (existing == consumers.end())
            consumers.push_back(consumer);
        else
            existing->value = max(existing->value, consumer.value);
        return {bindless_version * bindless_count, bindless_version * sampler_count, bindless_revision.load(memory_order_relaxed)};
    }

    uint32_t GetBindlessTexturesBase()  { return spartan::descriptors::zone_bindless_textures_base; }
    uint32_t GetBindlessTexturesCount() { return spartan::descriptors::bindless_textures_count; }
    uint32_t GetBindlessBuffersBase()   { return spartan::descriptors::zone_bindless_buffers_base; }
    uint32_t GetBindlessBuffersCount()  { return spartan::descriptors::bindless_buffers_count; }
    uint32_t GetSamplersCompareBase()   { return spartan::descriptors::zone_samplers_compare_base; }
    uint32_t GetSamplersCompareCount()  { return spartan::descriptors::bindless_samplers_compare_count; }
    uint32_t GetSamplersBase()          { return spartan::descriptors::zone_samplers_base; }
    uint32_t GetSamplersCount()         { return spartan::descriptors::bindless_samplers_count; }

    // bindless slot indices inside the bindless_buffers zone
    namespace bindless_buffer_slot
    {
        constexpr uint32_t material_parameters  = 0;
        constexpr uint32_t light_parameters     = 1;
        constexpr uint32_t aabbs                = 2;
        constexpr uint32_t draw_data            = 3;
        constexpr uint32_t geometry_vertices    = 4;
        constexpr uint32_t geometry_indices     = 5;
        constexpr uint32_t geometry_instances   = 6;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE GetRtvHandle(uint32_t index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = spartan::descriptors::heap_rtv->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += index * spartan::descriptors::rtv_descriptor_size;
        return handle;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE GetDsvHandle(uint32_t index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = spartan::descriptors::heap_dsv->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += index * spartan::descriptors::dsv_descriptor_size;
        return handle;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE GetCbvSrvUavCpuHandle(uint32_t index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = spartan::descriptors::heap_cbv_srv_uav_cpu->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += index * spartan::descriptors::cbv_srv_uav_descriptor_size;
        return handle;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE GetSamplerCpuHandle(uint32_t index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = spartan::descriptors::heap_sampler_cpu->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += index * spartan::descriptors::sampler_descriptor_size;
        return handle;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE GetCbvSrvUavGpuVisibleCpuHandle(uint32_t index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = spartan::descriptors::heap_cbv_srv_uav->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += index * spartan::descriptors::cbv_srv_uav_descriptor_size;
        return handle;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE GetCbvSrvUavGpuHandle(uint32_t index)
    {
        D3D12_GPU_DESCRIPTOR_HANDLE handle = spartan::descriptors::heap_cbv_srv_uav->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += index * spartan::descriptors::cbv_srv_uav_descriptor_size;
        return handle;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE GetSamplerGpuVisibleCpuHandle(uint32_t index)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE handle = spartan::descriptors::heap_sampler->GetCPUDescriptorHandleForHeapStart();
        handle.ptr += index * spartan::descriptors::sampler_descriptor_size;
        return handle;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE GetSamplerGpuHandle(uint32_t index)
    {
        D3D12_GPU_DESCRIPTOR_HANDLE handle = spartan::descriptors::heap_sampler->GetGPUDescriptorHandleForHeapStart();
        handle.ptr += index * spartan::descriptors::sampler_descriptor_size;
        return handle;
    }

    uint32_t AllocateRtv()
    {
        using namespace spartan::descriptors;
        lock_guard<mutex> lock(attachment_mutex);
        if (!free_rtvs.empty())
        {
            uint32_t index = free_rtvs.back();
            free_rtvs.pop_back();
            return index;
        }
        uint32_t index = rtv_offset.fetch_add(1);
        SP_ASSERT_MSG(index < rtv_heap_size, "RTV descriptor heap exhausted");
        return index;
    }

    uint32_t AllocateDsv()
    {
        using namespace spartan::descriptors;
        lock_guard<mutex> lock(attachment_mutex);
        if (!free_dsvs.empty())
        {
            uint32_t index = free_dsvs.back();
            free_dsvs.pop_back();
            return index;
        }
        uint32_t index = dsv_offset.fetch_add(1);
        SP_ASSERT_MSG(index < dsv_heap_size, "DSV descriptor heap exhausted");
        return index;
    }

    void FreeRtv(void* handle)
    {
        if (!handle) return;
        using namespace spartan::descriptors;
        lock_guard<mutex> lock(attachment_mutex);
        if (!heap_rtv) return;
        free_rtvs.push_back(static_cast<uint32_t>((reinterpret_cast<SIZE_T>(handle) - heap_rtv->GetCPUDescriptorHandleForHeapStart().ptr) / rtv_descriptor_size));
    }

    void FreeDsv(void* handle)
    {
        if (!handle) return;
        using namespace spartan::descriptors;
        lock_guard<mutex> lock(attachment_mutex);
        if (!heap_dsv) return;
        free_dsvs.push_back(static_cast<uint32_t>((reinterpret_cast<SIZE_T>(handle) - heap_dsv->GetCPUDescriptorHandleForHeapStart().ptr) / dsv_descriptor_size));
    }

    // CPU staging descriptors are copied into GPU-visible heaps before submission.
    // Recycle destroyed views so repeated texture residency changes cannot exhaust them.
    uint32_t AllocateCbvSrvUavCpu()
    {
        lock_guard<mutex> lock(spartan::descriptors::cpu_view_mutex);
        auto& free_list = spartan::descriptors::cpu_view_free_list;
        if (!free_list.empty())
        {
            const uint32_t index = free_list.back();
            free_list.pop_back();
            return index;
        }
        uint32_t idx = spartan::descriptors::cbv_srv_uav_cpu_offset.fetch_add(1);
        SP_ASSERT_MSG(idx < spartan::descriptors::cbv_srv_uav_cpu_static_size,
            "Static cpu staging heap exhausted, increase cbv_srv_uav_cpu_static_size");
        return idx;
    }

    void FreeCbvSrvUavCpu(void* handle)
    {
        if (!handle)
        {
            return;
        }
        using namespace spartan::descriptors;
        lock_guard<mutex> lock(cpu_view_mutex);
        if (!heap_cbv_srv_uav_cpu)
        {
            return;
        }
        const SIZE_T base = heap_cbv_srv_uav_cpu->GetCPUDescriptorHandleForHeapStart().ptr;
        const SIZE_T offset = reinterpret_cast<SIZE_T>(handle) - base;
        const uint32_t index = static_cast<uint32_t>(offset / cbv_srv_uav_descriptor_size);
        SP_ASSERT(index < cbv_srv_uav_cpu_static_size && offset % cbv_srv_uav_descriptor_size == 0);
        cpu_view_free_list.push_back(index);
    }

    // ring allocator for transient cpu staging descriptors, wraps inside the dedicated transient zone
    // safe to wrap because transient views are consumed by CopyDescriptorsSimple before any reuse becomes observable
    uint32_t AllocateCbvSrvUavCpuTransient()
    {
        uint32_t offset = spartan::descriptors::cbv_srv_uav_cpu_transient_offset.fetch_add(1);
        return spartan::descriptors::cbv_srv_uav_cpu_static_size + (offset % spartan::descriptors::cbv_srv_uav_cpu_transient_size);
    }
    uint32_t AllocateSamplerCpu()
    {
        // reuse a freed slot first, then bump the offset
        std::lock_guard<std::mutex> lock(spartan::descriptors::sampler_free_list_mutex);
        if (!spartan::descriptors::sampler_free_list.empty())
        {
            uint32_t idx = spartan::descriptors::sampler_free_list.back();
            spartan::descriptors::sampler_free_list.pop_back();
            return idx;
        }
        const uint32_t index = spartan::descriptors::sampler_cpu_offset.fetch_add(1);
        SP_ASSERT(index < spartan::descriptors::sampler_heap_size - spartan::descriptors::sampler_count);
        return index;
    }

    void FreeSamplerCpu(uint32_t index)
    {
        std::lock_guard<std::mutex> lock(spartan::descriptors::sampler_free_list_mutex);
        spartan::descriptors::sampler_free_list.push_back(index);
    }

    uint32_t SamplerHandleToIndex(SIZE_T handle_ptr)
    {
        if (!spartan::descriptors::heap_sampler_cpu)
        {
            return UINT32_MAX;
        }
        SIZE_T base = spartan::descriptors::heap_sampler_cpu->GetCPUDescriptorHandleForHeapStart().ptr;
        if (handle_ptr < base)
        {
            return UINT32_MAX;
        }
        return static_cast<uint32_t>((handle_ptr - base) / spartan::descriptors::sampler_descriptor_size);
    }

    // Descriptor tables live until their command list completes, including across CPU frames.
    uint32_t AllocateRing(ID3D12GraphicsCommandList* owner, uint32_t count)
    {
        using namespace spartan::descriptors;
        SP_ASSERT(owner && count > 0 && count <= ring_page_size);
        lock_guard<mutex> lock(ring_mutex);
        auto& pages = ring_pages[owner];
        if (pages.empty() || pages.back().used + count > ring_page_size)
        {
            uint32_t offset;
            if (!ring_free_pages.empty())
            {
                offset = ring_free_pages.back();
                ring_free_pages.pop_back();
            }
            else
            {
                offset = zone_ring_offset.fetch_add(ring_page_size);
                SP_ASSERT_MSG(offset + ring_page_size <= zone_ring_size, "Shader-visible descriptor heap exhausted");
            }
            pages.push_back({ offset, 0 });
        }
        auto& page = pages.back();
        const uint32_t result = zone_ring_base + page.offset + page.used;
        page.used += count;
        return result;
    }

    void ReleaseRing(ID3D12GraphicsCommandList* owner)
    {
        using namespace spartan::descriptors;
        lock_guard<mutex> lock(ring_mutex);
        auto it = ring_pages.find(owner);
        if (it != ring_pages.end())
        {
            for (const auto& page : it->second)
            {
                ring_free_pages.push_back(page.offset);
            }
            ring_pages.erase(it);
        }
    }

    ID3D12CommandAllocator* GetGraphicsAllocator() { return spartan::queues::allocator_graphics; }
    ID3D12Fence*            GetGraphicsFence()     { return spartan::queues::fence_graphics; }
    uint64_t&               GetGraphicsFenceValue(){ return spartan::queues::fence_value_graphics; }
    ID3D12Fence* GetQueueFence(
        const spartan::RHI_Queue_Type type
    )
    {
        return spartan::queues::get_fence(type);
    }
    uint64_t& GetQueueFenceValue(
        const spartan::RHI_Queue_Type type
    )
    {
        return spartan::queues::get_fence_value(type);
    }
}

namespace spartan
{
    void RHI_Device::UpdateBindlessMaterials(array<RHI_Texture*, rhi_max_array_size>* textures, RHI_Buffer* parameters)
    {
        lock_guard<mutex> lock(descriptors::bindless_mutex);
        descriptors::bindless_dirty = true;
        descriptors::bindless_revision.fetch_add(1, memory_order_relaxed);
        // copy each texture's srv into the bindless_textures zone
        if (textures)
        {
            const uint32_t base    = d3d12_descriptors::GetBindlessTexturesBase();
            const uint32_t cap     = d3d12_descriptors::GetBindlessTexturesCount();
            const uint32_t count   = static_cast<uint32_t>(textures->size());
            // Initialize all null descriptors once. When a table shrinks, clear the
            // removed slots too, but leave the already-null tail untouched.
            uint32_t extent = min(count, cap);
            while (extent && !(*textures)[extent - 1])
                --extent;
            const uint32_t to_copy = max(extent, descriptors::texture_extent);
            descriptors::texture_extent = extent;
            for (auto& version : descriptors::bindless_versions)
                version.textures_dirty = true;

            for (uint32_t i = 0; i < to_copy; i++)
            {
                RHI_Texture* tex = (*textures)[i];
                if (!tex || !tex->GetRhiSrv())
                {
                    D3D12_SHADER_RESOURCE_VIEW_DESC null_srv = {};
                    null_srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                    null_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    null_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    null_srv.Texture2D.MipLevels = 1;
                    RHI_Context::device->CreateShaderResourceView(nullptr, &null_srv, d3d12_descriptors::GetBindlessCpuHandle(base + i));
                    continue;
                }
                if (RHI_CommandList* cmd_list = Cmd())
                {
                    cmd_list->PrepareTextureForSampling(tex);
                }

                // tex->GetRhiSrv() stores the cpu handle ptr of the source srv (see D3D12_Texture)
                D3D12_CPU_DESCRIPTOR_HANDLE src;
                src.ptr = reinterpret_cast<SIZE_T>(tex->GetRhiSrv());

                D3D12_CPU_DESCRIPTOR_HANDLE dst = d3d12_descriptors::GetBindlessCpuHandle(base + i);
                RHI_Context::device->CopyDescriptorsSimple(1, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
        }

        // write the material parameters structured-buffer srv at its bindless slot
        if (parameters && parameters->GetRhiResource())
        {
            const uint32_t slot = d3d12_descriptors::GetBindlessBuffersBase() + d3d12_descriptors::bindless_buffer_slot::material_parameters;

            D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
            srv_desc.Format                  = DXGI_FORMAT_UNKNOWN;
            srv_desc.ViewDimension           = D3D12_SRV_DIMENSION_BUFFER;
            srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv_desc.Buffer.NumElements      = parameters->GetElementCount();
            srv_desc.Buffer.StructureByteStride = parameters->GetStride();

            D3D12_CPU_DESCRIPTOR_HANDLE dst = d3d12_descriptors::GetBindlessCpuHandle(slot);
            RHI_Context::device->CreateShaderResourceView(static_cast<ID3D12Resource*>(parameters->GetRhiResource()), &srv_desc, dst);
        }
    }

    static void write_bindless_structured_srv(uint32_t slot, RHI_Buffer* buffer)
    {
        if (!buffer || !buffer->GetRhiResource())
        {
            return;
        }

        lock_guard<mutex> lock(descriptors::bindless_mutex);
        descriptors::bindless_dirty = true;
        descriptors::bindless_revision.fetch_add(1, memory_order_relaxed);
        D3D12_SHADER_RESOURCE_VIEW_DESC srv_desc = {};
        srv_desc.Format                     = DXGI_FORMAT_UNKNOWN;
        srv_desc.ViewDimension              = D3D12_SRV_DIMENSION_BUFFER;
        srv_desc.Shader4ComponentMapping    = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv_desc.Buffer.NumElements         = buffer->GetElementCount();
        srv_desc.Buffer.StructureByteStride = buffer->GetStride();

        const uint32_t descriptor_index = d3d12_descriptors::GetBindlessBuffersBase() + slot;
        D3D12_CPU_DESCRIPTOR_HANDLE dst  = d3d12_descriptors::GetBindlessCpuHandle(descriptor_index);
        RHI_Context::device->CreateShaderResourceView(static_cast<ID3D12Resource*>(buffer->GetRhiResource()), &srv_desc, dst);
    }

    void RHI_Device::UpdateBindlessLights(RHI_Buffer* parameters)
    {
        write_bindless_structured_srv(d3d12_descriptors::bindless_buffer_slot::light_parameters, parameters);
    }

    void RHI_Device::UpdateBindlessSamplers(const std::shared_ptr<RHI_Sampler>* samplers, uint32_t count)
    {
        if (!samplers || count == 0)
        {
            return;
        }

        lock_guard<mutex> lock(descriptors::bindless_mutex);
        descriptors::bindless_dirty = true;
        descriptors::bindless_revision.fetch_add(1, memory_order_relaxed);
        const uint32_t base_compare = d3d12_descriptors::GetSamplersCompareBase();
        const uint32_t base_sampler = d3d12_descriptors::GetSamplersBase();

        // first sampler is comparison sampler (per renderer convention) - copy into compare zone
        // others go into the regular sampler zone
        for (uint32_t i = 0; i < count; i++)
        {
            const auto& s = samplers[i];
            if (!s || !s->GetRhiResource())
            {
                continue;
            }

            D3D12_CPU_DESCRIPTOR_HANDLE src;
            src.ptr = reinterpret_cast<SIZE_T>(s->GetRhiResource());

            // index 0 is compare (Compare_depth in the enum), rest go into samplers
            uint32_t dst_index = (i == 0) ? base_compare : (base_sampler + (i - 1));
            D3D12_CPU_DESCRIPTOR_HANDLE dst = d3d12_descriptors::GetBindlessSamplerCpuHandle(dst_index);
            RHI_Context::device->CopyDescriptorsSimple(1, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        }
    }

    void RHI_Device::UpdateBindlessAABBs(RHI_Buffer* buffer)             { write_bindless_structured_srv(d3d12_descriptors::bindless_buffer_slot::aabbs, buffer); }
    void RHI_Device::UpdateBindlessDrawData(RHI_Buffer* buffer)          { write_bindless_structured_srv(d3d12_descriptors::bindless_buffer_slot::draw_data, buffer); }
    void RHI_Device::UpdateBindlessGeometryVertices(RHI_Buffer* buffer)  { write_bindless_structured_srv(d3d12_descriptors::bindless_buffer_slot::geometry_vertices, buffer); }
    void RHI_Device::UpdateBindlessGeometryIndices(RHI_Buffer* buffer)   { write_bindless_structured_srv(d3d12_descriptors::bindless_buffer_slot::geometry_indices, buffer); }
    void RHI_Device::UpdateBindlessInstances(RHI_Buffer* buffer)         { write_bindless_structured_srv(d3d12_descriptors::bindless_buffer_slot::geometry_instances, buffer); }

    void d3d12_gpu_memory::register_resource(
        ID3D12Resource* resource,
        GpuMemoryKind kind,
        const char* name,
        const GpuMemoryDetail& detail
    )
    {
        if (!resource)
        {
            return;
        }

        D3D12_RESOURCE_DESC desc = resource->GetDesc();
        D3D12_RESOURCE_ALLOCATION_INFO info =
            RHI_Context::device->GetResourceAllocationInfo(0, 1, &desc);

        GpuMemory::Register(
            resource,
            info.SizeInBytes,
            kind,
            name,
            0,
            0,
            0,
            detail
        );
    }

    void* RHI_Device::MemoryGetMappedDataFromBuffer(void* resource)
    {
        return nullptr;
    }

    void RHI_Device::MemoryBufferCreate(void*& resource, const uint64_t size, uint32_t flags_usage, uint32_t flags_memory, const void* data, const char* name, const bool transient, const bool allow_failure)
    {
        // d3d12 buffers are created directly in RHI_Buffer
    }

    void RHI_Device::MemoryBufferDestroy(void*& resource)
    {
        if (resource)
        {
            GpuMemory::Unregister(resource);
            static_cast<ID3D12Resource*>(resource)->Release();
            resource = nullptr;
        }
    }

    void RHI_Device::MemoryTextureCreate(RHI_Texture* texture)
    {
        // d3d12 textures are created directly in RHI_Texture
    }

    void RHI_Device::MemoryTextureDestroy(void*& resource)
    {
        if (resource)
        {
            GpuMemory::Unregister(resource);
            static_cast<ID3D12Resource*>(resource)->Release();
            resource = nullptr;
        }
    }

    void RHI_Device::MemoryMap(void* resource, void*& mapped_data)
    {
        if (resource)
        {
            ID3D12Resource* d3d_resource = static_cast<ID3D12Resource*>(resource);
            D3D12_RANGE read_range = { 0, 0 };
            d3d_resource->Map(0, &read_range, &mapped_data);
        }
    }

    void RHI_Device::MemoryUnmap(void* resource)
    {
        if (resource)
        {
            static_cast<ID3D12Resource*>(resource)->Unmap(0, nullptr);
        }
    }

    namespace dxgi_memory
    {
        IDXGIAdapter3* adapter          = nullptr;
        uint64_t dedicated_video_memory = 0;
        mutex query_mutex;

        bool ensure_adapter()
        {
            if (adapter)
            {
                return true;
            }
            if (!RHI_Context::device)
            {
                return false;
            }

            Microsoft::WRL::ComPtr<IDXGIFactory6> factory;
            if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
            {
                return false;
            }

            const LUID adapter_luid = RHI_Context::device->GetAdapterLuid();
            Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter1;
            if (FAILED(factory->EnumAdapterByLuid(adapter_luid, IID_PPV_ARGS(&adapter1))))
            {
                return false;
            }

            DXGI_ADAPTER_DESC1 desc = {};
            if (SUCCEEDED(adapter1->GetDesc1(&desc)))
            {
                dedicated_video_memory = static_cast<uint64_t>(desc.DedicatedVideoMemory);
            }

            if (FAILED(adapter1->QueryInterface(IID_PPV_ARGS(&adapter))))
            {
                adapter = nullptr;
                return false;
            }
            return true;
        }

        bool query(DXGI_QUERY_VIDEO_MEMORY_INFO& out)
        {
            lock_guard<mutex> lock(query_mutex);
            if (!ensure_adapter())
            {
                return false;
            }
            return SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &out));
        }

        uint64_t get_dedicated_bytes()
        {
            lock_guard<mutex> lock(query_mutex);
            ensure_adapter();
            return dedicated_video_memory;
        }

        void destroy()
        {
            lock_guard<mutex> lock(query_mutex);
            if (adapter)
            {
                adapter->Release();
                adapter = nullptr;
            }
            dedicated_video_memory = 0;
        }
    }

    HRESULT d3d12_gpu_memory::create_resource(
        D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC1& desc, ID3D12Resource** resource,
        bool bulk_geometry, const D3D12_CLEAR_VALUE* clear, UINT format_count, const DXGI_FORMAT* formats)
    {
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = type;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        const bool buffer = desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER;
        const auto create = [&]()
        {
            return RHI_Context::device->CreateCommittedResource3(
                &heap, D3D12_HEAP_FLAG_NONE, &desc, buffer ? D3D12_BARRIER_LAYOUT_UNDEFINED : D3D12_BARRIER_LAYOUT_COMMON,
                clear, nullptr, format_count, formats, IID_PPV_ARGS(resource));
        };

        // Select the world's policy from adapter capacity, independent of allocation
        // order and other applications. The low-memory path still respects live DXGI pressure.
        constexpr uint64_t mib = 1024ull * 1024;
        const uint64_t budget = GpuMemory::GetLocalBudget().ForAdapter(caps::dedicated_mib) * mib;
        // Serialize the usage check with the commitment. Parallel load jobs must not all
        // spend the same headroom. DXGI includes old resources still awaiting a GPU fence.
        static mutex placement_mutex;
        unique_lock lock(placement_mutex, defer_lock);
        if (budget && caps::discrete_memory && (type == D3D12_HEAP_TYPE_DEFAULT || type == D3D12_HEAP_TYPE_GPU_UPLOAD))
        {
            lock.lock();
            const uint64_t size = RHI_Context::device->GetResourceAllocationInfo2(0, 1, &desc, nullptr).SizeInBytes;
            DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
            const bool known = dxgi_memory::query(memory);
            // DXR acceleration structures require default heaps. Reserve their outstanding
            // share up front, including simultaneous compacted and source pages. Once
            // committed they already count towards CurrentUsage. Keep separate room for
            // swapchain images, upscalers and driver allocations outside the RHI.
            const uint64_t limit = min(budget, memory.Budget);
            const uint64_t as_budget = RHI_Device::Caps().ray_tracing ? min(1024 * mib, limit / 4) : 0;
            const uint64_t as_used = GpuMemory::GetAllocatedBytes(GpuMemoryKind::AccelerationStructure);
            const uint64_t reserve = min(384 * mib, limit / 4) + as_budget - min(as_used, as_budget);
            const bool fits = known && memory.CurrentUsage < limit - reserve && size <= limit - reserve - memory.CurrentUsage;

            // Large world arenas can double during growth. Keep these in GPU-addressable
            // system memory from their first upload, leaving local bandwidth for culling,
            // acceleration structures and render targets. No vertex or texture data changes.
            const bool acceleration_structure = (desc.Flags & D3D12_RESOURCE_FLAG_RAYTRACING_ACCELERATION_STRUCTURE) != 0;
            if (!acceleration_structure && (!fits || (bulk_geometry && size >= 32 * mib)))
            {
                if (type == D3D12_HEAP_TYPE_GPU_UPLOAD)
                {
                    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
                }
                else
                {
                    heap.Type = D3D12_HEAP_TYPE_CUSTOM;
                    heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE;
                    heap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
                }
            }
        }

        // The CPU-visible BAR can fill independently of the local memory budget.
        HRESULT hr = create();
        if (FAILED(hr) && heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD)
        {
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            hr = create();
        }
        if (SUCCEEDED(hr) && bulk_geometry && caps::discrete_memory && desc.Width >= 32 * mib)
        {
            SP_LOG_INFO("Geometry buffer %.1f MiB in %s (dedicated %llu MiB, world limit %llu MiB, 0 = driver policy)",
                static_cast<double>(desc.Width) / mib, heap.MemoryPoolPreference == D3D12_MEMORY_POOL_L0 ? "system RAM" : "VRAM",
                static_cast<unsigned long long>(caps::dedicated_mib), static_cast<unsigned long long>(budget / mib));
        }
        return hr;
    }

    uint64_t RHI_Device::MemoryGetAllocatedMb()
    {
        DXGI_QUERY_VIDEO_MEMORY_INFO memory_info = {};
        return dxgi_memory::query(memory_info) ? (memory_info.CurrentUsage / (1024ull * 1024ull)) : 0;
    }

    uint64_t RHI_Device::MemoryGetAvailableMb()
    {
        // match Vulkan: return the driver budget for this process (used by texture streaming auto-budget)
        DXGI_QUERY_VIDEO_MEMORY_INFO memory_info = {};
        return dxgi_memory::query(memory_info) ? (memory_info.Budget / (1024ull * 1024ull)) : 0;
    }

    uint64_t RHI_Device::MemoryGetTotalMb()
    {
        // match Vulkan: return total physical device-local VRAM
        const uint64_t dedicated = dxgi_memory::get_dedicated_bytes();
        if (dedicated > 0)
        {
            return dedicated / (1024ull * 1024ull);
        }
        DXGI_QUERY_VIDEO_MEMORY_INFO memory_info = {};
        return dxgi_memory::query(memory_info) ? (memory_info.Budget / (1024ull * 1024ull)) : 0;
    }

    // staging buffer pool - pools small transient upload buffers, releases large ones immediately on retirement
    namespace staging
    {
        struct Entry
        {
            ID3D12Resource* buffer = nullptr;
            uint64_t size          = 0;
            bool in_use            = false;
            bool vertex_upload     = false;
            uint64_t last_release  = 0;
        };
        constexpr uint64_t max_pooled_buffer_size = 16ull * 1024ull * 1024ull;
        constexpr uint64_t max_pooled_total_bytes = 128ull * 1024ull * 1024ull;
        vector<Entry> pool;
        uint64_t free_bytes = 0;
        uint64_t release_order = 0;
        mutex mutex_pool;
    }

    void* RHI_Device::StagingBufferAcquire(uint64_t size, bool vertex_upload)
    {
        unique_lock<mutex> lock(staging::mutex_pool);

        // find the smallest free entry that fits without wasting a huge buffer on a tiny upload
        const uint64_t max_fit = max<uint64_t>(size * 2, 64ull * 1024ull);
        size_t best_index      = staging::pool.size();
        uint64_t best_size     = UINT64_MAX;
        for (size_t i = 0; i < staging::pool.size(); i++)
        {
            const auto& entry = staging::pool[i];
            // Keep streaming and acceleration structure uploads from borrowing
            // next frame's pose allocation. Both share the same eviction budget.
            if (!entry.in_use && entry.vertex_upload == vertex_upload && entry.size >= size && entry.size <= max_fit && entry.size < best_size)
            {
                best_index = i;
                best_size  = entry.size;
            }
        }
        if (best_index < staging::pool.size())
        {
            auto& entry = staging::pool[best_index];
            entry.in_use = true;
            staging::free_bytes -= min(staging::free_bytes, entry.size);
            return entry.buffer;
        }

        // Leave headroom for the next full TLAS geometry table. Exact-sized
        // resources would fall out of the pool on every small increase in
        // instance count. Only the requested bytes are mapped and copied.
        constexpr uint64_t bin = 512ull * 1024;
        if (size > bin && size <= staging::max_pooled_buffer_size)
            size = (size + bin - 1) & ~(bin - 1);

        // A texture worker can spend milliseconds creating a large upload heap.
        // Let geometry uploads reuse the pool while this resource is still private.
        lock.unlock();
        D3D12_HEAP_PROPERTIES props = {};
        props.Type = D3D12_HEAP_TYPE_UPLOAD;

        D3D12_RESOURCE_DESC1 desc = {};
        desc.Dimension          = D3D12_RESOURCE_DIMENSION_BUFFER;
        desc.Width              = size;
        desc.Height             = 1;
        desc.DepthOrArraySize   = 1;
        desc.MipLevels          = 1;
        desc.Format             = DXGI_FORMAT_UNKNOWN;
        desc.SampleDesc.Count   = 1;
        desc.Layout             = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        ID3D12Resource* upload_buffer = nullptr;
        if (FAILED(RHI_Context::device->CreateCommittedResource3(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0, nullptr, IID_PPV_ARGS(&upload_buffer))))
        {
            return nullptr;
        }

        d3d12_state::SetIsBuffer(upload_buffer, true);
        d3d12_state::SetSubresourceCount(upload_buffer, 1);
        d3d12_gpu_memory::register_resource(upload_buffer, GpuMemoryKind::Upload, "staging");
        lock.lock();
        staging::pool.push_back({ upload_buffer, size, true, vertex_upload });
        return upload_buffer;
    }

    void RHI_Device::StagingBufferRelease(void* buffer)
    {
        if (!buffer)
        {
            return;
        }

        unique_lock<mutex> lock(staging::mutex_pool);
        for (size_t i = 0; i < staging::pool.size(); i++)
        {
            auto& entry = staging::pool[i];
            if (entry.buffer == buffer)
            {
                if (entry.size > staging::max_pooled_buffer_size)
                {
                    ID3D12Resource* retired = entry.buffer;
                    staging::pool[i] = staging::pool.back();
                    staging::pool.pop_back();
                    lock.unlock();
                    d3d12_state::RemoveState(retired);
                    GpuMemory::Unregister(retired);
                    retired->Release();
                    return;
                }

                // Loading can fill the pool with texture sizes never used in play.
                // Keep the latest retirements so recurring pose and TLAS uploads
                // do not allocate committed resources every frame. Sort only on
                // overflow, with the oldest completed buffers at the back.
                SP_ASSERT(entry.in_use);
                entry.in_use = false;
                entry.last_release = ++staging::release_order;
                staging::free_bytes += entry.size;
                if (staging::free_bytes <= staging::max_pooled_total_bytes)
                    return;

                sort(staging::pool.begin(), staging::pool.end(), [](const staging::Entry& a, const staging::Entry& b)
                {
                    return a.in_use != b.in_use ? a.in_use : a.last_release > b.last_release;
                });
                vector<ID3D12Resource*> retired;
                while (staging::free_bytes > staging::max_pooled_total_bytes)
                {
                    const auto& oldest = staging::pool.back();
                    SP_ASSERT(!oldest.in_use);
                    staging::free_bytes -= oldest.size;
                    retired.push_back(oldest.buffer);
                    staging::pool.pop_back();
                }
                lock.unlock();
                for (ID3D12Resource* resource : retired)
                {
                    d3d12_state::RemoveState(resource);
                    GpuMemory::Unregister(resource);
                    resource->Release();
                }
                return;
            }
        }
    }

    void RHI_Device::StagingBufferPoolDestroy()
    {
        lock_guard<mutex> lock(staging::mutex_pool);
        for (auto& entry : staging::pool)
        {
            if (entry.buffer)
            {
                d3d12_state::RemoveState(entry.buffer);
                GpuMemory::Unregister(entry.buffer);
                entry.buffer->Release();
            }
        }
        staging::pool.clear();
        staging::free_bytes = 0;
        staging::release_order = 0;
    }

    void RHI_Device::GetOrCreatePipeline(RHI_PipelineState& pso, RHI_Pipeline*& pipeline, std::shared_ptr<RHI_Pipeline>* pending)
    {
        SP_ASSERT(pso.GetHash() != 0);

        lock_guard<mutex> lock(descriptors::pipeline_mutex);

        uint64_t hash = pso.GetHash();
        auto it = descriptors::pipelines.find(hash);
        if (it == descriptors::pipelines.end())
        {
            it = descriptors::pipelines.emplace(make_pair(hash, make_shared<RHI_Pipeline>(pso))).first;
        }

        pipeline = it->second->IsReady() && it->second->GetRhiResource() ? it->second.get() : nullptr;
        if (pending)
            *pending = pipeline ? nullptr : it->second;
    }

    uint32_t RHI_Device::GetPipelineCount()
    {
        lock_guard<mutex> lock(descriptors::pipeline_mutex);
        return static_cast<uint32_t>(descriptors::pipelines.size());
    }

    uint32_t RHI_Device::GetPipelineCompilingCount()
    {
        lock_guard<mutex> lock(descriptors::pipeline_mutex);
        uint32_t count = 0;
        for (const auto& [hash, pipeline] : descriptors::pipelines)
        {
            count += pipeline && !pipeline->IsReady() ? 1 : 0;
        }
        return count;
    }

    void* RHI_Device::GetPipelineCache()
    {
        // create pipeline library from disk cache on first request, empty blob is valid when no cache exists
        std::call_once(pipeline_library::init_flag, []()
        {
            // The library has no eviction API. Start fresh periodically rather
            // than growing without bound as shader edits add new versions.
            using namespace pipeline_library;
            constexpr size_t max_cache_bytes = 256ull * 1024 * 1024;
            error_code ec;
            if (filesystem::file_size(cache_path(), ec) > max_cache_bytes || ec ||
                !generated_cache::Load(cache_path(), cache_version, disk_keys, cache_bytes) || cache_bytes.empty())
            {
                disk_keys.clear();
                cache_bytes.clear();
            }

            const void* initial_data  = pipeline_library::cache_bytes.empty() ? nullptr : pipeline_library::cache_bytes.data();
            const SIZE_T initial_size = pipeline_library::cache_bytes.size();
            HRESULT hr = RHI_Context::device->CreatePipelineLibrary(initial_data, initial_size, IID_PPV_ARGS(&pipeline_library::lib));
            if (FAILED(hr) && initial_size > 0)
            {
                // stale cache from another driver/device, fall back to an empty library
                pipeline_library::cache_bytes.clear();
                pipeline_library::disk_keys.clear();
                hr = RHI_Context::device->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&pipeline_library::lib));
            }

            if (FAILED(hr))
            {
                // unsupported, drivers without pipeline library support fail this with ERROR_UNSUPPORTED
                pipeline_library::lib = nullptr;
                pipeline_library::disk_keys.clear();
            }
        });

        return pipeline_library::lib;
    }

    void RHI_Device::SetResourceName(void* resource, const RHI_Resource_Type resource_type, const char* name)
    {
        if (resource && name)
        {
            d3d12_utility::debug::set_name(resource, name);
        }
    }

    void RHI_Device::MarkerBegin(RHI_CommandList* cmd_list, const char* name, const math::Vector4& color)
    {
        if (!cvar_debug_gpu_marking.GetValue() || !cmd_list || !name)
        {
            return;
        }

        ID3D12GraphicsCommandList* d3d_cmd_list = static_cast<ID3D12GraphicsCommandList*>(cmd_list->GetRhiResource());
        if (!d3d_cmd_list)
        {
            return;
        }

        // PIX_EVENT_ANSI_VERSION encoding: data is a null-terminated ansi string
        const size_t length = strnlen_s(name, 256);
        d3d_cmd_list->BeginEvent(PIX_EVENT_ANSI_VERSION, name, static_cast<UINT>(length + 1));
    }

    void RHI_Device::MarkerEnd(RHI_CommandList* cmd_list)
    {
        if (!cvar_debug_gpu_marking.GetValue() || !cmd_list)
        {
            return;
        }

        ID3D12GraphicsCommandList* d3d_cmd_list = static_cast<ID3D12GraphicsCommandList*>(cmd_list->GetRhiResource());
        if (!d3d_cmd_list)
        {
            return;
        }

        d3d_cmd_list->EndEvent();
    }

    void RHI_Device::SetVariableRateShading(const RHI_CommandList* cmd_list, const bool enabled)
    {
        if (!m_caps.vrs || !cmd_list)
        {
            return;
        }

        ID3D12GraphicsCommandList7* cmd_list7 = static_cast<ID3D12GraphicsCommandList7*>(cmd_list->GetRhiResource());
        if (!cmd_list7)
        {
            return;
        }
        if (cmd_list->m_vrs_valid && cmd_list->m_vrs_enabled == enabled)
        {
            return;
        }

        cmd_list->m_vrs_enabled = enabled;
        cmd_list->m_vrs_valid   = true;

        if (enabled)
        {
            // combiner: PASSTHROUGH for the per-draw rate (x), OVERRIDE for the per-image (y) so the image always wins
            const D3D12_SHADING_RATE_COMBINER combiners[2] =
            {
                D3D12_SHADING_RATE_COMBINER_PASSTHROUGH,
                D3D12_SHADING_RATE_COMBINER_OVERRIDE
            };
            cmd_list7->RSSetShadingRate(D3D12_SHADING_RATE_1X1, combiners);

            // the image binding requires a per-pso vrs input texture, set in Renderer_Passes via pso.vrs_input_texture
            // we rely on the command list path to call cmd_list7->RSSetShadingRateImage with the texture's resource at pass-bind time
        }
        else
        {
            cmd_list7->RSSetShadingRate(D3D12_SHADING_RATE_1X1, nullptr);
            cmd_list7->RSSetShadingRateImage(nullptr);
        }
    }

    void* RHI_Device::GetDescriptorSet(const RHI_Device_Bindless_Resource resource_type) { return nullptr; }
    void* RHI_Device::GetDescriptorSetLayout(const RHI_Device_Bindless_Resource resource_type) { return nullptr; }

    // maps an rhi descriptor to its root parameter slot, mirroring create_root_signature_bindless above
    uint32_t RHI_Device::GetDescriptorType(const RHI_Descriptor& descriptor)
    {
        switch (descriptor.type)
        {
            case RHI_Descriptor_Type::ConstantBuffer:        return 0; // CBV b0
            case RHI_Descriptor_Type::PushConstantBuffer:    return 1; // 32-bit constants b1
            case RHI_Descriptor_Type::Image:                 return 2; // SRV table space0
            case RHI_Descriptor_Type::TextureStorage:        return 3; // UAV table space0
            case RHI_Descriptor_Type::StructuredBuffer:      return 2; // SRV table space0 (structured buffers are SRVs)
            case RHI_Descriptor_Type::AccelerationStructure: return 2; // SRV table space0 (tlas srv)
            default:                                         return 0;
        }
    }

    uint64_t RHI_Device::GetBufferDeviceAddress(void* buffer)
    {
        if (buffer)
        {
            return static_cast<ID3D12Resource*>(buffer)->GetGPUVirtualAddress();
        }
        return 0;
    }
}
