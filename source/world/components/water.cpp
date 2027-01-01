/*
Copyright(c) 2015-2027 Panos Karabelas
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
#include <array>
#include <map>
#include <string_view>
#include <tuple>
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
    namespace
    {
        // a fountain needs finer rings than a pool, both stay fine enough for the shortest wake the solver carries there
        constexpr float body_cell_min       = 0.03f;
        constexpr float body_cell_max       = 0.25f;
        constexpr uint32_t body_cells_max   = 256;

        // a level repeats the same basin many times, bodies of one size share a grid
        shared_ptr<Mesh> get_body_mesh(const float size_x, const float size_z, const bool round)
        {
            static map<tuple<float, float, bool>, weak_ptr<Mesh>> meshes;
            weak_ptr<Mesh>& slot = meshes[{ size_x, size_z, round }];
            if (shared_ptr<Mesh> mesh = slot.lock())
            {
                return mesh;
            }

            vector<RHI_Vertex_PosTexNorTan> vertices;
            vector<uint32_t> indices;
            const float cell       = clamp(min(size_x, size_z) / 64.0f, body_cell_min, body_cell_max);
            const uint32_t cells_x = clamp(static_cast<uint32_t>(ceilf(size_x / cell)), 1u, body_cells_max);
            const uint32_t cells_z = clamp(static_cast<uint32_t>(ceilf(size_z / cell)), 1u, body_cells_max);
            geometry_generation::generate_water_surface(&vertices, &indices, size_x, size_z, cells_x, cells_z, round);

            // the displacement shader moves the grid, so its topology stays resident and is never simplified
            shared_ptr<Mesh> mesh = make_shared<Mesh>();
            mesh->SetObjectName("water_body");
            mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
            mesh->SetDynamic(true);
            mesh->AddGeometry(vertices, indices);
            mesh->CreateGpuBuffers();
            slot = mesh;
            return mesh;
        }
    }

    Water::Water(Entity* entity) : Component(entity)
    {
        SP_REGISTER_ATTRIBUTE_GET_SET(GetWaveSize, SetWaveSize, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetSurfSize, SetSurfSize, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetBiome, SetBiome, uint32_t);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetSpeciesMask, SetSpeciesMask, uint32_t);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetPopulation, SetPopulation, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetClarity, SetClarity, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_sea_level, SetSeaLevel, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetSizeX, SetSizeX, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetSizeZ, SetSizeZ, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetDepth, SetDepth, float);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetRound, SetRound, bool);
        SP_REGISTER_ATTRIBUTE_GET_SET(GetTint, SetTint, math::Vector3);
    }

    Water::~Water()
    {
        Remove();
    }

    void Water::Initialize()
    {
        // the surface is built on the first tick, a size set right after the component was added must not pay for a sea first
        GetEntity()->AddComponent<Render>();
        m_surface_dirty = true;
    }

    float Water::GetSeaLevel() const
    {
        return IsBounded() ? GetEntity()->GetPosition().y : m_sea_level;
    }

    void Water::SetSize(float x, float z)
    {
        x = Sanitize(x, 0.0f, 1000.0f, 0.0f);
        z = Sanitize(z, 0.0f, 1000.0f, 0.0f);
        m_surface_dirty |= x != m_size_x || z != m_size_z;
        m_size_x         = x;
        m_size_z         = z;
    }

    void Water::SetDepth(float depth)
    {
        depth            = Sanitize(depth, 0.02f, 100.0f, 1.2f);
        m_surface_dirty |= depth != m_depth;
        m_depth          = depth;
    }

    void Water::SetRound(bool round)
    {
        m_surface_dirty |= round != m_round;
        m_round          = round;
    }

    void Water::SetTint(const Vector3& tint)
    {
        const Vector3 value(Sanitize(tint.x, 0.0f, 1.0f, 0.1f), Sanitize(tint.y, 0.0f, 1.0f, 0.62f), Sanitize(tint.z, 0.0f, 1.0f, 0.66f));
        m_surface_dirty |= value != m_tint;
        m_tint           = value;
    }

    void Water::Tick()
    {
        if (m_surface_dirty)
        {
            BuildSurface();
        }

        if (IsBounded())
        {
            PushBody();
            return;
        }

        // keep the clipmap centered under the camera, snapped to the finest cell to avoid swimming
        Camera* camera = World::GetCamera();
        if (!camera || !camera->GetEntity())
        {
            return;
        }

        if (!m_follows_camera)
        {
            m_follows_camera = true;
            m_rest_position  = GetEntity()->GetPosition();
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
        Renderer::RemoveWaterBody(this);
    }

    void Water::BuildSurface()
    {
        m_surface_dirty = false;
        if (IsBounded())
        {
            // a component without a size is the sea, which drags the entity along with the camera
            if (m_follows_camera)
            {
                m_follows_camera = false;
                GetEntity()->SetPosition(m_rest_position);
            }
            Renderer::DisableOcean(this);
            BuildBody();
        }
        else
        {
            Renderer::RemoveWaterBody(this);
            BuildSea();
            PushToRenderer(true);
        }
    }

    void Water::BuildBody()
    {
        m_mesh     = get_body_mesh(m_size_x, m_size_z, m_round);
        m_material = make_shared<Material>();
        m_material->SetPersistent(false);
        // the resource cache shares materials by name, so the name carries the settings, equal pools share one and a changed one gets its own
        const array<float, 8> settings = { m_size_x, m_size_z, m_depth, m_tint.x, m_tint.y, m_tint.z, GetClarity(), GetWaveSize() };
        const size_t settings_hash     = hash<string_view>{}(string_view(reinterpret_cast<const char*>(settings.data()), sizeof(settings)));
        m_material->SetResourceName("water_body_" + to_string(settings_hash) + EXTENSION_MATERIAL);
        m_material->SetColor(Color(m_tint.x, m_tint.y, m_tint.z, 0.25f));
        m_material->SetProperty(MaterialProperty::Roughness, 0.03f);
        m_material->SetProperty(MaterialProperty::Ior,       Material::EnumToIor(MaterialIor::Water));
        // 2 marks the surface as owned by this component, the shaders then give it the waves of the sea
        m_material->SetProperty(MaterialProperty::IsWater,    2.0f);
        m_material->SetProperty(MaterialProperty::Thickness,  m_depth);
        m_material->SetProperty(MaterialProperty::Absorption, (1.0f - GetClarity()) * 0.02f);
        // water has no height map, the slot carries the distance between the walls that limits the waves
        m_material->SetProperty(MaterialProperty::Height,     min(m_size_x, m_size_z));
        m_material->SetProperty(MaterialProperty::Normal,     GetWaveSize());

        // the grid is displaced on the gpu, a ray would hit the flat one and close the basin to every traced light
        if (Render* render = GetEntity()->AddComponent<Render>())
        {
            render->SetMesh(m_mesh.get());
            render->SetMaterial(m_material);
            render->SetFlag(RenderFlags::CastsShadows, false);
            render->SetFlag(RenderFlags::ExcludeFromRayTracing, true);
        }
    }

    void Water::PushBody()
    {
        const Vector3 scale  = GetEntity()->GetScale();
        const Vector3 centre = GetEntity()->GetPosition();
        const Vector3 right  = GetEntity()->GetRight();
        const float length   = sqrtf(right.x * right.x + right.z * right.z);

        WaterBody body;
        body.owner     = this;
        body.centre    = Vector2(centre.x, centre.z);
        body.axis_x    = length > 1e-4f ? Vector2(right.x / length, right.z / length) : Vector2(1.0f, 0.0f);
        body.half      = Vector2(m_size_x * fabsf(scale.x), m_size_z * fabsf(scale.z)) * 0.5f;
        body.level     = centre.y;
        body.depth     = m_depth;
        body.fetch     = min(m_size_x, m_size_z);
        body.wave_size = GetWaveSize();
        body.round     = m_round;
        Renderer::SetWaterBody(body);
    }

    void Water::BuildSea()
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
        // the waves of a bounded body are a scale in its material, they never touch the shared spectrum
        if (IsBounded())
        {
            m_surface_dirty = true;
            return;
        }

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
        if (IsBounded())
        {
            water.append_attribute("size_x") = m_size_x;
            water.append_attribute("size_z") = m_size_z;
            water.append_attribute("depth")  = m_depth;
            water.append_attribute("round")  = m_round;
            water.append_attribute("tint_r") = m_tint.x;
            water.append_attribute("tint_g") = m_tint.y;
            water.append_attribute("tint_b") = m_tint.z;
        }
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
        SetSize(water.attribute("size_x").as_float(0.0f), water.attribute("size_z").as_float(0.0f));
        SetDepth(water.attribute("depth").as_float(m_depth));
        SetRound(water.attribute("round").as_bool(false));
        SetTint(Vector3(water.attribute("tint_r").as_float(m_tint.x), water.attribute("tint_g").as_float(m_tint.y), water.attribute("tint_b").as_float(m_tint.z)));
        m_surface_dirty = true;
    }
}
