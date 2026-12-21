/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../error_handling/error_handler.h"

// definition - DirectX 12
#if defined(API_GRAPHICS_D3D12)
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
    #define NOMINMAX
#endif
#pragma warning(push, 0) // hide warnings which belong DirectX
#include <d3d12.h>
#include <dxgi1_6.h>
#include <dxcapi.h>
#pragma warning(pop)

// must match the RHI_CullMode enum order, Back, Front, None
inline constexpr D3D12_CULL_MODE d3d12_cull_mode[] =
{
    D3D12_CULL_MODE_BACK,
    D3D12_CULL_MODE_FRONT,
    D3D12_CULL_MODE_NONE
};

inline constexpr D3D12_FILL_MODE d3d12_polygon_mode[] =
{
    D3D12_FILL_MODE_SOLID,
    D3D12_FILL_MODE_WIREFRAME
};

inline constexpr D3D12_PRIMITIVE_TOPOLOGY_TYPE d3d12_primitive_topology[] =
{
    D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE,
    D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE,
    D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT
};

inline constexpr DXGI_FORMAT d3d12_format[] =
{
    // R
    DXGI_FORMAT_R8_UNORM,
    DXGI_FORMAT_R8_UINT,
    DXGI_FORMAT_R16_UNORM,
    DXGI_FORMAT_R16_UINT,
    DXGI_FORMAT_R16_FLOAT,
    DXGI_FORMAT_R32_UINT,
    DXGI_FORMAT_R32_FLOAT,
    // RG
    DXGI_FORMAT_R8G8_UNORM,
    DXGI_FORMAT_R16G16_FLOAT,
    DXGI_FORMAT_R32G32_FLOAT,
    // RGB
    DXGI_FORMAT_R11G11B10_FLOAT,
    DXGI_FORMAT_R32G32B32_FLOAT,
    // RGBA
    DXGI_FORMAT_R8G8B8A8_UNORM,
    DXGI_FORMAT_R10G10B10A2_UNORM,
    DXGI_FORMAT_R16G16B16A16_UNORM,
    DXGI_FORMAT_R16G16B16A16_SNORM,
    DXGI_FORMAT_R16G16B16A16_FLOAT,
    DXGI_FORMAT_R32G32B32A32_FLOAT,
    // Depth
    DXGI_FORMAT_D16_UNORM,
    DXGI_FORMAT_D32_FLOAT,
    DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
    // Compressed
    DXGI_FORMAT_BC1_UNORM,
    DXGI_FORMAT_BC3_UNORM,
    DXGI_FORMAT_BC5_UNORM,
    DXGI_FORMAT_BC7_UNORM,
    DXGI_FORMAT_UNKNOWN,
    // Surface
    DXGI_FORMAT_B8G8R8A8_UNORM,
    DXGI_FORMAT_R32G32_UINT,
    DXGI_FORMAT_BC4_UNORM,
    // Unknown
    DXGI_FORMAT_UNKNOWN
};

inline constexpr D3D12_TEXTURE_ADDRESS_MODE d3d12_sampler_address_mode[] =
{
    D3D12_TEXTURE_ADDRESS_MODE_WRAP,
    D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
    D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
    D3D12_TEXTURE_ADDRESS_MODE_BORDER,
    D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE
};

inline constexpr D3D12_COMPARISON_FUNC d3d12_comparison_function[] =
{
    D3D12_COMPARISON_FUNC_NEVER,
    D3D12_COMPARISON_FUNC_LESS,
    D3D12_COMPARISON_FUNC_EQUAL,
    D3D12_COMPARISON_FUNC_LESS_EQUAL,
    D3D12_COMPARISON_FUNC_GREATER,
    D3D12_COMPARISON_FUNC_NOT_EQUAL,
    D3D12_COMPARISON_FUNC_GREATER_EQUAL,
    D3D12_COMPARISON_FUNC_ALWAYS
};

inline constexpr D3D12_STENCIL_OP d3d12_stencil_operation[] =
{
    D3D12_STENCIL_OP_KEEP,
    D3D12_STENCIL_OP_ZERO,
    D3D12_STENCIL_OP_REPLACE,
    D3D12_STENCIL_OP_INCR_SAT,
    D3D12_STENCIL_OP_DECR_SAT,
    D3D12_STENCIL_OP_INVERT,
    D3D12_STENCIL_OP_INCR,
    D3D12_STENCIL_OP_DECR
};

