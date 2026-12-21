/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES =================
#include "pipeline_state.h"
#include <atomic>
#include <future>
#include <memory>
#include "../core/spartan_object.h"
//============================

namespace spartan
{
    class RHI_Pipeline : public SpartanObject
    {
    public:
        RHI_Pipeline() = default;
        RHI_Pipeline(RHI_PipelineState& pipeline_state, RHI_DescriptorSetLayout* descriptor_set_layout = nullptr);
        ~RHI_Pipeline();
        bool IsReady() const { return m_ready.load(std::memory_order_acquire); }
        void WaitForCompilation() const
        {
            if (!IsReady() && m_compile_task.valid())
                m_compile_task.wait();
        }

        RHI_PipelineState* GetState()            { return &m_state; }
        void* GetRhiResource() const             { return m_rhi_resource; }
        void* GetRhiResourceLayout() const       { return m_rhi_resource_layout; }
        void SetRhiResource(void* resource)      { m_rhi_resource = resource; }
        void SetRhiResourceLayout(void* layout)  { m_rhi_resource_layout = layout; }
        uint32_t GetPushConstantStages() const   { return m_push_constant_stages; }

        using CreateCallback = void (*)(const RHI_PipelineState&);
        static void SetCreateCallback(CreateCallback callback);

    private:
        void Create(RHI_PipelineState& pipeline_state, RHI_DescriptorSetLayout* descriptor_set_layout = nullptr);
        std::atomic<bool> m_ready = false;
        std::future<void> m_compile_task;
        std::shared_ptr<void> m_compilation_inputs;
        RHI_PipelineState m_state;
 
        // rhi
        void* m_rhi_resource          = nullptr;
        void* m_rhi_resource_layout   = nullptr;
        uint32_t m_push_constant_stages = 0;
    };
}
