/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =====================
#include <array>
#include <filesystem>
#include "viewport.h"
#include "definitions.h"
#include "../resource/i_resource.h"
//================================

namespace spartan
{
    enum class RHI_Texture_Type
    {
        Type2D,
        Type2DArray,
        Type3D,
        TypeCube,
        Max
    };

    enum RHI_Texture_Flags : uint32_t
    {
        RHI_Texture_Srv               = 1U << 0,
        RHI_Texture_Uav               = 1U << 1,
        RHI_Texture_Rtv               = 1U << 2,
        RHI_Texture_Vrs               = 1U << 3,
        RHI_Texture_ClearBlit         = 1U << 4,
        RHI_Texture_PerMipViews       = 1U << 5,
        RHI_Texture_Greyscale         = 1U << 6,
        RHI_Texture_Transparent       = 1U << 7,
        RHI_Texture_Srgb              = 1U << 8,
        RHI_Texture_Mappable          = 1U << 9,
        RHI_Texture_ConcurrentSharing = 1U << 10,
        RHI_Texture_Compress          = 1U << 11,
        // skip the auto PrepareForGpu at the end of LoadFromFile so callers can mutate CPU bytes before the upload,
        // used by Material::SetTexture for source textures that go through pack_textures (alpha mask merge etc.)
        RHI_Texture_DeferUpload       = 1U << 12,
        // immutable material textures start with a small resident tail
        RHI_Texture_Stream            = 1U << 13,
        // submit the initial upload without a cpu wait, the graphics queue orders it before later frames
        RHI_Texture_AsyncUpload       = 1U << 14,
        // request BC5 normal-map compression for direct source-to-mips caching
        RHI_Texture_CompressBc5       = 1U << 15,
        // Packed material data uses RGBA = occlusion, roughness, metalness, height.
        // Keep these bits in channel order. BC4/5 store just the active channels.
        RHI_Texture_Packed            = 1U << 16,
        RHI_Texture_PackedOcclusion   = 1U << 17,
        RHI_Texture_PackedRoughness   = 1U << 18,
        RHI_Texture_PackedMetalness   = 1U << 19,
        RHI_Texture_PackedHeight      = 1U << 20,
        // The material has a source recipe and owns the packed mip cache entry.
        RHI_Texture_PackedCache       = 1U << 21,
        // never widen the format to make it writable from compute, the target is packed to a byte budget
        RHI_Texture_ExactFormat       = 1U << 22
    };

    struct RHI_Texture_Mip
    {
        std::vector<std::byte> bytes;
    };

    struct RHI_Texture_Slice
    {
        std::vector<RHI_Texture_Mip> mips;
        uint32_t GetMipCount() { return static_cast<uint32_t>(mips.size()); }
    };

    class RHI_Texture : public IResource
    {
    public:
        RHI_Texture(
            const RHI_Texture_Type type,
            const uint32_t width,
            const uint32_t height,
            const uint32_t depth,
            const uint32_t mip_count,
            const RHI_Format format,
            const uint32_t flags,
            const char* name                      = nullptr,
            std::vector<RHI_Texture_Slice> slices = {}
        );
        RHI_Texture(const std::string& file_path);
        RHI_Texture();
        ~RHI_Texture();

        // iresource
        void SaveToFile(const std::string& file_path) override;
        std::function<void()> CreateSaveTask(const std::string& file_path) override;
        bool LoadFromFile(const std::string& file_path) override;
        static bool LoadCachedMips(const std::filesystem::path& path, uint64_t key, std::array<uint32_t, 5>& meta,
            std::vector<RHI_Texture_Slice>& slices);
        void SaveCachedMips(const std::filesystem::path& path, uint64_t key, uint32_t flags) const;
        bool CanSaveToFile() const;

        uint32_t GetWidth() const           { return m_width; }
        void SetWidth(const uint32_t width) { m_width = width; }

        uint32_t GetHeight() const            { return m_height; }
        void SetHeight(const uint32_t height) { m_height = height; }

        uint32_t GetBitsPerChannel() const          { return m_bits_per_channel; }
        void SetBitsPerChannel(const uint32_t bits) { m_bits_per_channel = bits; }
        uint32_t GetBytesPerChannel() const         { return m_bits_per_channel / 8; }
        uint32_t GetBytesPerPixel() const           { return rhi_format_to_bytes(m_format); }

        uint32_t GetChannelCount()  const                  { return m_channel_count; }
        void SetChannelCount(const uint32_t channel_count) { m_channel_count = channel_count; }

