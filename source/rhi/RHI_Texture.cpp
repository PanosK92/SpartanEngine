/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ================================
#include "pch.h"
#include <fstream>
#include <SDL3/SDL_iostream.h>
#include "RHI_Texture.h"
#include "RHI_TextureStreaming.h"
#include "RHI_Buffer.h"
#include "RHI_Device.h"
#include "RHI_Shader.h"
#include "RHI_CommandList.h"
#include "ThreadPool.h"
#include "../rendering/Renderer.h"
#include "../rendering/Renderer_Buffers.h"
#include "../resource/import/ImageImporter.h"
#include "../resource/ProjectPaths.h"
#include "../core/ProgressTracker.h"
#include "../error_handling/Breadcrumbs.h"
#include "../geometry/GeneratedCache.h"
#include "../world/World.h"
#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif
//===========================================

//= NAMESPACES =====
using namespace std;
//==================

namespace spartan
{
    namespace gpu_compression
    {
        static string resolve_texture_cache_directory(const string& file_path)
        {
            const string& resources = World::GetResourceDirectory();
            if (!resources.empty())
            {
                const auto file = filesystem::path(file_path).lexically_normal().generic_string();
                const bool local = resources == "./" ? project_paths::is_content(file) : file.starts_with(resources);
                if (file.empty() || local)
                {
                    return generated_cache::Root(resources).generic_string();
                }
            }

            // Shared textures are reused across worlds, independently of the active world's bake cache.
            return (filesystem::path(FileSystem::GetExecutableDirectory()) / "cache/textures").generic_string();
        }

        static filesystem::path texture_cache_path(const string& directory, const char* category, uint64_t key)
        {
            return filesystem::path(directory) / category / (to_string(key) + ".bin");
        }

        static mutex compress_mutex;
        static chrono::steady_clock::time_point last_compression;

        // transient buffers pooled across compress calls, per texture vmaCreateBuffer churn thrashes device memory
        namespace pool
        {
            // device local input buffer for compressed shaders to read from fast vram
            static shared_ptr<RHI_Buffer> input;
            // device local output, one buffer per shader struct stride so d3d12 uav stride matches
            static shared_ptr<RHI_Buffer> output;
            static shared_ptr<RHI_Buffer> output_bc1;
            // host visible readback buffer mapped into cpu memory
            static shared_ptr<RHI_Buffer> readback;
            // host visible staging buffer used to upload pixel data to input
            static shared_ptr<RHI_Buffer> staging;

            static uint32_t input_capacity_pixels      = 0;
            static uint32_t staging_capacity_pixels    = 0;
            static uint32_t output_capacity_blocks     = 0;
            static uint32_t output_bc1_capacity_blocks = 0;
            static uint32_t readback_capacity_blocks   = 0;

            constexpr uint32_t output_stride_bytes     = sizeof(uint32_t) * 4;
            constexpr uint32_t output_bc1_stride_bytes = sizeof(uint32_t) * 2;

            void release()
            {
                input.reset();
                output.reset();
                output_bc1.reset();
                readback.reset();
                staging.reset();
                input_capacity_pixels      = 0;
                staging_capacity_pixels    = 0;
                output_capacity_blocks     = 0;
                output_bc1_capacity_blocks = 0;
                readback_capacity_blocks   = 0;
            }
        }

        // grow each pool buffer with a 1.5x headroom factor so consecutive larger textures
        // don't trigger a fresh allocation per texture
        static uint32_t grow_capacity(uint32_t current, uint32_t needed)
        {
            uint32_t headroom = current + (current >> 1);
            return max(needed, headroom);
        }

        static bool ensure_pool_capacity(uint32_t input_pixels, uint32_t output_blocks, uint32_t output_stride)
        {
            auto fail = [](const char* name, const bool has_resource, const bool has_mapped, const uint64_t size) -> bool
            {
                SP_LOG_ERROR("gpu compression pool '%s' failed (resource=%s, mapped=%s, size=%llu)",
                    name,
                    has_resource ? "ok" : "null",
                    has_mapped ? "ok" : "null",
                    size);
                return false;
            };

            if (!pool::input || pool::input_capacity_pixels < input_pixels)
            {
                uint32_t new_cap = grow_capacity(pool::input_capacity_pixels, input_pixels);
                pool::input = make_shared<RHI_Buffer>(
                    RHI_Buffer_Type::Storage,
                    static_cast<uint32_t>(sizeof(uint32_t)),
                    new_cap,
                    nullptr, false,
                    "compress_input"
                );
                if (!pool::input->GetRhiResource())
                {
                    const uint64_t size = pool::input->GetObjectSize();
                    pool::input.reset();
                    pool::input_capacity_pixels = 0;
                    return fail("compress_input", false, false, size);
                }
                pool::input_capacity_pixels = new_cap;
            }

            if (!pool::staging || pool::staging_capacity_pixels < input_pixels)
            {
                uint32_t new_cap = grow_capacity(pool::staging_capacity_pixels, input_pixels);
                pool::staging = make_shared<RHI_Buffer>(
                    RHI_Buffer_Type::Upload,
                    static_cast<uint32_t>(sizeof(uint32_t)),
                    new_cap,
                    nullptr, true,
                    "compress_staging"
                );
                if (!pool::staging->GetRhiResource() || !pool::staging->GetMappedData())
                {
                    const bool has_resource = pool::staging->GetRhiResource() != nullptr;
                    const bool has_mapped   = pool::staging->GetMappedData() != nullptr;
                    const uint64_t size     = pool::staging->GetObjectSize();
                    pool::staging.reset();
                    pool::staging_capacity_pixels = 0;
                    return fail("compress_staging", has_resource, has_mapped, size);
                }
                pool::staging_capacity_pixels = new_cap;
            }

            const bool is_bc1 = output_stride == pool::output_bc1_stride_bytes;
            shared_ptr<RHI_Buffer>& output_buffer = is_bc1 ? pool::output_bc1 : pool::output;
            uint32_t& output_capacity             = is_bc1 ? pool::output_bc1_capacity_blocks : pool::output_capacity_blocks;
            const char* output_name               = is_bc1 ? "compress_output_bc1" : "compress_output";
            if (!output_buffer || output_capacity < output_blocks)
            {
                uint32_t new_cap = grow_capacity(output_capacity, output_blocks);
                output_buffer = make_shared<RHI_Buffer>(
                    RHI_Buffer_Type::Storage,
                    output_stride,
                    new_cap,
                    nullptr, false,
                    output_name
                );
                if (!output_buffer->GetRhiResource())
                {
                    const uint64_t size = output_buffer->GetObjectSize();
                    output_buffer.reset();
                    output_capacity = 0;
                    return fail(output_name, false, false, size);
                }
                output_capacity = new_cap;
            }

            if (!pool::readback || pool::readback_capacity_blocks < output_blocks)
            {
                uint32_t new_cap = grow_capacity(pool::readback_capacity_blocks, output_blocks);
                pool::readback = make_shared<RHI_Buffer>(
                    RHI_Buffer_Type::Readback,
                    pool::output_stride_bytes,
                    new_cap,
                    nullptr, true,
                    "compress_readback"
                );
                if (!pool::readback->GetRhiResource() || !pool::readback->GetMappedData())
                {
                    const bool has_resource = pool::readback->GetRhiResource() != nullptr;
                    const bool has_mapped   = pool::readback->GetMappedData() != nullptr;
                    const uint64_t size     = pool::readback->GetObjectSize();
                    pool::readback.reset();
                    pool::readback_capacity_blocks = 0;
                    return fail("compress_readback", has_resource, has_mapped, size);
                }
                pool::readback_capacity_blocks = new_cap;
            }

            return true;
        }

        void shutdown()
        {
            lock_guard<mutex> lock(compress_mutex);
            pool::release();
        }

