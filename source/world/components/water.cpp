/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include "water.h"
#include "render.h"
#include "camera.h"
#include "../entity.h"
#include "../world.h"
#include "../../geometry/mesh.h"
#include "../../geometry/geometry_generation.h"
#include "../../rendering/materials/material.h"
#include "../../rendering/renderer.h"
#include "../../file_system/file_system.h"
SP_WARNINGS_OFF
#include "../../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//=======================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

namespace spartan
{
    Water::Water(Entity* entity) : Component(entity)
    {
        SP_REGISTER_ATTRIBUTE_GET_SET(GetWaveSize, SetWaveSize, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetSurfSize, SetSurfSize, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetBiome, SetBiome, uint32_t);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetSpeciesMask, SetSpeciesMask, uint32_t);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetPopulation, SetPopulation, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetClarity, SetClarity, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_sea_level, SetSeaLevel, float);
    }

    Water::~Water()
    {
        Remove();
    }

    void Water::Initialize()
    {
        BuildSurface();
        PushToRenderer(true);
    }

    void Water::Tick()
    {
        // keep the clipmap centered under the camera, snapped to the finest cell to avoid swimming
        Camera* camera = World::GetCamera();
        if (!camera || !camera->GetEntity())
        {
            return;
        }

        const Vector3 camera_position = camera->GetEntity()->GetPosition();
        const float snap              = m_clipmap_base_cell;
        const float x                 = floor(camera_position.x / snap) * snap;
        const float z                 = floor(camera_position.z / snap) * snap;
        GetEntity()->SetPosition(Vector3(x, m_sea_level, z));
    }

    void Water::Remove()
    {
        Renderer::DisableOcean(this);
    }

    void Water::BuildSurface()
    {
        // clipmap mesh, built once in local space, the gpu recenters it on the camera each frame
        m_mesh = make_shared<Mesh>();
        m_mesh->SetObjectName("ocean");
        m_mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
        {
            vector<RHI_Vertex_PosTexNorTan> vertices;
            vector<uint32_t> indices;
            geometry_generation::generate_ocean_clipmap(
                &vertices,
                &indices,
                m_clipmap_resolution,
                m_clipmap_levels,
                m_clipmap_base_cell
            );

            // flat skirt past the clipmap so altitude never reveals a hard ocean edge
            const float clipmap_half =
                static_cast<float>(m_clipmap_resolution) *
                m_clipmap_base_cell *
                static_cast<float>(1u << (m_clipmap_levels - 1)) *
                0.5f;
            geometry_generation::generate_ocean_horizon_skirt(
                &vertices,
                &indices,
                clipmap_half * 0.98f,
                m_horizon_extent
            );

            // The displacement shader recenters the grid on the camera. Keep its topology resident.
            m_mesh->SetDynamic(true);
            m_mesh->AddGeometry(vertices, indices);
            m_mesh->CreateGpuBuffers();
        }

        // the fft passes supply displacement and normals, a little roughness is essential or the sun glint disappears
        m_material = make_shared<Material>();
        m_material->SetPersistent(false);
        m_material->SetResourceName("water_fft" + string(EXTENSION_MATERIAL));
        m_material->SetColor(Color(0.0f, 0.09f, 0.13f, 0.9f));
        m_material->SetProperty(MaterialProperty::Roughness,            0.05f);
        m_material->SetProperty(MaterialProperty::SubsurfaceScattering, 0.3f);
        m_material->SetProperty(MaterialProperty::IsWater,              1.0f);
        m_material->SetProperty(MaterialProperty::Ior,                  Material::EnumToIor(MaterialIor::Water));

        // render the surface through the standard transparent path; the clipmap is flat in object
        // space and displaced on the gpu, so it stays out of the tlas or reflection rays from wave
        // troughs below sea level hit its undisplaced plane
        if (Render* render = GetEntity()->AddComponent<Render>())
        {
            render->SetMesh(m_mesh.get());
            render->SetMaterial(m_material);
            render->SetFlag(RenderFlags::CastsShadows, false);
            render->SetFlag(RenderFlags::ExcludeFromRayTracing, true);
        }
    }

    void Water::PushToRenderer(const bool spectrum_dirty)
    {
        if (!m_mesh || !m_material)
        {
            return;
        }

        Renderer::EnableOcean(this, spectrum_dirty);
    }

    void Water::Save(pugi::xml_node& node)
    {
        pugi::xml_node water = node.append_child("water");
        water.append_attribute("biome")        = GetBiome();
        water.append_attribute("species_mask") = GetSpeciesMask();
        water.append_attribute("population")   = GetPopulation();
        water.append_attribute("wave_size") = GetWaveSize();
        water.append_attribute("surf_size") = m_surf_size;
        water.append_attribute("clarity")   = GetClarity();
        water.append_attribute("sea_level") = m_sea_level;
    }

    void Water::Load(pugi::xml_node& node)
    {
        pugi::xml_node water = node.child("water");
        if (!water)
        {
            return;
        }

        // Older worlds stored two height multipliers and several lighting overrides.
        // Preserve their combined wave size and particle density while restoring
        // consistent geometry, normals and automatic detail/caustics.
        float legacy_size = water.attribute("amplitude").as_float(1.0f)
            * water.attribute("displacement_scale").as_float(1.0f);
        float legacy_clarity = 1.0f - water.attribute("turbidity").as_float(1.0f) / 4.0f;
        SetBiome(water.attribute("biome").as_uint(None));
        SetSpeciesMask(water.attribute("species_mask").as_uint(default_species));
        SetPopulation(water.attribute("population").as_float(0.65f));
        SetWaveSize(water.attribute("wave_size").as_float(legacy_size));
        SetSurfSize(water.attribute("surf_size").as_float(m_surf_size));
        SetClarity(water.attribute("clarity").as_float(legacy_clarity));
        SetSeaLevel(water.attribute("sea_level").as_float(m_sea_level));

        // Initialize owns geometry creation; loading settings must also work before it.
        PushToRenderer(true);
    }
}