inline constexpr D3D12_BLEND d3d12_blend_factor[] =
{
    D3D12_BLEND_ZERO,
    D3D12_BLEND_ONE,
    D3D12_BLEND_SRC_COLOR,
    D3D12_BLEND_INV_SRC_COLOR,
    D3D12_BLEND_SRC_ALPHA,
    D3D12_BLEND_INV_SRC_ALPHA,
    D3D12_BLEND_DEST_ALPHA,
    D3D12_BLEND_INV_DEST_ALPHA,
    D3D12_BLEND_DEST_COLOR,
    D3D12_BLEND_INV_DEST_COLOR,
    D3D12_BLEND_SRC_ALPHA_SAT,
    D3D12_BLEND_BLEND_FACTOR,
    D3D12_BLEND_INV_BLEND_FACTOR,
    D3D12_BLEND_SRC1_COLOR,
    D3D12_BLEND_INV_SRC1_COLOR,
    D3D12_BLEND_SRC1_ALPHA,
    D3D12_BLEND_INV_SRC1_ALPHA
};

inline constexpr D3D12_BLEND_OP d3d12_blend_operation[] =
{
    D3D12_BLEND_OP_ADD,
    D3D12_BLEND_OP_SUBTRACT,
    D3D12_BLEND_OP_REV_SUBTRACT,
    D3D12_BLEND_OP_MIN,
    D3D12_BLEND_OP_MAX
};

#endif // API_GRAPHICS_D3D12

// definition - Metal
#if defined(API_GRAPHICS_METAL)
#include <Foundation/Foundation.hpp>
#include <Metal/Metal.hpp>
#include <Metal/MTL4AccelerationStructure.hpp> // metal-cpp's umbrella header leaves it out
#include <QuartzCore/QuartzCore.hpp>

// must match the RHI_CullMode enum order, Back, Front, None
inline constexpr MTL::CullMode metal_cull_mode[] =
{
    MTL::CullModeBack,
    MTL::CullModeFront,
    MTL::CullModeNone
};

inline constexpr MTL::TriangleFillMode metal_polygon_mode[] =
{
    MTL::TriangleFillModeFill,
    MTL::TriangleFillModeLines
};

inline constexpr MTL::PrimitiveType metal_primitive_topology[] =
{
    MTL::PrimitiveTypeTriangle,
    MTL::PrimitiveTypeLine,
    MTL::PrimitiveTypePoint
};

inline constexpr MTL::PixelFormat metal_format[] =
{
    // R
    MTL::PixelFormatR8Unorm,
    MTL::PixelFormatR8Uint,
    MTL::PixelFormatR16Unorm,
    MTL::PixelFormatR16Uint,
    MTL::PixelFormatR16Float,
    MTL::PixelFormatR32Uint,
    MTL::PixelFormatR32Float,
    // RG
    MTL::PixelFormatRG8Unorm,
    MTL::PixelFormatRG16Float,
    MTL::PixelFormatRG32Float,
    // RGB
    MTL::PixelFormatRG11B10Float,
    MTL::PixelFormatInvalid, // metal has no 96 bit texture format
    // RGBA
    MTL::PixelFormatRGBA8Unorm,
    MTL::PixelFormatRGB10A2Unorm,
    MTL::PixelFormatRGBA16Unorm,
    MTL::PixelFormatRGBA16Snorm,
    MTL::PixelFormatRGBA16Float,
    MTL::PixelFormatRGBA32Float,
    // Depth
    MTL::PixelFormatDepth16Unorm,
    MTL::PixelFormatDepth32Float,
    MTL::PixelFormatDepth32Float_Stencil8,
    // Compressed
    MTL::PixelFormatBC1_RGBA,
    MTL::PixelFormatBC3_RGBA,
    MTL::PixelFormatBC5_RGUnorm,
    MTL::PixelFormatBC7_RGBAUnorm,
    MTL::PixelFormatInvalid,
    // Surface
    MTL::PixelFormatBGRA8Unorm,
    MTL::PixelFormatRG32Uint,
    MTL::PixelFormatBC4_RUnorm,
    // Unknown
    MTL::PixelFormatInvalid
};

