// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "../world.h"
#include "../entity.h"
#include "../components/render.h"
#include "../../geometry/mesh.h"
#include "../../rendering/materials/material.h"
#include "../../rhi/vertex.h"
#include <fstream>

namespace spartan::wildlife
{
    // A wildlife model contains one indexed mesh per joint, relative to its pivot.
    struct Model
    {
        struct Part
        {
            std::string name;
            math::Vector3 pivot;
            std::shared_ptr<Mesh> mesh;
        };
        std::vector<Part> parts;
        std::shared_ptr<Material> material;
        bool attempted = false;

        bool Load(const std::string& species, float roughness)
        {
            using namespace math;
            const std::string directory = World::GetResourceDirectory() + "wildlife/";
            std::ifstream file(directory + species + ".fauna", std::ios::binary);
            auto read = [&](auto& value) { return !!file.read(reinterpret_cast<char*>(&value), sizeof(value)); };
            char magic[4];
            uint32_t count;
            if (!read(magic) || std::string(magic, 4) != "FAU1" || !read(count) || !count || count > 16)
                return false;

            for (uint32_t i = 0; i < count; ++i)
            {
                char name[16];
                Vector3 pivot;
                uint32_t vertex_count, index_count;
                if (!read(name) || name[15] || !read(pivot.x) || !read(pivot.y) || !read(pivot.z) ||
                    !read(vertex_count) || !read(index_count) || !vertex_count || vertex_count > 65535 ||
                    !index_count || index_count > 300000 || index_count % 3)
                    return false;

                std::vector<RHI_Vertex_PosTexNorTan> vertices;
                vertices.reserve(vertex_count);
                for (uint32_t j = 0; j < vertex_count; ++j)
                {
                    struct Vertex { float x, y, z; int8_t nx, ny, nz; uint8_t color; } v;
                    static_assert(sizeof(Vertex) == 16);
                    if (!read(v) || v.color >= 32 || (!v.nx && !v.ny && !v.nz))
                        return false;
                    const Vector3 normal = Vector3(v.nx, v.ny, v.nz).Normalized();
                    const Vector3 tangent = normal.Cross(fabsf(normal.y) < .9f ? Vector3::Up : Vector3::Right).Normalized();
                    vertices.emplace_back(Vector3(v.x,v.y,v.z), Vector2((v.color+.5f)/32, .5f), normal, tangent);
                }
                std::vector<uint32_t> indices(index_count);
                for (uint32_t& index : indices)
                {
                    uint16_t value;
                    if (!read(value) || value >= vertex_count) return false;
                    index = value;
                }
                auto mesh = std::make_shared<Mesh>();
                mesh->SetObjectName(species + "_" + name);
                mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
                mesh->AddGeometry(vertices, indices);
                mesh->CreateGpuBuffers();
                parts.push_back({name, pivot, mesh});
            }
            material = std::make_shared<Material>();
            material->SetPersistent(false);
            material->SetObjectName("wildlife_" + species);
            material->SetTexture(MaterialTextureType::Color, directory + "wildlife_palette.png");
            material->SetProperty(MaterialProperty::Roughness, roughness);
            return true;
        }

        void Prepare(const char* species, float roughness)
        {
            if (!attempted)
            {
                attempted = true;
                if (!Load(species, roughness))
                {
                    parts.clear();
                    SP_LOG_ERROR("Could not load wildlife model %s.fauna", species);
                }
            }
        }

        Entity* Spawn(Entity* parent, const char* species, const std::string& name, float roughness, float distance)
        {
            Prepare(species, roughness);
            if (!material) return nullptr;

            Entity* body = nullptr;
            for (const Part& part : parts)
            {
                Entity* entity = World::CreateEntity();
                entity->SetTransient(true);
                entity->SetParent(body ? body : parent);
                entity->SetObjectName(body ? part.name : name);
                entity->SetPositionLocal(part.pivot);
                entity->SetRotationLocal(math::Quaternion::Identity);
                entity->SetScaleLocal(math::Vector3::One);
                if (!body)
                {
                    body = entity;
                    body->AddTag("dynamic");
                }
                Render* render = entity->AddComponent<Render>();
                render->SetOwnedMesh(part.mesh);
                render->SetMaterial(material);
                render->SetMaxRenderDistance(distance);
                render->SetMaxShadowDistance(35);
                render->SetFlag(RenderFlags::ExcludeFromRayTracing);
            }
            return body;
        }
    };
}