        bool compress(RHI_Texture* texture, RHI_Format target_format)
        {
            SP_ASSERT(texture != nullptr);

            #if defined(__EMSCRIPTEN__)
            // material_layers resamples every browser material texture to rgba8, skipping synchronous gpu readback keeps wasm free of jspi/asyncify
            return false;
            #endif

            if (RHI_Device::IsDeviceLost() || !RHI_Device::Caps().bc_compression)
            {
                return false;
            }

            // select shader based on target format
            Renderer_Shader shader_type;
            uint32_t output_element_size = 0; // bytes per compressed block in the output buffer
            uint32_t block_bytes         = 0; // bytes per compressed block on disk
            const char* pso_name         = nullptr;
            switch (target_format)
            {
                case RHI_Format::BC1_Unorm:
                    shader_type         = Renderer_Shader::texture_compress_bc1_c;
                    output_element_size = sizeof(uint32_t) * 2; // uint2
                    block_bytes         = 8;
                    pso_name            = "texture_compress_bc1";
                    break;
                case RHI_Format::BC3_Unorm:
                    shader_type         = Renderer_Shader::texture_compress_bc3_c;
                    output_element_size = sizeof(uint32_t) * 4; // uint4
                    block_bytes         = 16;
                    pso_name            = "texture_compress_bc3";
                    break;
                case RHI_Format::BC5_Unorm:
                    shader_type         = Renderer_Shader::texture_compress_bc5_c;
                    output_element_size = sizeof(uint32_t) * 4; // uint4
                    block_bytes         = 16;
                    pso_name            = "texture_compress_bc5";
                    break;
                case RHI_Format::BC7_Unorm:
                    shader_type         = Renderer_Shader::texture_compress_bc7_c;
                    output_element_size = sizeof(uint32_t) * 4; // uint4
                    block_bytes         = 16;
                    pso_name            = "texture_compress_bc7";
                    break;
                default:
                    return false;
            }

            RHI_Shader* shader = Renderer::GetShader(shader_type);
            if (!shader || !shader->IsCompiled())
            {
                return false;
            }

            lock_guard<mutex> lock(compress_mutex);

            // Start the asynchronous PSO while allocating and filling the mip
            // buffers. Large first-use textures otherwise always miss the cache.
            RHI_PipelineState pso;
            pso.name = pso_name;
            pso.shaders[static_cast<uint32_t>(RHI_Shader_Type::Compute)] = shader;
            pso.Prepare();
            RHI_Pipeline* pipeline = nullptr;
            RHI_Device::GetOrCreatePipeline(pso, pipeline);
            last_compression = chrono::steady_clock::now();

            char marker[128];
            snprintf(marker, sizeof(marker), "texture_compress_gpu: %s", texture->GetObjectName().c_str());
            Breadcrumbs::BeginMarker(marker);

            const uint32_t width     = texture->GetWidth();
            const uint32_t height    = texture->GetHeight();
            const uint32_t mip_count = texture->GetMipCount();

            uint32_t total_blocks       = 0;
            uint32_t total_input_pixels = 0;
            vector<uint32_t> mip_output_offsets(mip_count);
            vector<uint32_t> mip_input_offsets(mip_count);
            vector<uint32_t> mip_widths(mip_count);
            vector<uint32_t> mip_blocks_x(mip_count);
            vector<uint32_t> mip_block_counts(mip_count);
            for (uint32_t mip = 0; mip < mip_count; mip++)
            {
                uint32_t mip_w = max(1u, width >> mip);
                uint32_t mip_h = max(1u, height >> mip);

                mip_output_offsets[mip] = total_blocks;
                mip_input_offsets[mip]  = total_input_pixels;
                mip_widths[mip]         = mip_w;
                mip_blocks_x[mip]       = max(1u, (mip_w + 3) / 4);
                uint32_t blocks_y       = max(1u, (mip_h + 3) / 4);
                mip_block_counts[mip]   = mip_blocks_x[mip] * blocks_y;
                total_blocks           += mip_block_counts[mip];
                total_input_pixels     += mip_w * mip_h;
            }

            if (total_blocks == 0)
            {
                Breadcrumbs::EndMarker(); // compress_gpu
                return false;
            }

            // One thread compresses a complete 4x4 block. Tile large mips across dispatch rows.
            constexpr uint32_t max_groups_per_axis = 65535;
            auto group_count = [](uint32_t blocks)
            {
                constexpr uint32_t group_size = pass_texture_compress::blocks_per_group;
                return (blocks + group_size - 1) / group_size;
            };
            if (group_count(mip_block_counts[0]) > static_cast<uint64_t>(max_groups_per_axis) * max_groups_per_axis)
            {
                Breadcrumbs::EndMarker(); // compress_gpu
                return false;
            }

            // bail out if we don't have enough vram headroom, accounts for the worst case
            // pool grow that would happen this call (input + staging + output + readback)
            {
                const bool is_bc1 = output_element_size == pool::output_bc1_stride_bytes;
                uint32_t& output_capacity = is_bc1 ? pool::output_bc1_capacity_blocks : pool::output_capacity_blocks;
                uint32_t input_grow    = (pool::input_capacity_pixels    < total_input_pixels) ? grow_capacity(pool::input_capacity_pixels,    total_input_pixels) - pool::input_capacity_pixels    : 0;
                uint32_t staging_grow  = (pool::staging_capacity_pixels  < total_input_pixels) ? grow_capacity(pool::staging_capacity_pixels,  total_input_pixels) - pool::staging_capacity_pixels  : 0;
                uint32_t output_grow   = (output_capacity                < total_blocks)       ? grow_capacity(output_capacity,                total_blocks)       - output_capacity                : 0;
                uint32_t readback_grow = (pool::readback_capacity_blocks < total_blocks)       ? grow_capacity(pool::readback_capacity_blocks, total_blocks)       - pool::readback_capacity_blocks : 0;

                uint64_t additional_bytes = static_cast<uint64_t>(input_grow + staging_grow) * sizeof(uint32_t)
                                          + static_cast<uint64_t>(output_grow) * output_element_size
                                          + static_cast<uint64_t>(readback_grow) * pool::output_stride_bytes;
                uint64_t required_mb      = additional_bytes / (1024 * 1024);
                if (required_mb > 0 && RHI_Device::MemoryGetAvailableMb() < required_mb + 256)
                {
                    Breadcrumbs::EndMarker(); // compress_gpu
                    return false;
                }
            }

            Breadcrumbs::BeginMarker("texture_compress_gpu_buffer_create");

            if (!ensure_pool_capacity(total_input_pixels, total_blocks, output_element_size))
            {
                SP_LOG_ERROR("failed to acquire gpu compression pool buffers");
                Breadcrumbs::EndMarker(); // buffer_create
                Breadcrumbs::EndMarker(); // compress_gpu
                return false;
            }

            // pack all mip pixel data into the staging buffer at the offsets the shader expects
            uint64_t staging_size = static_cast<uint64_t>(total_input_pixels) * sizeof(uint32_t);
            uint32_t* staging_dst = static_cast<uint32_t*>(pool::staging->GetMappedData());
            for (uint32_t mip = 0; mip < mip_count; mip++)
            {
                RHI_Texture_Mip* mip_data = texture->GetMip(0, mip);
                if (!mip_data || mip_data->bytes.empty())
                {
                    Breadcrumbs::EndMarker(); // buffer_create
                    Breadcrumbs::EndMarker(); // compress_gpu
                    return false;
                }

                uint32_t mip_w       = mip_widths[mip];
                uint32_t mip_h       = max(1u, height >> mip);
                uint32_t pixel_count = mip_w * mip_h;
                memcpy(staging_dst + mip_input_offsets[mip], mip_data->bytes.data(), pixel_count * sizeof(uint32_t));
            }

            Breadcrumbs::EndMarker(); // buffer_create

            if (!pipeline)
            {
                RHI_Device::GetOrCreatePipeline(pso, pipeline);
                if (!pipeline)
                {
                    Breadcrumbs::EndMarker(); // compress_gpu
                    return false;
                }
            }

            // one cmd list for the copy, every mip dispatch and the readback, each mip writes a disjoint slice so only the boundaries need barriers
            Breadcrumbs::BeginMarker("texture_compress_gpu_dispatch");
            {
                RHI_CommandList* cmd_list = RHI_CommandList::ImmediateExecutionBegin(RHI_Queue_Type::Compute);
                if (!cmd_list)
                {
                    Breadcrumbs::EndMarker(); // dispatch
                    Breadcrumbs::EndMarker(); // compress_gpu
                    return false;
                }

                RHI_CommandList::CopyBuffer(pool::staging.get(), pool::input.get(), staging_size);
                RHI_CommandList::PrepareBufferForCompute(pool::input.get());

                RHI_CommandList::SetShader(shader, pso_name);

                RHI_CommandList::SetBuffer(static_cast<uint32_t>(Renderer_BindingsUav::compress_input), pool::input.get());
                const bool is_bc1 = target_format == RHI_Format::BC1_Unorm;
                const uint32_t output_slot = static_cast<uint32_t>(is_bc1 ? Renderer_BindingsUav::compress_output_bc1 : Renderer_BindingsUav::compress_output);
                RHI_Buffer* output_buffer = is_bc1 ? pool::output_bc1.get() : pool::output.get();
                RHI_CommandList::SetBuffer(output_slot, output_buffer);

                // dispatch from smallest to largest mip so the shader pipeline is warm by the
                // time the heaviest dispatch runs
                for (int mip = static_cast<int>(mip_count) - 1; mip >= 0; mip--)
                {
                    uint32_t mip_h = max(1u, height >> mip);

                    uint32_t total_groups = group_count(mip_block_counts[mip]);
                    uint32_t dispatch_x   = min(total_groups, max_groups_per_axis);
                    uint32_t dispatch_y   = (total_groups + dispatch_x - 1) / dispatch_x;

                    Pcb_Pass pass = {};
                    pass.set(pass_texture_compress::block_count_x, mip_blocks_x[mip]);
                    pass.set(pass_texture_compress::block_count, mip_block_counts[mip]);
                    pass.set(pass_texture_compress::input_offset, mip_input_offsets[mip]);
                    pass.set(pass_texture_compress::output_offset, mip_output_offsets[mip]);
                    pass.set(pass_texture_compress::mip_width, mip_widths[mip]);
                    pass.set(pass_texture_compress::mip_height, mip_h);
                    pass.set(pass_texture_compress::groups_per_row, dispatch_x);

                    RHI_CommandList::PushConstants(pass);
                    RHI_CommandList::Dispatch(dispatch_x, dispatch_y, 1);
                }

                RHI_CommandList::PrepareBufferForReadback(output_buffer);

                uint64_t copy_size = static_cast<uint64_t>(total_blocks) * output_element_size;
                RHI_CommandList::CopyBuffer(output_buffer, pool::readback.get(), copy_size);

                RHI_CommandList::ImmediateExecutionEnd(cmd_list);
            }
            Breadcrumbs::EndMarker(); // dispatch

            if (RHI_Device::IsDeviceLost())
            {
                Breadcrumbs::EndMarker(); // compress_gpu
                return false;
            }

            Breadcrumbs::BeginMarker("texture_compress_gpu_readback");

            void* mapped = pool::readback->GetMappedData();
            if (!mapped)
            {
                SP_LOG_ERROR("gpu compression readback buffer has no mapped data");
                Breadcrumbs::EndMarker(); // readback
                Breadcrumbs::EndMarker(); // compress_gpu
                return false;
            }

            for (uint32_t mip = 0; mip < mip_count; mip++)
            {
                const uint32_t mip_size_bytes = mip_block_counts[mip] * block_bytes;
                const auto* src = static_cast<const std::byte*>(mapped) + mip_output_offsets[mip] * output_element_size;

                RHI_Texture_Mip* mip_data = texture->GetMip(0, mip);
                if (mip_data)
                {
                    // Streaming retains this chain. Resizing in place would also
                    // retain the original RGBA allocation for every compressed mip.
                    mip_data->bytes = vector<std::byte>(src, src + mip_size_bytes);
                }
            }
            Breadcrumbs::EndMarker(); // readback

            texture->SetFormat(target_format);

            Breadcrumbs::EndMarker(); // compress_gpu
            return true;
        }
    }