inline constexpr MTL::SamplerAddressMode metal_sampler_address_mode[] =
{
    MTL::SamplerAddressModeRepeat,
    MTL::SamplerAddressModeMirrorRepeat,
    MTL::SamplerAddressModeClampToEdge,
    MTL::SamplerAddressModeClampToBorderColor,
    MTL::SamplerAddressModeMirrorClampToEdge
};

inline constexpr MTL::CompareFunction metal_comparison_function[] =
{
    MTL::CompareFunctionNever,
    MTL::CompareFunctionLess,
    MTL::CompareFunctionEqual,
    MTL::CompareFunctionLessEqual,
    MTL::CompareFunctionGreater,
    MTL::CompareFunctionNotEqual,
    MTL::CompareFunctionGreaterEqual,
    MTL::CompareFunctionAlways
};

inline constexpr MTL::StencilOperation metal_stencil_operation[] =
{
    MTL::StencilOperationKeep,
    MTL::StencilOperationZero,
    MTL::StencilOperationReplace,
    MTL::StencilOperationIncrementClamp,
    MTL::StencilOperationDecrementClamp,
    MTL::StencilOperationInvert,
    MTL::StencilOperationIncrementWrap,
    MTL::StencilOperationDecrementWrap
};

inline constexpr MTL::BlendFactor metal_blend_factor[] =
{
    MTL::BlendFactorZero,
    MTL::BlendFactorOne,
    MTL::BlendFactorSourceColor,
    MTL::BlendFactorOneMinusSourceColor,
    MTL::BlendFactorSourceAlpha,
    MTL::BlendFactorOneMinusSourceAlpha,
    MTL::BlendFactorDestinationAlpha,
    MTL::BlendFactorOneMinusDestinationAlpha,
    MTL::BlendFactorDestinationColor,
    MTL::BlendFactorOneMinusDestinationColor,
    MTL::BlendFactorSourceAlphaSaturated,
    MTL::BlendFactorBlendColor,
    MTL::BlendFactorOneMinusBlendColor,
    MTL::BlendFactorSource1Color,
    MTL::BlendFactorOneMinusSource1Color,
    MTL::BlendFactorSource1Alpha,
    MTL::BlendFactorOneMinusSource1Alpha
};

inline constexpr MTL::BlendOperation metal_blend_operation[] =
{
    MTL::BlendOperationAdd,
    MTL::BlendOperationSubtract,
    MTL::BlendOperationReverseSubtract,
    MTL::BlendOperationMin,
    MTL::BlendOperationMax
};

#endif // API_GRAPHICS_METAL

// definition - WebGPU, dawn on desktop, the browser through emdawnwebgpu on the web
#if defined(API_GRAPHICS_WEBGPU)
#if defined(_WIN32)
// the other apis bring windows.h with them, the platform code relies on it
#include <windows.h>
#endif
#include <webgpu/webgpu.h>

// must match the RHI_CullMode enum order, Back, Front, None
inline constexpr WGPUCullMode webgpu_cull_mode[] =
{
    WGPUCullMode_Back,
    WGPUCullMode_Front,
    WGPUCullMode_None
};

inline constexpr WGPUPrimitiveTopology webgpu_primitive_topology[] =
{
    WGPUPrimitiveTopology_TriangleList,
    WGPUPrimitiveTopology_LineList,
    WGPUPrimitiveTopology_PointList
};

inline constexpr WGPUTextureFormat webgpu_format[] =
{
    // R
    WGPUTextureFormat_R8Unorm,
    WGPUTextureFormat_R8Uint,
    WGPUTextureFormat_R16Unorm,
    WGPUTextureFormat_R16Uint,
    WGPUTextureFormat_R16Float,
    WGPUTextureFormat_R32Uint,
    WGPUTextureFormat_R32Float,
    // RG
    WGPUTextureFormat_RG8Unorm,
    WGPUTextureFormat_RG16Float,
    WGPUTextureFormat_RG32Float,
    // RGB
    WGPUTextureFormat_RG11B10Ufloat,
    WGPUTextureFormat_Undefined, // webgpu has no 96 bit texture format
    // RGBA
    WGPUTextureFormat_RGBA8Unorm,
    WGPUTextureFormat_RGB10A2Unorm,
    WGPUTextureFormat_RGBA16Unorm,
    WGPUTextureFormat_RGBA16Snorm,
    WGPUTextureFormat_RGBA16Float,
    WGPUTextureFormat_RGBA32Float,
    // Depth
    WGPUTextureFormat_Depth16Unorm,
    WGPUTextureFormat_Depth32Float,
    WGPUTextureFormat_Depth32FloatStencil8,
    // Compressed
    WGPUTextureFormat_BC1RGBAUnorm,
    WGPUTextureFormat_BC3RGBAUnorm,
    WGPUTextureFormat_BC5RGUnorm,
    WGPUTextureFormat_BC7RGBAUnorm,
    WGPUTextureFormat_ASTC4x4Unorm,
    // Surface
    WGPUTextureFormat_BGRA8Unorm,
    WGPUTextureFormat_RG32Uint,
    WGPUTextureFormat_BC4RUnorm,
    // Unknown
    WGPUTextureFormat_Undefined
};