        RHI_Format GetFormat() const            { return m_format; }
        void SetFormat(const RHI_Format format)
        {
            m_format = format;
            m_bits_per_channel = rhi_format_to_bits_per_channel(format);
            m_channel_count = rhi_to_format_channel_count(format);
        }
        static bool IsCompressedFormat(const RHI_Format format);
        bool IsCompressedFormat()               { return IsCompressedFormat(m_format); }

        void SetCompressionFormat(const RHI_Format format) { m_compression_format = format; }
        // Return the sampled RGBA mapping for compact material masks. Indices
        // 0 and 1 select the physical R and G channels, 2 and 3 mean zero and one.
        bool GetMaskSwizzle(std::array<uint32_t, 4>& components) const;

        // misc
        void ClearData();
        uint64_t GetCpuBytes() const;
        void PrepareForGpu(bool stream = false);
        // overwrite a sub-rectangle of mip 0, layer 0 on an already created, uncompressed 2d texture
        // data is tightly packed rows of width * bytes per pixel, the cpu mirror is patched too when kept
        // false when the request cannot be served and the caller has to recreate the texture instead
        // defer_to_frame permits a supported backend to queue the copy on the current graphics list.
        bool UpdateRegion(uint32_t x, uint32_t y, uint32_t width, uint32_t height, const void* data, bool defer_to_frame = false);
        // back to idle so a later sampler can prepare it again
        void ReleaseGpuResources() { RHI_DestroyResource(); m_resident_mip = 0; ComputeMemoryUsage(); m_resource_state = ResourceState::Max; }
        void ResizeRenderTarget(uint32_t width, uint32_t height);
        void InvalidateGpuState() { ClearLayouts(); }
        RHI_Image_Layout GetLayout(const uint32_t mip) const { return m_layouts[mip]; }
        const std::array<RHI_Image_Layout, rhi_max_mip_count>& GetLayouts() const { return m_layouts; }
        void SetLayoutDirect(uint32_t mip_index, uint32_t mip_range, RHI_Image_Layout layout);
        void ClearLayouts();
        static size_t CalculateMipSize(uint32_t width, uint32_t height, uint32_t depth, RHI_Format format, uint32_t bits_per_channel, uint32_t channel_count);
        // Tightly packed payload, excluding GPU allocation alignment and metadata.
        uint64_t CalculateMipChainSize(uint32_t first_mip = 0) const;
        static void ShutdownCompressionPool();
        static void TrimCompressionPool();

        // data
        uint32_t GetMipCount() const    { return m_mip_count; }
        // Source dimensions/mips remain stable for saving and CPU access. GPU subresources
        // are numbered from zero in the currently resident mip tail.
        uint32_t GetResidentMip() const { return m_resident_mip; }
        uint32_t GetResidentMipCount() const { return m_mip_count - m_resident_mip; }
        uint32_t GetResidentWidth() const { return std::max(1u, m_width >> m_resident_mip); }
        uint32_t GetResidentHeight() const { return std::max(1u, m_height >> m_resident_mip); }
        uint32_t GetDepth() const       { return m_depth; }
        uint32_t GetArrayLength() const { return (m_type == RHI_Texture_Type::Type3D) ? 1 : m_depth; }
        bool HasData() const            { return !m_slices.empty() && !m_slices[0].mips.empty() && !m_slices[0].mips[0].bytes.empty(); };
        bool HasAlphaPixels() const;
        float GetAlphaLowerBound() const { return m_alpha_lower_bound.load(std::memory_order_relaxed); }
        RHI_Texture_Mip* GetMip(const uint32_t array_index, const uint32_t mip_index);
        RHI_Texture_Slice* GetSlice(const uint32_t array_index);
        void AllocateMip(uint32_t slice_index = 0);

        // flags
        bool IsSrv() const             { return m_flags & RHI_Texture_Srv; }
        bool IsUav() const             { return m_flags & RHI_Texture_Uav; }
        bool IsVrs() const             { return m_flags & RHI_Texture_Vrs; }
        bool IsRt() const              { return m_flags & RHI_Texture_Rtv; }
        bool IsDsv() const             { return IsRt() && IsDepthStencilFormat(); }
        bool IsRtv() const             { return IsRt() && IsColorFormat(); }
        bool HasPerMipViews() const    { return m_flags & RHI_Texture_PerMipViews; }
        bool IsGrayscale() const       { return m_flags & RHI_Texture_Greyscale; }
        bool IsSemiTransparent() const { return m_flags & RHI_Texture_Transparent; }