    namespace mips
    {
        void downsample_bilinear(const vector<std::byte>& input, vector<std::byte>& output, uint32_t width, uint32_t height)
        {
            constexpr uint32_t channels = 4; // RGBA32 - engine standard

            // calculate new dimensions (halving both width and height)
            uint32_t new_width  = width  >> 1;
            uint32_t new_height = height >> 1;

            // ensure minimum size
            if (new_width < 1)
            {
                new_width = 1;
            }
            if (new_height < 1)
            {
                new_height = 1;
            }

            // bilinear downsample, rows are independent so parallelize across rows
            // small mips are too cheap to parallelize, fall back to sequential
            auto process_rows = [&](uint32_t y_start, uint32_t y_end)
            {
                for (uint32_t y = y_start; y < y_end; y++)
                {
                    for (uint32_t x = 0; x < new_width; x++)
                    {
                        uint32_t src_idx              = (y * 2 * width + x * 2) * channels;
                        uint32_t src_idx_right        = src_idx + channels;
                        uint32_t src_idx_bottom       = src_idx + (width * channels);
                        uint32_t src_idx_bottom_right = src_idx + (width * channels) + channels;
                        uint32_t dst_idx              = (y * new_width + x) * channels;

                        for (uint32_t c = 0; c < channels; c++)
                        {
                            uint32_t sum   = to_integer<uint32_t>(input[src_idx + c]);
                            uint32_t count = 1;

                            if (x * 2 + 1 < width)
                            {
                                sum += to_integer<uint32_t>(input[src_idx_right + c]);
                                count++;
                            }

                            if (y * 2 + 1 < height)
                            {
                                sum += to_integer<uint32_t>(input[src_idx_bottom + c]);
                                count++;
                            }

                            if ((x * 2 + 1 < width) && (y * 2 + 1 < height))
                            {
                                sum += to_integer<uint32_t>(input[src_idx_bottom_right + c]);
                                count++;
                            }

                            output[dst_idx + c] = std::byte(sum / count);
                        }
                    }
                }
            };

            constexpr uint32_t parallel_threshold_rows = 64;
            if (new_height >= parallel_threshold_rows)
            {
                ThreadPool::ParallelLoop([&](uint32_t start, uint32_t end) { process_rows(start, end); }, new_height);
            }
            else
            {
                process_rows(0, new_height);
            }
        }

        // matches ALPHA_THRESHOLD_DEFAULT in common.hlsl
        constexpr float alpha_test_cutoff = 0.6f;

        float alpha_coverage(const vector<std::byte>& pixels, const float scale)
        {
            const size_t count = pixels.size() / 4;
            if (count == 0)
            {
                return 0.0f;
            }
            const float cutoff = alpha_test_cutoff * 255.0f;
            size_t passed      = 0;
            for (size_t i = 0; i < count; i++)
            {
                passed += static_cast<float>(to_integer<uint32_t>(pixels[i * 4 + 3])) * scale > cutoff ? 1 : 0;
            }
            return static_cast<float>(passed) / static_cast<float>(count);
        }