inline constexpr WGPUAddressMode webgpu_sampler_address_mode[] =
{
    WGPUAddressMode_Repeat,
    WGPUAddressMode_MirrorRepeat,
    WGPUAddressMode_ClampToEdge,
    WGPUAddressMode_ClampToEdge, // no border color in webgpu
    WGPUAddressMode_MirrorRepeat // no mirror once in webgpu
};

inline constexpr WGPUCompareFunction webgpu_comparison_function[] =
{
    WGPUCompareFunction_Never,
    WGPUCompareFunction_Less,
    WGPUCompareFunction_Equal,
    WGPUCompareFunction_LessEqual,
    WGPUCompareFunction_Greater,
    WGPUCompareFunction_NotEqual,
    WGPUCompareFunction_GreaterEqual,
    WGPUCompareFunction_Always
};

inline constexpr WGPUStencilOperation webgpu_stencil_operation[] =
{
    WGPUStencilOperation_Keep,
    WGPUStencilOperation_Zero,
    WGPUStencilOperation_Replace,
    WGPUStencilOperation_IncrementClamp,
    WGPUStencilOperation_DecrementClamp,
    WGPUStencilOperation_Invert,
    WGPUStencilOperation_IncrementWrap,
    WGPUStencilOperation_DecrementWrap
};

inline constexpr WGPUBlendFactor webgpu_blend_factor[] =
{
    WGPUBlendFactor_Zero,
    WGPUBlendFactor_One,
    WGPUBlendFactor_Src,
    WGPUBlendFactor_OneMinusSrc,
    WGPUBlendFactor_SrcAlpha,
    WGPUBlendFactor_OneMinusSrcAlpha,
    WGPUBlendFactor_DstAlpha,
    WGPUBlendFactor_OneMinusDstAlpha,
    WGPUBlendFactor_Dst,
    WGPUBlendFactor_OneMinusDst,
    WGPUBlendFactor_SrcAlphaSaturated,
    WGPUBlendFactor_Constant,
    WGPUBlendFactor_OneMinusConstant,
    WGPUBlendFactor_Src1,
    WGPUBlendFactor_OneMinusSrc1,
    WGPUBlendFactor_Src1Alpha,
    WGPUBlendFactor_OneMinusSrc1Alpha
};

inline constexpr WGPUBlendOperation webgpu_blend_operation[] =
{
    WGPUBlendOperation_Add,
    WGPUBlendOperation_Subtract,
    WGPUBlendOperation_ReverseSubtract,
    WGPUBlendOperation_Min,
    WGPUBlendOperation_Max
};

#endif // API_GRAPHICS_WEBGPU

// definition - vulkan
#if defined(API_GRAPHICS_VULKAN) 
#pragma comment(lib, "vulkan-1.lib")
#if defined(_WIN32)
// include definition of vkCreateWin32SurfaceKHR via vulkan.h
#define VK_USE_PLATFORM_WIN32_KHR
#endif
#pragma warning(push, 0)
#include <vulkan/vulkan.h>
#pragma warning(pop)

inline constexpr VkPolygonMode vulkan_polygon_mode[] =
{
    VK_POLYGON_MODE_FILL,
    VK_POLYGON_MODE_LINE,
    VK_POLYGON_MODE_MAX_ENUM
};

inline constexpr VkCullModeFlags vulkan_cull_mode[] =
{
    VK_CULL_MODE_BACK_BIT,
    VK_CULL_MODE_FRONT_BIT,
    VK_CULL_MODE_NONE
};