        // format type
        bool IsDepthFormat() const        { return m_format == RHI_Format::D16_Unorm || m_format == RHI_Format::D32_Float || m_format == RHI_Format::D32_Float_S8X24_Uint; }
        bool IsStencilFormat() const      { return m_format == RHI_Format::D32_Float_S8X24_Uint; }
        bool IsDepthStencilFormat() const { return IsDepthFormat() || IsStencilFormat(); }
        bool IsColorFormat() const        { return !IsDepthStencilFormat(); }

        // usage
        bool IsMaterialTexture() const
        {
            return m_format           == RHI_Format::R8G8B8A8_Unorm &&
                   m_channel_count    == 4                          &&
                   m_bits_per_channel == 8                          &&
                   !(IsRtv() || IsDsv());
        }

        // viewport
        const auto& GetViewport() const { return m_viewport; }

        // rhi
        RHI_Texture_Type GetType() const             { return m_type; }
        void*& GetRhiResource()                      { return m_rhi_resource; }
        void* GetRhiSrv() const                      { return m_rhi_srv; }
        uint64_t GetRhiRevision() const              { return m_rhi_revision; }
        void* GetRhiSrvMip(const uint32_t i) const   { return m_rhi_srv_mips[i]; }
        void* GetRhiSrvLayer(const uint32_t i) const { return i < m_rhi_srv_layers.size() ? m_rhi_srv_layers[i] : nullptr; }
        void* GetRhiDsv(const uint32_t i = 0) const  { return i < m_rhi_dsv.size() ? m_rhi_dsv[i] : nullptr; }
        void* GetRhiRtv(const uint32_t i = 0) const  { return i < m_rhi_rtv.size() ? m_rhi_rtv[i] : nullptr; }
        void* GetRhiRtvMultiview() const             { return m_rhi_rtv_multiview; }
        void* GetRhiDsvMultiview() const             { return m_rhi_dsv_multiview; }
        void RHI_DestroyResource();
        void*& GetMappedData() { return m_mapped_data; }

    protected:
        bool RHI_CreateResource();
        // backend copy for UpdateRegion, arguments are already validated
        bool RHI_UpdateRegion(uint32_t x, uint32_t y, uint32_t width, uint32_t height, const void* data, bool defer_to_frame);

        uint32_t m_width                = 0;
        uint32_t m_height               = 0;
        uint32_t m_depth                = 0; // array length and depth are both m_depth (for simplicity), in case of 3D textures we only have one layer though
        uint32_t m_mip_count            = 0;
        uint32_t m_bits_per_channel     = 0;
        uint32_t m_channel_count        = 0;
        RHI_Format m_format             = RHI_Format::Max;
        RHI_Format m_compression_format = RHI_Format::Max;
        RHI_Texture_Type m_type         = RHI_Texture_Type::Max;
        RHI_Viewport m_viewport;
        std::array<RHI_Image_Layout, rhi_max_mip_count> m_layouts;
        std::vector<RHI_Texture_Slice> m_slices;

        // api resources
        void* m_rhi_srv                                                 = nullptr;     // an srv with all mips
        uint64_t m_rhi_revision                                         = 0;           // bumped by every gpu resource creation, a recreated view can land on the old address
        std::array<void*, rhi_max_mip_count> m_rhi_srv_mips             = { nullptr }; // an srv for each mip
        // Per-layer storage is independent of the simultaneous render-target binding limit.
        std::vector<void*> m_rhi_srv_layers; // per-layer srvs for array textures
        std::vector<void*> m_rhi_rtv;
        std::vector<void*> m_rhi_dsv;
        void* m_rhi_rtv_multiview                                       = nullptr;
        void* m_rhi_dsv_multiview                                       = nullptr;
        void* m_rhi_resource                                            = nullptr;
        void* m_mapped_data                                             = nullptr;

    private:
        friend class RHI_TextureStreaming;
        std::atomic<float> m_alpha_lower_bound = 0.0f;
        uint32_t m_resident_mip = 0;
        uint64_t m_source_mips_key = 0;
        std::string m_source_mips_cache_dir;
        friend class RHI_CommandList;
        friend class RHI_DescriptorSet;
        friend class RHI_DescriptorSetLayout;
        friend class RHI_Device;
        friend class RHI_VendorTechnology;
        friend class RHI_FrameGeneration;

        void SetLayout(const RHI_Image_Layout layout, RHI_CommandList* cmd_list, uint32_t mip_index = rhi_all_mips, uint32_t mip_range = 0);
        bool ReadFromFile(const std::string& file_path);
        float ComputeAlphaLowerBound() const;
        void ComputeMemoryUsage();
    };
}