        // leaves, needles, grass and fences are almost all fully clear or fully opaque, glass and smoke are not
        bool is_alpha_cutout(const vector<std::byte>& pixels)
        {
            const size_t count = pixels.size() / 4;
            size_t clear       = 0;
            size_t binary      = 0;
            for (size_t i = 0; i < count; i++)
            {
                const uint32_t a = to_integer<uint32_t>(pixels[i * 4 + 3]);
                clear  += a < 13 ? 1 : 0;
                binary += (a < 13 || a > 242) ? 1 : 0;
            }
            return count > 0 && clear > count / 20 && binary * 10 >= count * 9;
        }

        // a box filtered mip averages thin cutouts below the alpha test, so a tree thins out and vanishes with distance,
        // rescaling each mip's alpha to keep the base level's coverage holds the silhouette (castano, 2010)
        void preserve_alpha_coverage(vector<std::byte>& pixels, const float target)
        {
            float low  = 0.0f;
            float high = 8.0f;
            for (uint32_t i = 0; i < 12; i++)
            {
                const float mid = (low + high) * 0.5f;
                if (alpha_coverage(pixels, mid) < target)
                {
                    low = mid;
                }
                else
                {
                    high = mid;
                }
            }
            const float scale = (low + high) * 0.5f;
            const size_t count = pixels.size() / 4;
            for (size_t i = 0; i < count; i++)
            {
                const float a     = static_cast<float>(to_integer<uint32_t>(pixels[i * 4 + 3])) * scale;
                pixels[i * 4 + 3] = std::byte(static_cast<uint8_t>(min(a + 0.5f, 255.0f)));
            }
        }

        uint32_t compute_count(uint32_t width, uint32_t height)
        {
            uint32_t mip_count = 1; // base level counts
            while (width > 1 || height > 1)
            {
                width  = max(1u, width >> 1);
                height = max(1u, height >> 1);
                mip_count++;
            }
            return mip_count;
        }
    }

    namespace binary_format
    {
        struct header
        {
            uint32_t type;
            uint32_t format;
            uint32_t width;
            uint32_t height;
            uint32_t depth;
            uint32_t mip_count;
            uint32_t flags;
            char     name[128];
        };

        bool write_all(ofstream& ofs, const void* data, size_t size)
        {
            ofs.write(reinterpret_cast<const char*>(data), static_cast<streamsize>(size));
            return ofs.good();
        }
    }

    RHI_Texture::RHI_Texture() : IResource(ResourceType::Texture)
    {
        m_layouts.fill(RHI_Image_Layout::Max);
    }

    RHI_Texture::RHI_Texture(
        const RHI_Texture_Type type,
        const uint32_t width,
        const uint32_t height,
        const uint32_t depth,
        const uint32_t mip_count,
        const RHI_Format format,
        const uint32_t flags,
        const char* name,
        vector<RHI_Texture_Slice> slices
    ) : IResource(ResourceType::Texture)
    {
        m_type             = type;
        m_width            = width;
        m_height           = height;
        m_depth            = depth;
        m_mip_count        = mip_count;
        m_format           = format;
        m_flags            = flags;
        m_object_name      = name;
        m_slices           = move(slices);
        m_viewport         = RHI_Viewport(0, 0, static_cast<float>(width), static_cast<float>(height));
        m_channel_count    = rhi_to_format_channel_count(format);
        m_bits_per_channel = rhi_format_to_bits_per_channel(m_format);
        m_layouts.fill(RHI_Image_Layout::Max);

        // render targets need gpu resource immediately even without cpu data
        // other textures with empty slices will have data filled later
        bool is_render_target = m_flags & (RHI_Texture_Rtv | RHI_Texture_Uav);
        bool will_fill_data_later = m_slices.empty() && !is_render_target;
        if (!will_fill_data_later)
        {
            PrepareForGpu();
        }

    }

    RHI_Texture::RHI_Texture(const string& file_path) : IResource(ResourceType::Texture)
    {
        m_layouts.fill(RHI_Image_Layout::Max);
        LoadFromFile(file_path);
    }

    RHI_Texture::~RHI_Texture()
    {
        RHI_DestroyResource();
    }

    bool RHI_Texture::CanSaveToFile() const
    {
        // requires cpu bytes and compressed format
        bool has_data   = !m_slices.empty() && !m_slices[0].mips.empty() && !m_slices[0].mips[0].bytes.empty();
        bool compressed = IsCompressedFormat(m_format);
        return has_data && compressed;
    }

    void RHI_Texture::SaveToFile(const string& file_path)
    {
        try
        {
            if (!CanSaveToFile()) return;
            CreateSaveTask(file_path)();
            SetResourceFilePath(file_path);
        }
        catch (const exception& error) { SP_LOG_ERROR("Resource save failed: %s", error.what()); }
    }

    function<void()> RHI_Texture::CreateSaveTask(const string& file_path)
    {
        return [file_path, m_slices = m_slices, m_type = m_type, m_format = m_format, m_width = m_width, m_height = m_height, m_depth = m_depth, m_mip_count = m_mip_count, m_flags = m_flags, m_object_name = m_object_name]()
        {
            // require cpu bytes
            if (m_slices.empty() || m_slices[0].mips.empty())
            {
                SP_LOG_WARNING("SaveToFile skipped for %s - no CPU-side data (will re-import from source)", file_path.c_str());
                throw runtime_error("Failed to save texture: " + file_path);
            }

            // require compressed native format
            if (!IsCompressedFormat(m_format))
            {
                SP_LOG_WARNING("SaveToFile skipped for %s - not compressed (will re-import from source)", file_path.c_str());
                throw runtime_error("Failed to save texture: " + file_path);
            }

            binary_format::header hdr = {};
            hdr.type                  = static_cast<uint32_t>(m_type);
            hdr.format                = static_cast<uint32_t>(m_format);
            hdr.width                 = m_width;
            hdr.height                = m_height;
            hdr.depth                 = m_depth;
            hdr.mip_count             = m_mip_count;
            hdr.flags                 = m_flags;
            memset(hdr.name, 0, sizeof(hdr.name));
            {
                string n = m_object_name.empty() ? FileSystem::GetFileNameFromFilePath(file_path) : m_object_name;
                size_t count = min(n.size(), sizeof(hdr.name) - 1);
                copy_n(n.c_str(), count, hdr.name);
                hdr.name[count] = '\0';
            }

            ofstream ofs(file_path, ios::binary);
            if (!ofs.is_open())
            {
                SP_LOG_ERROR("SaveToFile failed to open %s", file_path.c_str());
                throw runtime_error("Failed to save texture: " + file_path);
            }

            if (!binary_format::write_all(ofs, &hdr, sizeof(hdr)))
            {
                SP_LOG_ERROR("SaveToFile failed to write header for %s", file_path.c_str());
                throw runtime_error("Failed to save texture: " + file_path);
            }

            // write layout: for each slice, for each mip, write uint64 size then bytes
            const uint32_t array_length = m_type == RHI_Texture_Type::Type3D ? 1 : m_depth;
            for (uint32_t array_index = 0; array_index < array_length; array_index++)
            {
                const RHI_Texture_Slice& slice = m_slices[array_index];
                if (slice.mips.size() != m_mip_count)
                {
                    SP_LOG_ERROR("SaveToFile mip count mismatch on slice %u", array_index);
                    throw runtime_error("Failed to save texture: " + file_path);
                }

                for (uint32_t mip_index = 0; mip_index < m_mip_count; mip_index++)
                {
                    const auto& mip = slice.mips[mip_index];
                    const uint64_t byte_count = static_cast<uint64_t>(mip.bytes.size());
                    if (!binary_format::write_all(ofs, &byte_count, sizeof(byte_count)) || !binary_format::write_all(ofs, mip.bytes.data(), mip.bytes.size()))
                    {
                        SP_LOG_ERROR("SaveToFile failed while writing slice %u mip %u", array_index, mip_index);
                        throw runtime_error("Failed to save texture: " + file_path);
                    }
                }
            }

            ofs.flush();
            if (!ofs.good())
            {
                SP_LOG_ERROR("SaveToFile finalise failed for %s", file_path.c_str());
                throw runtime_error("Failed to save texture: " + file_path);
            }

            // record path for cache

            SP_LOG_INFO("Saved native compressed texture to %s", file_path.c_str());
        };
    }