inline constexpr VkPrimitiveTopology vulkan_primitive_topology[] =
{
    VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
    VK_PRIMITIVE_TOPOLOGY_LINE_LIST,
    VK_PRIMITIVE_TOPOLOGY_POINT_LIST
};

inline constexpr VkFormat vulkan_format[] =
{
    // R
    VK_FORMAT_R8_UNORM,
    VK_FORMAT_R8_UINT,
    VK_FORMAT_R16_UNORM,
    VK_FORMAT_R16_UINT,
    VK_FORMAT_R16_SFLOAT,
    VK_FORMAT_R32_UINT,
    VK_FORMAT_R32_SFLOAT,
    // RG
    VK_FORMAT_R8G8_UNORM,
    VK_FORMAT_R16G16_SFLOAT,
    VK_FORMAT_R32G32_SFLOAT,
    // RGB
    VK_FORMAT_B10G11R11_UFLOAT_PACK32,
    VK_FORMAT_R32G32B32_SFLOAT,
    // RGBA
    VK_FORMAT_R8G8B8A8_UNORM,
    VK_FORMAT_A2B10G10R10_UNORM_PACK32,
    VK_FORMAT_R16G16B16A16_UNORM,
    VK_FORMAT_R16G16B16A16_SNORM,
    VK_FORMAT_R16G16B16A16_SFLOAT,
    VK_FORMAT_R32G32B32A32_SFLOAT,
    // Depth
    VK_FORMAT_D16_UNORM,
    VK_FORMAT_D32_SFLOAT,
    VK_FORMAT_D32_SFLOAT_S8_UINT,
    // Compressed
    VK_FORMAT_BC1_RGB_UNORM_BLOCK,
    VK_FORMAT_BC3_UNORM_BLOCK,
    VK_FORMAT_BC5_UNORM_BLOCK,
    VK_FORMAT_BC7_UNORM_BLOCK,
    VK_FORMAT_ASTC_4x4_UNORM_BLOCK,
    // Surface
    VK_FORMAT_B8G8R8A8_UNORM,
    VK_FORMAT_R32G32_UINT,
    VK_FORMAT_BC4_UNORM_BLOCK,
    // Unknown
    VK_FORMAT_UNDEFINED
};

inline constexpr VkObjectType vulkan_object_type[] =
{
    VK_OBJECT_TYPE_FENCE,
    VK_OBJECT_TYPE_SEMAPHORE,
    VK_OBJECT_TYPE_SHADER_MODULE,
    VK_OBJECT_TYPE_SAMPLER,
    VK_OBJECT_TYPE_QUERY_POOL,
    VK_OBJECT_TYPE_DEVICE_MEMORY,
    VK_OBJECT_TYPE_BUFFER,
    VK_OBJECT_TYPE_COMMAND_BUFFER,
    VK_OBJECT_TYPE_COMMAND_POOL,
    VK_OBJECT_TYPE_IMAGE,
    VK_OBJECT_TYPE_IMAGE_VIEW,
    VK_OBJECT_TYPE_DESCRIPTOR_SET,
    VK_OBJECT_TYPE_DESCRIPTOR_SET_LAYOUT,
    VK_OBJECT_TYPE_PIPELINE,
    VK_OBJECT_TYPE_PIPELINE_LAYOUT,
    VK_OBJECT_TYPE_QUEUE,
    VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR,
    VK_OBJECT_TYPE_UNKNOWN
};

inline constexpr VkSamplerAddressMode vulkan_sampler_address_mode[] =
{
    VK_SAMPLER_ADDRESS_MODE_REPEAT,
    VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
    VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE
};

inline constexpr VkCompareOp vulkan_compare_operator[] =
{
    VK_COMPARE_OP_NEVER,
    VK_COMPARE_OP_LESS,
    VK_COMPARE_OP_EQUAL,
    VK_COMPARE_OP_LESS_OR_EQUAL,
    VK_COMPARE_OP_GREATER,
    VK_COMPARE_OP_NOT_EQUAL,
    VK_COMPARE_OP_GREATER_OR_EQUAL,
    VK_COMPARE_OP_ALWAYS
};

inline constexpr VkStencilOp vulkan_stencil_operation[] =
{
    VK_STENCIL_OP_KEEP,
    VK_STENCIL_OP_ZERO,
    VK_STENCIL_OP_REPLACE,
    VK_STENCIL_OP_INCREMENT_AND_CLAMP,
    VK_STENCIL_OP_DECREMENT_AND_CLAMP,
    VK_STENCIL_OP_INVERT,
    VK_STENCIL_OP_INCREMENT_AND_WRAP,
    VK_STENCIL_OP_DECREMENT_AND_WRAP
};

inline constexpr VkBlendFactor vulkan_blend_factor[] =
{
    VK_BLEND_FACTOR_ZERO,
    VK_BLEND_FACTOR_ONE,
    VK_BLEND_FACTOR_SRC_COLOR,
    VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
    VK_BLEND_FACTOR_SRC_ALPHA,
    VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
    VK_BLEND_FACTOR_DST_ALPHA,
    VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
    VK_BLEND_FACTOR_DST_COLOR,
    VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
    VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
    VK_BLEND_FACTOR_CONSTANT_COLOR,
    VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
    VK_BLEND_FACTOR_SRC1_COLOR,
    VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
    VK_BLEND_FACTOR_SRC1_ALPHA,
    VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA
};

inline constexpr VkBlendOp vulkan_blend_operation[] =
{
    VK_BLEND_OP_ADD,
    VK_BLEND_OP_SUBTRACT,
    VK_BLEND_OP_REVERSE_SUBTRACT,
    VK_BLEND_OP_MIN,
    VK_BLEND_OP_MAX
};

inline constexpr VkFilter vulkan_filter[] =
{
    VK_FILTER_NEAREST,
    VK_FILTER_LINEAR
};

inline constexpr VkSamplerMipmapMode vulkan_mipmap_mode[] =
{
    VK_SAMPLER_MIPMAP_MODE_NEAREST,
    VK_SAMPLER_MIPMAP_MODE_LINEAR
};

inline constexpr VkImageLayout vulkan_image_layout[] =
{
    VK_IMAGE_LAYOUT_GENERAL,
    VK_IMAGE_LAYOUT_FRAGMENT_SHADING_RATE_ATTACHMENT_OPTIMAL_KHR,
    VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    VK_IMAGE_LAYOUT_UNDEFINED
};