    bool RHI_Texture::LoadFromFile(const string& file_path)
    {
        RHI_Texture loaded;
        loaded.SetFlags(GetFlags());
        if (!loaded.ReadFromFile(file_path)) return false;

        // Replace only after the entire CPU payload has been decoded successfully.
        {
            // a streaming worker may be copying the old mips
            lock_guard<mutex> lock(RHI_TextureStreaming::SourceMutex());
            RHI_DestroyResource();
            m_width = std::move(loaded.m_width);
            m_height = std::move(loaded.m_height);
            m_depth = std::move(loaded.m_depth);
            m_mip_count = std::move(loaded.m_mip_count);
            m_bits_per_channel = std::move(loaded.m_bits_per_channel);
            m_channel_count = std::move(loaded.m_channel_count);
            m_format = std::move(loaded.m_format);
            m_compression_format = loaded.m_compression_format;
            m_source_mips_key = loaded.m_source_mips_key;
            m_source_mips_cache_dir = std::move(loaded.m_source_mips_cache_dir);
            m_type = std::move(loaded.m_type);
            m_viewport = std::move(loaded.m_viewport);
            m_flags = std::move(loaded.m_flags);
            m_object_name = std::move(loaded.m_object_name);
            m_slices = std::move(loaded.m_slices);
            m_resident_mip = 0;
        }
        ClearLayouts();
        SetResourceFilePath(file_path);
        ComputeMemoryUsage();
        m_resource_state = ResourceState::Max;
        if (!(m_flags & RHI_Texture_DeferUpload)) PrepareForGpu();
        return true;
    }

    // Both compressed source textures and packed materials store two length-prefixed
    // arrays. Copy validated bytes directly into their mips, avoiding a full-size
    // temporary copy and a second zero-fill for every texture on a cache hit.
    bool RHI_Texture::LoadCachedMips(const filesystem::path& path, uint64_t key, array<uint32_t, 5>& meta,
        vector<RHI_Texture_Slice>& slices) try
    {
        if (path.empty()) return false;
        generated_cache::ReadMeasurement measurement{path.parent_path().filename().string()};
        vector<uint8_t> bytes;
        if (!generated_cache::ReadPayload(path, key, bytes))
        {
            error_code error;
            measurement.missing = !filesystem::exists(path, error);
            return false;
        }
        constexpr size_t header = sizeof(uint64_t) * 2 + sizeof(uint32_t) * 5;
        if (bytes.size() < header) return false;
        uint64_t fields, size;
        memcpy(&fields, bytes.data(), sizeof(fields));
        memcpy(meta.data(), bytes.data() + sizeof(fields), meta.size() * sizeof(uint32_t));
        memcpy(&size, bytes.data() + header - sizeof(size), sizeof(size));
        if (fields != meta.size() || size != bytes.size() - header) return false;
        const auto format = static_cast<RHI_Format>(meta[2]);
        const uint32_t width = meta[0], height = meta[1], count = meta[4];
        if (!width || width > 65536 || !height || height > 65536 || static_cast<uint32_t>(format) != meta[2] || !IsCompressedFormat(format) ||
            count != mips::compute_count(width, height)) return false;

        vector<RHI_Texture_Slice> loaded(1);
        loaded[0].mips.resize(count);
        size_t cursor = header;
        for (uint32_t mip = 0; mip < count; ++mip)
        {
            const size_t length = CalculateMipSize(max(1u, width >> mip), max(1u, height >> mip), 1, format, 8, 4);
            if (length > bytes.size() - cursor) return false;
            const auto* first = reinterpret_cast<const std::byte*>(bytes.data() + cursor);
            loaded[0].mips[mip].bytes.assign(first, first + length);
            cursor += length;
        }
        if (cursor != bytes.size()) return false;
        slices = move(loaded);
        measurement.hit = true;
        return true;
    }
    catch (const exception&) { return false; }