inline const char* vkresult_to_string(const VkResult result)
{
    switch (result)
    {
        case VK_SUCCESS:                                            return "VK_SUCCESS";
        case VK_NOT_READY:                                          return "VK_NOT_READY";
        case VK_TIMEOUT:                                            return "VK_TIMEOUT";
        case VK_EVENT_SET:                                          return "VK_EVENT_SET";
        case VK_EVENT_RESET:                                        return "VK_EVENT_RESET";
        case VK_INCOMPLETE:                                         return "VK_INCOMPLETE";
        case VK_ERROR_OUT_OF_HOST_MEMORY:                           return "VK_ERROR_OUT_OF_HOST_MEMORY";
        case VK_ERROR_OUT_OF_DEVICE_MEMORY:                         return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
        case VK_ERROR_INITIALIZATION_FAILED:                        return "VK_ERROR_INITIALIZATION_FAILED";
        case VK_ERROR_DEVICE_LOST:                                  return "VK_ERROR_DEVICE_LOST";
        case VK_ERROR_MEMORY_MAP_FAILED:                            return "VK_ERROR_MEMORY_MAP_FAILED";
        case VK_ERROR_LAYER_NOT_PRESENT:                            return "VK_ERROR_LAYER_NOT_PRESENT";
        case VK_ERROR_EXTENSION_NOT_PRESENT:                        return "VK_ERROR_EXTENSION_NOT_PRESENT";
        case VK_ERROR_FEATURE_NOT_PRESENT:                          return "VK_ERROR_FEATURE_NOT_PRESENT";
        case VK_ERROR_INCOMPATIBLE_DRIVER:                          return "VK_ERROR_INCOMPATIBLE_DRIVER";
        case VK_ERROR_TOO_MANY_OBJECTS:                             return "VK_ERROR_TOO_MANY_OBJECTS";
        case VK_ERROR_FORMAT_NOT_SUPPORTED:                         return "VK_ERROR_FORMAT_NOT_SUPPORTED";
        case VK_ERROR_FRAGMENTED_POOL:                              return "VK_ERROR_FRAGMENTED_POOL";
        case VK_ERROR_OUT_OF_POOL_MEMORY:                           return "VK_ERROR_OUT_OF_POOL_MEMORY";
        case VK_ERROR_INVALID_EXTERNAL_HANDLE:                      return "VK_ERROR_INVALID_EXTERNAL_HANDLE";
        case VK_ERROR_SURFACE_LOST_KHR:                             return "VK_ERROR_SURFACE_LOST_KHR";
        case VK_ERROR_NATIVE_WINDOW_IN_USE_KHR:                     return "VK_ERROR_NATIVE_WINDOW_IN_USE_KHR";
        case VK_SUBOPTIMAL_KHR:                                     return "VK_SUBOPTIMAL_KHR";
        case VK_ERROR_OUT_OF_DATE_KHR:                              return "VK_ERROR_OUT_OF_DATE_KHR";
        case VK_ERROR_INCOMPATIBLE_DISPLAY_KHR:                     return "VK_ERROR_INCOMPATIBLE_DISPLAY_KHR";
        case VK_ERROR_VALIDATION_FAILED_EXT:                        return "VK_ERROR_VALIDATION_FAILED_EXT";
        case VK_ERROR_INVALID_SHADER_NV:                            return "VK_ERROR_INVALID_SHADER_NV";
        case VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT: return "VK_ERROR_INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT_EXT";
        case VK_ERROR_FRAGMENTATION_EXT:                            return "VK_ERROR_FRAGMENTATION_EXT";
        case VK_ERROR_NOT_PERMITTED_EXT:                            return "VK_ERROR_NOT_PERMITTED_EXT";
        case VK_ERROR_INVALID_DEVICE_ADDRESS_EXT:                   return "VK_ERROR_INVALID_DEVICE_ADDRESS_EXT";
        case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:          return "VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT";
        case VK_ERROR_UNKNOWN:                                      return "VK_ERROR_UNKNOWN";
        case VK_RESULT_MAX_ENUM:                                    return "VK_RESULT_MAX_ENUM";
        default:                                                    return "Unknown error code";
    }
}

inline void check_vulkan_result(VkResult result, const char* operation, const char* resource = nullptr, uint64_t bytes = 0)
{
    if (result == VK_SUCCESS)
        return;
    using namespace spartan;
    const ErrorCategory category = result == VK_ERROR_OUT_OF_DEVICE_MEMORY ? ErrorCategory::GraphicsMemory
        : result == VK_ERROR_OUT_OF_HOST_MEMORY ? ErrorCategory::SystemMemory
        : result == VK_ERROR_DEVICE_LOST ? ErrorCategory::DeviceLost : ErrorCategory::GraphicsApi;
    ErrorHandler::Fatal(category, operation, vkresult_to_string(result), resource, bytes);
}

// Evaluate graphics calls once, including in release builds.
#define SP_ASSERT_VK(vk_result) check_vulkan_result((vk_result), #vk_result)

#endif // API_GRAPHICS_VULKAN

// RHI_Context
#include "definitions.h"
namespace spartan
{
    class RHI_Context
    {
    public:
        // api specific
        #if defined(API_GRAPHICS_D3D12)
            static ID3D12Device10* device;
        #elif defined(API_GRAPHICS_VULKAN)
            static VkInstance instance;
            static VkDevice device;
            static VkPhysicalDevice device_physical;
            static uint64_t pipeline_cache_generation;
        #elif defined(API_GRAPHICS_METAL)
            static MTL::Device* device;
        #elif defined(API_GRAPHICS_WEBGPU)
            static WGPUInstance instance;
            static WGPUAdapter adapter;
            static WGPUDevice device;
        #endif

        // api agnostic
        static const char* api_version_cstr;
        static const char* api_type_str;
        static RHI_Api_Type api_type;

        // platform integration metadata, set per-api at compile time so shared code can stay api-agnostic
        static uint32_t sdl_window_flags;             // sdl window flags required by the active rhi (e.g. SDL_WINDOW_VULKAN)
        static bool     supports_imgui_multi_viewport; // whether the active rhi supports imgui's multi-viewport feature
    };
}

// Utilities
#if defined (API_GRAPHICS_D3D12)
    #include "d3d12/utility.h"
#endif