    bool RHI_Texture::ReadFromFile(const string& file_path)
    {
        // a read outside a world load (thumbnails, previews, a material edit) must not put the whole engine
        // into loading, the renderer drops ray tracing and occlusion culling for as long as anything loads
        const ProgressMode progress_mode = ProgressTracker::IsLoading(ProgressType::World) ? ProgressMode::Loading : ProgressMode::Background;
        auto progress = ProgressTracker::Begin(ProgressType::Texture, FileSystem::GetFileNameFromFilePath(file_path), "Reading texture", progress_mode);
        ClearData();

        {
            char marker[128];
            snprintf(marker, sizeof(marker), "texture_load: %s", FileSystem::GetFileNameFromFilePath(file_path).c_str());
            Breadcrumbs::BeginMarker(marker);
        }

        // load foreign format
        if (FileSystem::IsSupportedImageFile(file_path))
        {
            m_type            = RHI_Texture_Type::Type2D;
            m_depth           = 1;
            m_flags          |= RHI_Texture_Srv;
            m_object_name     = FileSystem::GetFileNameFromFilePath(file_path);
            m_resource_state        = ResourceState::LoadingFromDrive;
            m_source_mips_key       = 0;
            m_source_mips_cache_dir.clear();

            bool loaded_compressed_cache = false;
            const string cache_dir = gpu_compression::resolve_texture_cache_directory(file_path);
            if ((m_flags & RHI_Texture_Compress) && RHI_Device::Caps().bc_compression && !cache_dir.empty())
            {
                const RHI_Format requested_target =
                    m_compression_format != RHI_Format::Max
                    ? m_compression_format
                    : ((m_flags & RHI_Texture_CompressBc5) ? RHI_Format::BC5_Unorm : RHI_Format::BC7_Unorm);
                m_compression_format = requested_target;

                error_code ec_size, ec_time;
                const uint64_t src_size = filesystem::file_size(file_path, ec_size);
                const auto src_time     = filesystem::last_write_time(file_path, ec_time);
                if (!ec_size && !ec_time && src_size > 0)
                {
                    constexpr uint32_t key_flags_mask = RHI_Texture_Greyscale | RHI_Texture_Srgb | RHI_Texture_Transparent | RHI_Texture_CompressBc5;
                    string norm_path = filesystem::path(file_path).lexically_normal().generic_string();
                    transform(norm_path.begin(), norm_path.end(), norm_path.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
                    generated_cache::Hash src_key;
                    src_key.Add(uint32_t{1});
                    src_key.Add(norm_path);
                    src_key.Add(src_size);
                    src_key.Add(static_cast<int64_t>(src_time.time_since_epoch().count()));
                    src_key.Add(m_width);
                    src_key.Add(m_height);
                    src_key.Add(m_flags & key_flags_mask);
                    src_key.Add(requested_target);

                    const auto cache_path = gpu_compression::texture_cache_path(cache_dir, "source_texture_mips", src_key.value);
                    array<uint32_t, 5> meta;
                    if (LoadCachedMips(cache_path, src_key.value, meta, m_slices))
                    {
                        m_width            = meta[0];
                        m_height           = meta[1];
                        m_format           = static_cast<RHI_Format>(meta[2]);
                        m_mip_count        = meta[4];
                        m_channel_count    = rhi_to_format_channel_count(m_format);
                        m_bits_per_channel = rhi_format_to_bits_per_channel(m_format);
                        constexpr uint32_t delta_mask = RHI_Texture_Greyscale | RHI_Texture_Srgb | RHI_Texture_Transparent;
                        m_flags            = (m_flags & ~delta_mask) | (meta[3] & delta_mask) | RHI_Texture_Srv;
                        m_viewport         = RHI_Viewport(0, 0, static_cast<float>(m_width), static_cast<float>(m_height));
                        loaded_compressed_cache = true;
                    }
                    if (!loaded_compressed_cache)
                    {
                        m_source_mips_key       = src_key.value;
                        m_source_mips_cache_dir = cache_dir;
                    }
                }
            }

            if (!loaded_compressed_cache)
            {
                ImageImporter::Load(file_path, 0, this);
            }
        }
        // load native compressed bytes
        else if (FileSystem::IsEngineTextureFile(file_path))
        {
            // Read each mip straight into its final allocation. MSVC filebuf
            // otherwise breaks even binary reads into 4095-byte fread calls.
            const auto path = filesystem::path(file_path).u8string();
            unique_ptr<SDL_IOStream, decltype(&SDL_CloseIO)> file(
                SDL_IOFromFile(reinterpret_cast<const char*>(path.c_str()), "rb"), SDL_CloseIO);
            if (!file)
            {
                SP_LOG_ERROR("Failed to open native texture %s", file_path.c_str());
                Breadcrumbs::EndMarker(); // texture_load
                return false;
            }

            binary_format::header hdr{};
            if (SDL_ReadIO(file.get(), &hdr, sizeof(hdr)) != sizeof(hdr))
            {
                SP_LOG_ERROR("Failed to read header for %s", file_path.c_str());
                Breadcrumbs::EndMarker(); // texture_load
                return false;
            }

            // initialise texture fields
            m_type            = static_cast<RHI_Texture_Type>(hdr.type);
            m_format          = static_cast<RHI_Format>(hdr.format);
            m_width           = hdr.width;
            m_height          = hdr.height;
            m_depth           = hdr.depth;
            m_mip_count       = hdr.mip_count;
            // Upload policy belongs to the caller, not to the saved native texture.
            const uint32_t upload_flags = RHI_Texture_DeferUpload | RHI_Texture_Stream | RHI_Texture_AsyncUpload;
            m_flags           = (hdr.flags & ~upload_flags) | (m_flags & upload_flags) | RHI_Texture_Srv;
            m_object_name     = hdr.name[0] ? string(hdr.name) : FileSystem::GetFileNameFromFilePath(file_path);
            m_viewport        = RHI_Viewport(0, 0, static_cast<float>(m_width), static_cast<float>(m_height));
            m_channel_count   = rhi_to_format_channel_count(m_format);
            m_bits_per_channel= rhi_format_to_bits_per_channel(m_format);

            // allocate slices and load mips
            m_slices.resize(GetArrayLength());
            for (uint32_t array_index = 0; array_index < GetArrayLength(); array_index++)
            {
                RHI_Texture_Slice& slice = m_slices[array_index];
                slice.mips.resize(m_mip_count);

                for (uint32_t mip_index = 0; mip_index < m_mip_count; mip_index++)
                {
                    uint64_t byte_count = 0;
                    if (SDL_ReadIO(file.get(), &byte_count, sizeof(byte_count)) != sizeof(byte_count) || byte_count == 0)
                    {
                        SP_LOG_ERROR("Failed to read size for slice %u mip %u in %s", array_index, mip_index, file_path.c_str());
                        Breadcrumbs::EndMarker(); // texture_load
                        return false;
                    }

                    RHI_Texture_Mip& mip = slice.mips[mip_index];
                    mip.bytes.resize(static_cast<size_t>(byte_count));
                    if (SDL_ReadIO(file.get(), mip.bytes.data(), mip.bytes.size()) != byte_count)
                    {
                        SP_LOG_ERROR("Failed to read data for slice %u mip %u in %s", array_index, mip_index, file_path.c_str());
                        Breadcrumbs::EndMarker(); // texture_load
                        return false;
                    }
                }
            }

            SP_LOG_INFO("Loaded native texture %s", file_path.c_str());
        }
        else
        {
            SP_LOG_ERROR("Failed to load texture %s: format not supported", file_path.c_str());
            Breadcrumbs::EndMarker();
            return false;
        }

        SetResourceFilePath(file_path); // set resource file path so it can be used by the resource cache.
        ComputeMemoryUsage();
        m_resource_state = ResourceState::Max;

        Breadcrumbs::EndMarker(); // texture_load

        return HasData() && m_width != 0 && m_height != 0;
    }

    RHI_Texture_Mip* RHI_Texture::GetMip(const uint32_t array_index, const uint32_t mip_index)
    {
        if (array_index >= m_slices.size())
        {
            return nullptr;
        }

        if (mip_index >= m_slices[array_index].mips.size())
        {
            return nullptr;
        }

        return &m_slices[array_index].mips[mip_index];
    }

    RHI_Texture_Slice* RHI_Texture::GetSlice(const uint32_t array_index)
    {
        if (array_index >= m_slices.size())
        {
            return nullptr;
        }

        return &m_slices[array_index];
    }

    void RHI_Texture::AllocateMip(uint32_t slice_index /*= 0*/)
    {
        SP_ASSERT(m_type != RHI_Texture_Type::Type3D || slice_index == 0);
        // ensure slices exist up to the requested index
        while (m_slices.size() <= slice_index)
        {
            m_slices.emplace_back();
        }

        RHI_Texture_Mip& mip = m_slices[slice_index].mips.emplace_back();
        if (m_type != RHI_Texture_Type::Type3D)
            m_depth = static_cast<uint32_t>(m_slices.size());
        m_mip_count          = static_cast<uint32_t>(m_slices[slice_index].mips.size());
        uint32_t mip_index   = static_cast<uint32_t>(m_slices[slice_index].mips.size()) - 1;
        uint32_t width       = max(1u, m_width >> mip_index);
        uint32_t height      = max(1u, m_height >> mip_index);
        uint32_t depth       = (GetType() == RHI_Texture_Type::Type3D) ? max(1u, m_depth >> mip_index) : 1;
        size_t size_bytes    = CalculateMipSize(width, height, depth, m_format, m_bits_per_channel, m_channel_count);
        mip.bytes.resize(size_bytes);
    }

    void RHI_Texture::ComputeMemoryUsage()
    {
        m_object_size = CalculateMipChainSize(m_resident_mip);
    }

    uint64_t RHI_Texture::CalculateMipChainSize(uint32_t first_mip) const
    {
        uint64_t size = 0;

        uint32_t array_length = (m_type == RHI_Texture_Type::Type3D) ? 1 : m_depth;
        for (uint32_t array_index = 0; array_index < array_length; array_index++)
        {
            for (uint32_t mip_index = first_mip; mip_index < m_mip_count; mip_index++)
            {
                const uint32_t mip_width  = max(1u, m_width >> mip_index);
                const uint32_t mip_height = max(1u, m_height >> mip_index);
                const uint32_t mip_depth  = (m_type == RHI_Texture_Type::Type3D) ? max(1u, m_depth >> mip_index) : 1;

                size += CalculateMipSize(mip_width, mip_height, mip_depth, m_format, m_bits_per_channel, m_channel_count);
            }
        }
        return size;
    }

    void RHI_Texture::SetLayout(const RHI_Image_Layout new_layout, RHI_CommandList* cmd_list, uint32_t mip_index /*= all_mips*/, uint32_t mip_range /*= 0*/)
    {
        if (mip_index != rhi_all_mips)
        {
            SP_ASSERT(HasPerMipViews());
            SP_ASSERT(mip_range != 0);
            SP_ASSERT(mip_index + mip_range <= GetResidentMipCount());
        }

        cmd_list->InsertBarrier(this, RHI_Image_Layout::General, mip_index, mip_range);
        (void)new_layout;
    }

    void RHI_Texture::SetLayoutDirect(uint32_t mip_index, uint32_t mip_range, RHI_Image_Layout layout)
    {
        SP_ASSERT(mip_index < rhi_max_mip_count);
        SP_ASSERT(mip_index + mip_range <= rhi_max_mip_count);

        uint32_t mip_end = min(mip_index + mip_range, rhi_max_mip_count);
        for (uint32_t i = mip_index; i < mip_end; ++i)
        {
            m_layouts[i] = layout;
        }
    }

    void RHI_Texture::ResizeRenderTarget(uint32_t width, uint32_t height)
    {
        if (m_width == width && m_height == height)
            return;

        SP_ASSERT(IsRt() && m_type == RHI_Texture_Type::Type2D && m_mip_count == 1 && !HasData());
        SP_ASSERT(width && height);

        // Keep the texture pointer stable for cached users. The backend retires the old image and views after GPU use.
        ReleaseGpuResources();
        ClearLayouts();
        m_width    = width;
        m_height   = height;
        m_viewport = RHI_Viewport(0, 0, static_cast<float>(width), static_cast<float>(height));
        PrepareForGpu();
    }

    void RHI_Texture::ClearLayouts()
    {
        m_layouts.fill(RHI_Image_Layout::Max);
    }

    void RHI_Texture::ClearData()
    {
         m_slices.clear();
         m_slices.shrink_to_fit();
    }

    uint64_t RHI_Texture::GetCpuBytes() const
    {
        uint64_t bytes = 0;
        for (const RHI_Texture_Slice& slice : m_slices)
        {
            for (const RHI_Texture_Mip& mip : slice.mips)
            {
                bytes += mip.bytes.capacity();
            }
        }
        return bytes;
    }

    bool RHI_Texture::UpdateRegion(uint32_t x, uint32_t y, uint32_t width, uint32_t height, const void* data, bool defer_to_frame)
    {
        if (!m_rhi_resource || !data || width == 0 || height == 0)
        {
            return false;
        }

        if (m_type != RHI_Texture_Type::Type2D || IsCompressedFormat() || IsDepthStencilFormat())
        {
            return false;
        }

        if (x + width > m_width || y + height > m_height)
        {
            return false;
        }

        if (!RHI_UpdateRegion(x, y, width, height, data, defer_to_frame))
        {
            return false;
        }

        // keep the cpu copy honest so a later save or reupload does not resurrect the old pixels
        const size_t bytes_per_pixel = GetBytesPerPixel();
        if (bytes_per_pixel > 0 && !m_slices.empty() && !m_slices[0].mips.empty())
        {
            vector<std::byte>& bytes = m_slices[0].mips[0].bytes;
            const size_t expected    = static_cast<size_t>(m_width) * m_height * bytes_per_pixel;
            if (bytes.size() == expected)
            {
                const size_t row_bytes = static_cast<size_t>(width) * bytes_per_pixel;
                for (uint32_t row = 0; row < height; row++)
                {
                    std::byte* dst       = bytes.data() + ((static_cast<size_t>(y) + row) * m_width + x) * bytes_per_pixel;
                    const std::byte* src = static_cast<const std::byte*>(data) + static_cast<size_t>(row) * row_bytes;
                    memcpy(dst, src, row_bytes);
                }
            }
        }

        return true;
    }

    void RHI_Texture::ShutdownCompressionPool()
    {
        gpu_compression::shutdown();
    }

    void RHI_Texture::TrimCompressionPool()
    {
        // A single 4K image leaves large input, staging and readback buffers behind.
        // Keep them during bursts and never stall a frame waiting for the encoder.
        unique_lock lock(gpu_compression::compress_mutex, try_to_lock);
        if (lock && gpu_compression::pool::input &&
            chrono::steady_clock::now() - gpu_compression::last_compression > chrono::seconds(3))
        {
            gpu_compression::pool::release();
        }
    }

    bool RHI_Texture::HasAlphaPixels() const
    {
        if (m_channel_count < 4 || m_bits_per_channel != 8)
        {
            return false;
        }

        if (m_slices.empty() || m_slices[0].mips.empty())
        {
            return false;
        }

        const vector<std::byte>& bytes = m_slices[0].mips[0].bytes;
        const size_t pixel_count       = bytes.size() / 4;
        const uint8_t* data            = reinterpret_cast<const uint8_t*>(bytes.data());
        for (size_t i = 0; i < pixel_count; i++)
        {
            if (data[i * 4 + 3] != 255)
            {
                return true;
            }
        }

        return false;
    }

    void RHI_Texture::PrepareForGpu(bool stream)
    {
        // atomically transition from idle to preparing so only one thread can enter
        ResourceState expected = ResourceState::Max;
        if (!m_resource_state.compare_exchange_strong(expected, ResourceState::PreparingForGpu))
        {
            return;
        }

        if (stream) m_flags |= RHI_Texture_Stream;

        // skip textures with invalid dimensions (failed to load)
        if (m_width == 0 || m_height == 0)
        {
            SP_LOG_ERROR("Texture '%s' has invalid dimensions (%dx%d), skipping preparation", m_object_name.c_str(), m_width, m_height);
            m_resource_state = ResourceState::Max;
            return;
        }

        {
            char marker[128];
            snprintf(marker, sizeof(marker), "texture_prepare_gpu: %s", m_object_name.c_str());
            Breadcrumbs::BeginMarker(marker);
        }

        bool is_not_compressed   = !IsCompressedFormat();                    // the bistro world loads pre-compressed textures
        bool is_material_texture = IsMaterialTexture() && !m_slices.empty(); // render targets or textures which are written to in compute passes, don't need mip and compression

        // Cache the final compressed mip chain using the actual post-material
        // pixels. Alpha-mask merges, generated normals and packed channels are
        // therefore part of the key, rather than being bypassed by a path cache.
        generated_cache::Hash bake_key;
        filesystem::path bake_path;
        bool restored_mips = false;
        RHI_Format target = m_compression_format != RHI_Format::Max ? m_compression_format : RHI_Format::BC3_Unorm;
        const string bake_cache_dir = !m_source_mips_cache_dir.empty() ? m_source_mips_cache_dir : gpu_compression::resolve_texture_cache_directory(GetResourceFilePath());
        if (is_not_compressed && is_material_texture && (m_flags & RHI_Texture_Compress) &&
            RHI_Device::Caps().bc_compression &&
            m_type == RHI_Texture_Type::Type2D && m_depth == 1 && m_slices.size() == 1 &&
            m_slices[0].mips.size() == 1 && m_format == RHI_Format::R8G8B8A8_Unorm &&
            !bake_cache_dir.empty())
        {
            if ((target == RHI_Format::BC1_Unorm || target == RHI_Format::BC7_Unorm) && HasAlphaPixels())
            {
                target = RHI_Format::BC3_Unorm;
                m_flags |= RHI_Texture_Transparent;
            }
            bake_key.Add(uint32_t{1}); // bump when mip filtering or BC compression changes
            bake_key.Add(m_width); bake_key.Add(m_height); bake_key.Add(m_format); bake_key.Add(target);
            const auto& pixels = m_slices[0].mips[0].bytes;
            bake_key.Add(generated_cache::HashBytes(pixels.data(), pixels.size()));
            if (pixels.size() == static_cast<size_t>(m_width) * m_height * 4 && mips::is_alpha_cutout(pixels))
            {
                bake_key.Add(uint32_t{1}); // coverage preserving alpha mips, bump when that filter changes
            }
            bake_path = gpu_compression::texture_cache_path(bake_cache_dir, "texture_mips", bake_key.value);
            vector<uint8_t> bytes;
            const uint32_t mip_count = mips::compute_count(m_width, m_height);
            size_t expected_size = 0;
            for (uint32_t mip = 0; mip < mip_count; ++mip)
                expected_size += CalculateMipSize(max(1u, m_width >> mip), max(1u, m_height >> mip), 1, target, 8, 4);
            if (generated_cache::Load(bake_path, bake_key.value, bytes) && bytes.size() == expected_size)
            {
                vector<RHI_Texture_Mip> prepared(mip_count);
                size_t cursor = 0;
                for (uint32_t mip = 0; mip < mip_count; ++mip)
                {
                    const size_t size = CalculateMipSize(max(1u, m_width >> mip), max(1u, m_height >> mip), 1, target, 8, 4);
                    prepared[mip].bytes.resize(size);
                    memcpy(prepared[mip].bytes.data(), bytes.data() + cursor, size);
                    cursor += size;
                }
                m_slices[0].mips = move(prepared);
                m_mip_count = mip_count;
                SetFormat(target);
                restored_mips = true;
            }
        }

        if (is_not_compressed && is_material_texture && !restored_mips)
        {
            // generate mip chain for all slices
            Breadcrumbs::BeginMarker("texture_mip_generation");
            uint32_t mip_count = mips::compute_count(m_width, m_height);
            for (uint32_t slice_index = 0; slice_index < static_cast<uint32_t>(m_slices.size()); slice_index++)
            {
                const vector<std::byte>& base = m_slices[slice_index].mips[0].bytes;
                const bool cutout             = base.size() == static_cast<size_t>(m_width) * m_height * 4 && mips::is_alpha_cutout(base);
                const float coverage          = cutout ? mips::alpha_coverage(base, 1.0f) : 0.0f;
                for (uint32_t mip_index = 1; mip_index < mip_count; mip_index++)
                {
                    AllocateMip(slice_index);

                    mips::downsample_bilinear(
                        m_slices[slice_index].mips[mip_index - 1].bytes, // larger
                        m_slices[slice_index].mips[mip_index].bytes,     // smaller
                        max(1u, m_width  >> (mip_index - 1)),            // larger width
                        max(1u, m_height >> (mip_index - 1))             // larger height
                    );

                    if (cutout && coverage > 0.0f)
                    {
                        mips::preserve_alpha_coverage(m_slices[slice_index].mips[mip_index].bytes, coverage);
                    }
                }
            }
            Breadcrumbs::EndMarker(); // mip_generation

            // compress - format is chosen per-texture (bc3 for packed, bc1 for color, bc5 for normal, etc.)
            bool compress       = (m_flags & RHI_Texture_Compress) && RHI_Device::Caps().bc_compression;
            bool not_compressed = !IsCompressedFormat();
            if (compress && not_compressed)
            {
                if ((target == RHI_Format::BC1_Unorm || target == RHI_Format::BC7_Unorm) && HasAlphaPixels())
                {
                    target = RHI_Format::BC3_Unorm;
                    m_flags |= RHI_Texture_Transparent;
                }

                if (!gpu_compression::compress(this, target))
                {
                    SP_LOG_WARNING("GPU compression skipped for '%s', texture will remain uncompressed", m_object_name.c_str());
                }
            }
        }

        if (!bake_path.empty() && !restored_mips && m_format == target && IsCompressedFormat())
        {
            vector<uint8_t> bytes;
            size_t total = 0;
            for (const auto& mip : m_slices[0].mips) total += mip.bytes.size();
            bytes.reserve(total);
            for (const auto& mip : m_slices[0].mips)
            {
                const auto* first = reinterpret_cast<const uint8_t*>(mip.bytes.data());
                bytes.insert(bytes.end(), first, first + mip.bytes.size());
            }
            generated_cache::Save(bake_path, bake_key.value, bytes);
        }

        if (m_source_mips_key != 0 && IsCompressedFormat() && m_slices.size() == 1 &&
            !m_slices[0].mips.empty() && !m_source_mips_cache_dir.empty())
        {
            constexpr uint32_t delta_mask = RHI_Texture_Greyscale | RHI_Texture_Srgb | RHI_Texture_Transparent;
            const vector<uint32_t> meta = {
                m_width, m_height, static_cast<uint32_t>(m_format),
                m_flags & delta_mask, static_cast<uint32_t>(m_slices[0].mips.size())
            };
            vector<uint8_t> bytes;
            size_t total = 0;
            for (const auto& mip : m_slices[0].mips) total += mip.bytes.size();
            bytes.reserve(total);
            for (const auto& mip : m_slices[0].mips)
            {
                const auto* first = reinterpret_cast<const uint8_t*>(mip.bytes.data());
                bytes.insert(bytes.end(), first, first + mip.bytes.size());
            }
            const auto cache_path = gpu_compression::texture_cache_path(m_source_mips_cache_dir, "source_texture_mips", m_source_mips_key);
            generated_cache::Save(cache_path, m_source_mips_key, meta, bytes);
            m_source_mips_key = 0;
            m_source_mips_cache_dir.clear();
        }

        // upload to gpu
        if (!RHI_Device::IsDeviceLost())
        {
            Breadcrumbs::BeginMarker("texture_create_resource");
            const bool created = RHI_TextureStreaming::Prepare(*this);
            if (!created)
            {
                SP_LOG_ERROR("Failed to create texture '%s'", m_object_name.c_str());
                RHI_DestroyResource();
            }
            Breadcrumbs::EndMarker(); // create_resource
        }

        ComputeMemoryUsage();

        if (m_rhi_resource)
        {
            m_resource_state = ResourceState::PreparedForGpu;
        }
        else
        {
            m_resource_state = ResourceState::Max;
        }

        Breadcrumbs::EndMarker(); // prepare_gpu
    }

    bool RHI_Texture::IsCompressedFormat(const RHI_Format format)
    {
        return
            format == RHI_Format::BC1_Unorm ||
            format == RHI_Format::BC3_Unorm ||
            format == RHI_Format::BC5_Unorm ||
            format == RHI_Format::BC7_Unorm ||
            format == RHI_Format::ASTC;
    }

    size_t RHI_Texture::CalculateMipSize(uint32_t width, uint32_t height, uint32_t depth, RHI_Format format, uint32_t bits_per_channel, uint32_t channel_count)
    {
        SP_ASSERT(width  > 0);
        SP_ASSERT(height > 0);
        SP_ASSERT(depth  > 0);

        if (IsCompressedFormat(format))
        {
            uint32_t block_size;
            uint32_t block_width  = 4; // default block width  for BC formats
            uint32_t block_height = 4; // default block height for BC formats
            switch (format)
            {
            case RHI_Format::BC1_Unorm:
                block_size = 8;
                break;
            case RHI_Format::BC3_Unorm:
            case RHI_Format::BC5_Unorm:
            case RHI_Format::BC7_Unorm:
                block_size = 16;
                break;
            case RHI_Format::ASTC: // VK_FORMAT_ASTC_4x4_UNORM_BLOCK
                block_width  = 4;
                block_height = 4;
                block_size  = 16;
                break;
            default:
                SP_ASSERT(false);
                return 0;
            }
            size_t num_blocks_wide = (static_cast<size_t>(width) + block_width - 1) / block_width;
            size_t num_blocks_high = (static_cast<size_t>(height) + block_height - 1) / block_height;
            return static_cast<size_t>(num_blocks_wide) * static_cast<size_t>(num_blocks_high) * static_cast<size_t>(depth) * static_cast<size_t>(block_size);
        }
        else
        {
            SP_ASSERT(channel_count > 0);
            SP_ASSERT(bits_per_channel > 0);
            return static_cast<size_t>(width) * static_cast<size_t>(height) * static_cast<size_t>(depth) * static_cast<size_t>(rhi_format_to_bytes(format));
        }
    }
}
