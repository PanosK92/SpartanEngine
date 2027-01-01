/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES =================
#include "pch.h"
#include "geometry_generation.h"
#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <numeric>
//============================

namespace spartan::geometry_generation
{
    void generate_arc(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        float radius, float inner_radius, float depth,
        float start_radians, float sweep_radians, uint32_t segments
    )
    {
        using namespace math;
        // Independent faces preserve hard rim edges; radial faces have smooth normals.
        float u_start = 0.0f, u_end = 1.0f;
        const auto face = [&](const Vector3& a, const Vector3& b, const Vector3& c, const Vector3& d,
                              const Vector3& na, const Vector3& nb, const Vector3& nc, const Vector3& nd)
        {
            const uint32_t base = static_cast<uint32_t>(vertices->size());
            const Vector3 positions[] = { a, b, c, d };
            const Vector3 normals[] = { na, nb, nc, nd };
            const Vector2 uvs[] = { {u_start, 0.0f}, {u_end, 0.0f}, {u_end, 1.0f}, {u_start, 1.0f} };
            for (uint32_t i = 0; i < 4; i++)
            {
                const Vector3 reference = std::abs(normals[i].z) < 0.9f ? Vector3(0, 0, 1) : Vector3(0, 1, 0);
                const Vector2 uv = std::abs(normals[i].z) > 0.9f ?
                    Vector2(0.5f + positions[i].x / (2.0f * radius), 0.5f + positions[i].y / (2.0f * radius)) : uvs[i];
                vertices->emplace_back(positions[i], uv, normals[i], Vector3::Cross(reference, normals[i]).Normalized());
            }
            for (uint32_t i = 1; i < 3; i++)
            {
                const Vector3 cross = Vector3::Cross(positions[i] - a, positions[i + 1] - a);
                if (cross.LengthSquared() == 0.0f)
                    continue; // sector center collapses one of the two triangles
                indices->push_back(base);
                const bool forward = Vector3::Dot(cross, na) > 0.0f;
                indices->push_back(base + (forward ? i : i + 1));
                indices->push_back(base + (forward ? i + 1 : i));
            }
        };
        const Vector3 front(0, 0, 1), back(0, 0, -1);
        const float half_depth = depth * 0.5f;
        const bool closed = std::abs(sweep_radians - pi_2) < 0.000001f;
        for (uint32_t i = 0; i < segments; i++)
        {
            u_start = static_cast<float>(i) / static_cast<float>(segments);
            u_end = static_cast<float>(i + 1) / static_cast<float>(segments);
            const float angle0 = start_radians + sweep_radians * static_cast<float>(i) / static_cast<float>(segments);
            const float angle1 = closed && i + 1 == segments ? start_radians :
                start_radians + sweep_radians * static_cast<float>(i + 1) / static_cast<float>(segments);
            const Vector3 n0(std::cos(angle0), std::sin(angle0), 0);
            const Vector3 n1(std::cos(angle1), std::sin(angle1), 0);
            const Vector3 o0 = n0 * radius, o1 = n1 * radius;
            const Vector3 i0 = n0 * inner_radius, i1 = n1 * inner_radius;
            const Vector3 z(0, 0, half_depth);
            face(i0 + z, o0 + z, o1 + z, i1 + z, front, front, front, front);
            if (depth == 0.0f)
                continue;
            face(i0 - z, o0 - z, o1 - z, i1 - z, back, back, back, back);
            face(o0 - z, o1 - z, o1 + z, o0 + z, n0, n1, n1, n0);
            if (inner_radius > 0.0f)
                face(i0 - z, i1 - z, i1 + z, i0 + z, -n0, -n1, -n1, -n0);
            if (!closed && i == 0)
            {
                const Vector3 normal(n0.y, -n0.x, 0);
                face(i0 - z, o0 - z, o0 + z, i0 + z, normal, normal, normal, normal);
            }
            if (!closed && i + 1 == segments)
            {
                const Vector3 normal(-n1.y, n1.x, 0);
                face(i1 - z, o1 - z, o1 + z, i1 + z, normal, normal, normal, normal);
            }
        }
    }

    void generate_cube(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices)
    {

        using namespace math;

        // front
        vertices->emplace_back(Vector3(-0.5f, -0.5f, -0.5f), Vector2(0, 1), Vector3(0, 0, -1), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(-0.5f, 0.5f, -0.5f), Vector2(0, 0), Vector3(0, 0, -1), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(0.5f, -0.5f, -0.5f), Vector2(1, 1), Vector3(0, 0, -1), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(0.5f, 0.5f, -0.5f), Vector2(1, 0), Vector3(0, 0, -1), Vector3(0, 1, 0));

        // bottom
        vertices->emplace_back(Vector3(-0.5f, -0.5f, 0.5f), Vector2(0, 1), Vector3(0, -1, 0), Vector3(1, 0, 0));
        vertices->emplace_back(Vector3(-0.5f, -0.5f, -0.5f), Vector2(0, 0), Vector3(0, -1, 0), Vector3(1, 0, 0));
        vertices->emplace_back(Vector3(0.5f, -0.5f, 0.5f), Vector2(1, 1), Vector3(0, -1, 0), Vector3(1, 0, 0));
        vertices->emplace_back(Vector3(0.5f, -0.5f, -0.5f), Vector2(1, 0), Vector3(0, -1, 0), Vector3(1, 0, 0));

        // back
        vertices->emplace_back(Vector3(-0.5f, -0.5f, 0.5f), Vector2(1, 1), Vector3(0, 0, 1), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(-0.5f, 0.5f, 0.5f), Vector2(1, 0), Vector3(0, 0, 1), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(0.5f, -0.5f, 0.5f), Vector2(0, 1), Vector3(0, 0, 1), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(0.5f, 0.5f, 0.5f), Vector2(0, 0), Vector3(0, 0, 1), Vector3(0, 1, 0));

        // top
        vertices->emplace_back(Vector3(-0.5f, 0.5f, 0.5f), Vector2(0, 0), Vector3(0, 1, 0), Vector3(1, 0, 0));
        vertices->emplace_back(Vector3(-0.5f, 0.5f, -0.5f), Vector2(0, 1), Vector3(0, 1, 0), Vector3(1, 0, 0));
        vertices->emplace_back(Vector3(0.5f, 0.5f, 0.5f), Vector2(1, 0), Vector3(0, 1, 0), Vector3(1, 0, 0));
        vertices->emplace_back(Vector3(0.5f, 0.5f, -0.5f), Vector2(1, 1), Vector3(0, 1, 0), Vector3(1, 0, 0));

        // left
        vertices->emplace_back(Vector3(-0.5f, -0.5f, 0.5f), Vector2(0, 1), Vector3(-1, 0, 0), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(-0.5f, 0.5f, 0.5f), Vector2(0, 0), Vector3(-1, 0, 0), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(-0.5f, -0.5f, -0.5f), Vector2(1, 1), Vector3(-1, 0, 0), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(-0.5f, 0.5f, -0.5f), Vector2(1, 0), Vector3(-1, 0, 0), Vector3(0, 1, 0));

        // right
        vertices->emplace_back(Vector3(0.5f, -0.5f, 0.5f), Vector2(1, 1), Vector3(1, 0, 0), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(0.5f, 0.5f, 0.5f), Vector2(1, 0), Vector3(1, 0, 0), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(0.5f, -0.5f, -0.5f), Vector2(0, 1), Vector3(1, 0, 0), Vector3(0, 1, 0));
        vertices->emplace_back(Vector3(0.5f, 0.5f, -0.5f), Vector2(0, 0), Vector3(1, 0, 0), Vector3(0, 1, 0));

        // front
        indices->emplace_back(0); indices->emplace_back(1); indices->emplace_back(2);
        indices->emplace_back(2); indices->emplace_back(1); indices->emplace_back(3);

        // bottom
        indices->emplace_back(4); indices->emplace_back(5); indices->emplace_back(6);
        indices->emplace_back(6); indices->emplace_back(5); indices->emplace_back(7);

        // back
        indices->emplace_back(10); indices->emplace_back(9); indices->emplace_back(8);
        indices->emplace_back(11); indices->emplace_back(9); indices->emplace_back(10);

        // top
        indices->emplace_back(14); indices->emplace_back(13); indices->emplace_back(12);
        indices->emplace_back(15); indices->emplace_back(13); indices->emplace_back(14);

        // left
        indices->emplace_back(16); indices->emplace_back(17); indices->emplace_back(18);
        indices->emplace_back(18); indices->emplace_back(17); indices->emplace_back(19);

        // right
        indices->emplace_back(22); indices->emplace_back(21); indices->emplace_back(20);
        indices->emplace_back(23); indices->emplace_back(21); indices->emplace_back(22);
    
    }

    void generate_quad(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices)
    {

        using namespace math;

        vertices->emplace_back(Vector3(-0.5f, 0.0f, 0.5f),  Vector2(0, 0), Vector3(0, 1, 0), Vector3(1, 0, 0)); // 0 top-left
        vertices->emplace_back(Vector3(0.5f,  0.0f, 0.5f),  Vector2(1, 0), Vector3(0, 1, 0), Vector3(1, 0, 0)); // 1 top-right
        vertices->emplace_back(Vector3(-0.5f, 0.0f, -0.5f), Vector2(0, 1), Vector3(0, 1, 0), Vector3(1, 0, 0)); // 2 bottom-left
        vertices->emplace_back(Vector3(0.5f,  0.0f, -0.5f), Vector2(1, 1), Vector3(0, 1, 0), Vector3(1, 0, 0)); // 3 bottom-right

        indices->emplace_back(3);
        indices->emplace_back(2);
        indices->emplace_back(0);
        indices->emplace_back(3);
        indices->emplace_back(0);
        indices->emplace_back(1);
    
    }

    void generate_grid(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices, uint32_t grid_points_per_dimension, float extent)
    {

        using namespace math;
    
        const float spacing = extent / static_cast<float>(grid_points_per_dimension - 1); // scale spacing based on extent
        const Vector3 normal(0, 1, 0);  // upward-facing normal (Y-axis)
        const Vector3 tangent(1, 0, 0); // tangent along X-axis
    
        // generate vertices
        for (uint32_t i = 0; i < grid_points_per_dimension; ++i)
        {
            for (uint32_t j = 0; j < grid_points_per_dimension; ++j)
            {
                const float x = static_cast<float>(i) * spacing - (extent / 2.0f); // center the grid around origin
                const float z = static_cast<float>(j) * spacing - (extent / 2.0f); // center the grid around origin
                const Vector2 uv(static_cast<float>(i) / (grid_points_per_dimension - 1), static_cast<float>(j) / (grid_points_per_dimension - 1)); // normalized UVs [0,1]
                vertices->emplace_back(Vector3(x, 0.0f, z), uv, normal, tangent);
            }
        }
    
        // generate indices (clockwise winding order for DirectX with back-face culling)
        for (uint32_t i = 0; i < grid_points_per_dimension - 1; ++i)
        {
            for (uint32_t j = 0; j < grid_points_per_dimension - 1; ++j)
            {
                int top_left     = i * grid_points_per_dimension + j;
                int top_right    = i * grid_points_per_dimension + j + 1;
                int bottom_left  = (i + 1) * grid_points_per_dimension + j;
                int bottom_right = (i + 1) * grid_points_per_dimension + j + 1;
    
                // triangle 1 (top-left, bottom-right, bottom-left) - clockwise when viewed from above
                indices->emplace_back(top_left);
                indices->emplace_back(bottom_right);
                indices->emplace_back(bottom_left);
    
                // triangle 2 (top-left, top-right, bottom-right) - clockwise when viewed from above
                indices->emplace_back(top_left);
                indices->emplace_back(top_right);
                indices->emplace_back(bottom_right);
            }
        }
    
    }



    // camera centered ocean clipmap, each outer level doubles the cell size and skips the inner block so the rings tile
    void generate_water_surface(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices, float size_x, float size_z, uint32_t cells_x, uint32_t cells_z, bool round)
    {
        using namespace math;

        vertices->reserve(static_cast<size_t>(cells_x + 1) * (cells_z + 1));
        indices->reserve(static_cast<size_t>(cells_x) * cells_z * 6);
        for (uint32_t i = 0; i <= cells_x; ++i)
        {
            for (uint32_t j = 0; j <= cells_z; ++j)
            {
                const Vector2 uv(static_cast<float>(i) / cells_x, static_cast<float>(j) / cells_z);
                const float u = uv.x * 2.0f - 1.0f;
                const float v = uv.y * 2.0f - 1.0f;
                // the elliptical map keeps every cell of the grid close to its square shape
                const float x = round ? u * sqrtf(1.0f - 0.5f * v * v) : u;
                const float z = round ? v * sqrtf(1.0f - 0.5f * u * u) : v;
                vertices->emplace_back(Vector3(x * size_x * 0.5f, 0.0f, z * size_z * 0.5f), uv, Vector3(0, 1, 0), Vector3(1, 0, 0));
            }
        }

        const uint32_t stride = cells_z + 1;
        for (uint32_t i = 0; i < cells_x; ++i)
        {
            for (uint32_t j = 0; j < cells_z; ++j)
            {
                const uint32_t a = i * stride + j;
                const uint32_t b = a + stride;
                for (uint32_t index : { a, b + 1, b, a, a + 1, b + 1 })
                {
                    indices->emplace_back(index);
                }
            }
        }
    }

    void generate_ocean_clipmap(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices, uint32_t outer_resolution, uint32_t levels, float base_cell_size)
    {

        using namespace math;

        const Vector3 normal(0, 1, 0);
        const Vector3 tangent(1, 0, 0);
        uint32_t previous_resolution = 0;

        for (uint32_t level = 0; level < levels; ++level)
        {
            // Keep the short wind waves around the camera. A transition ring
            // returns to the original grid at 64 m without doubling distant work.
            uint32_t resolution = outer_resolution;
            if (levels >= 4 && level < 3)
                resolution += level < 2 ? outer_resolution : outer_resolution / 2;

            const uint32_t verts_per_side = resolution + 1;

            // Each cell spans two of the previous level's cells. Match the
            // hole to that level's physical extent even when the counts differ.
            const uint32_t hole_begin = resolution / 2 - previous_resolution / 4;
            const uint32_t hole_end   = resolution - hole_begin;
            previous_resolution = resolution;
            const float cell      = base_cell_size * static_cast<float>(1u << level);
            const float half      = resolution * cell * 0.5f;
            const uint32_t v_base = static_cast<uint32_t>(vertices->size());

            for (uint32_t i = 0; i < verts_per_side; ++i)
            {
                for (uint32_t j = 0; j < verts_per_side; ++j)
                {
                    float x = static_cast<float>(i) * cell - half;
                    float z = static_cast<float>(j) * cell - half;

                    // collapse fine ring edges onto the next coarser grid
                    if (level + 1 < levels)
                    {
                        const float coarse_cell = cell * 2.0f;
                        if (i == 0 || i == resolution)
                        {
                            z = round(z / coarse_cell) * coarse_cell;
                        }
                        if (j == 0 || j == resolution)
                        {
                            x = round(x / coarse_cell) * coarse_cell;
                        }
                    }

                    const Vector2 uv(static_cast<float>(i) / resolution, static_cast<float>(j) / resolution);
                    vertices->emplace_back(Vector3(x, 0.0f, z), uv, normal, tangent);
                }
            }

            for (uint32_t i = 0; i < resolution; ++i)
            {
                for (uint32_t j = 0; j < resolution; ++j)
                {
                    // outer levels leave a hole for the finer level nested inside them
                    const bool inner_hole = i >= hole_begin && i < hole_end && j >= hole_begin && j < hole_end;
                    if (inner_hole)
                    {
                        continue;
                    }

                    const uint32_t top_left     = v_base + i * verts_per_side + j;
                    const uint32_t top_right    = v_base + i * verts_per_side + j + 1;
                    const uint32_t bottom_left  = v_base + (i + 1) * verts_per_side + j;
                    const uint32_t bottom_right = v_base + (i + 1) * verts_per_side + j + 1;

                    indices->emplace_back(top_left);
                    indices->emplace_back(bottom_right);
                    indices->emplace_back(bottom_left);
                    indices->emplace_back(top_left);
                    indices->emplace_back(top_right);
                    indices->emplace_back(bottom_right);
                }
            }
        }
    
    }

    void generate_ocean_horizon_skirt(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        float inner_half_extent,
        float outer_half_extent
    )
    {
        using namespace math;

        if (!vertices || !indices || outer_half_extent <= inner_half_extent)
        {
            return;
        }

        const Vector3 normal(0, 1, 0);
        const Vector3 tangent(1, 0, 0);
        const float i = inner_half_extent;
        const float o = outer_half_extent;
        const uint32_t v_base = static_cast<uint32_t>(vertices->size());

        // inner square then outer square, four quads between them
        const Vector3 corners[8] =
        {
            Vector3(-i, 0, -i), Vector3( i, 0, -i), Vector3( i, 0,  i), Vector3(-i, 0,  i),
            Vector3(-o, 0, -o), Vector3( o, 0, -o), Vector3( o, 0,  o), Vector3(-o, 0,  o)
        };

        for (uint32_t c = 0; c < 8; ++c)
        {
            const Vector2 uv(
                (corners[c].x / o) * 0.5f + 0.5f,
                (corners[c].z / o) * 0.5f + 0.5f
            );
            vertices->emplace_back(corners[c], uv, normal, tangent);
        }

        const uint32_t quads[4][4] =
        {
            { 0, 1, 5, 4 },
            { 1, 2, 6, 5 },
            { 2, 3, 7, 6 },
            { 3, 0, 4, 7 }
        };

        for (uint32_t q = 0; q < 4; ++q)
        {
            const uint32_t a = v_base + quads[q][0];
            const uint32_t b = v_base + quads[q][1];
            const uint32_t c = v_base + quads[q][2];
            const uint32_t d = v_base + quads[q][3];
            indices->emplace_back(a);
            indices->emplace_back(c);
            indices->emplace_back(d);
            indices->emplace_back(a);
            indices->emplace_back(b);
            indices->emplace_back(c);
        }
    }

    void generate_sphere(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices, float radius, int slices, int stacks)
    {

        using namespace math;

        Vector3 normal = Vector3(0, 1, 0);
        Vector3 tangent = Vector3(1, 0, 0);
        vertices->emplace_back(Vector3(0, radius, 0), Vector2::Zero, normal, tangent);

        const float phi_step   = pi / stacks;
        const float theta_step = 2.0f * pi / slices;

        for (int i = 1; i <= stacks - 1; i++)
        {
            const float phi = i * phi_step;
            for (int j = 0; j <= slices; j++)
            {
                const float theta = j * theta_step;
                Vector3 p = Vector3(
                    (radius * sin(phi) * cos(theta)),
                    (radius * cos(phi)),
                    (radius * sin(phi) * sin(theta))
                );

                Vector3 t = Vector3(-radius * sin(phi) * sin(theta), 0, radius * sin(phi) * cos(theta)).Normalized();
                Vector3 n = p.Normalized();
                Vector2 uv = Vector2(theta / (pi * 2), phi / pi);
                vertices->emplace_back(p, uv, n, t);
            }
        }

        normal = Vector3(0, -1, 0);
        tangent = Vector3(1, 0, 0);
        vertices->emplace_back(Vector3(0, -radius, 0), Vector2(0, 1), normal, tangent);

        for (int i = 1; i <= slices; i++)
        {
            indices->emplace_back(0);
            indices->emplace_back(i + 1);
            indices->emplace_back(i);
        }
        int base_index = 1;
        const int ring_vertex_count = slices + 1;
        for (int i = 0; i < stacks - 2; i++)
        {
            for (int j = 0; j < slices; j++)
            {
                indices->emplace_back(base_index + i * ring_vertex_count + j);
                indices->emplace_back(base_index + i * ring_vertex_count + j + 1);
                indices->emplace_back(base_index + (i + 1) * ring_vertex_count + j);

                indices->emplace_back(base_index + (i + 1) * ring_vertex_count + j);
                indices->emplace_back(base_index + i * ring_vertex_count + j + 1);
                indices->emplace_back(base_index + (i + 1) * ring_vertex_count + j + 1);
            }
        }
        int south_pole_index = (int)vertices->size() - 1;
        base_index = south_pole_index - ring_vertex_count;
        for (int i = 0; i < slices; i++)
        {
            indices->emplace_back(south_pole_index);
            indices->emplace_back(base_index + i);
            indices->emplace_back(base_index + i + 1);
        }
    
    }

    void generate_cylinder(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices, float radius_top, float radius_bottom, float height, int slices, int stacks)
    {

        using namespace math;

        const float stack_height = height / stacks;
        const float radius_step = (radius_top - radius_bottom) / stacks;
        const float ring_count = (float)(stacks + 1);

        for (int i = 0; i < ring_count; i++)
        {
            const float y = -0.5f * height + i * stack_height;
            const float r = radius_bottom + i * radius_step;
            const float theta_step = 2.0f * pi / slices;
            for (int j = 0; j <= slices; j++)
            {
                const float c = cos(j * theta_step);
                const float s = sin(j * theta_step);

                Vector3 v = Vector3(r*c, y, r*s);
                Vector2 uv = Vector2((float)j / slices, 1.0f - (float)i / stacks);
                Vector3 t = Vector3(-s, 0.0f, c);

                const float dr = radius_bottom - radius_top;
                Vector3 bitangent = Vector3(dr*c, -height, dr*s);

                Vector3 n = Vector3::Cross(t, bitangent).Normalized();
                vertices->emplace_back(v, uv, n, t);

            }
        }

        const int ring_vertex_count = slices + 1;
        for (int i = 0; i < stacks; i++)
        {
            for (int j = 0; j < slices; j++)
            {
                indices->push_back(i * ring_vertex_count + j);
                indices->push_back((i + 1) * ring_vertex_count + j);
                indices->push_back((i + 1) * ring_vertex_count + j + 1);

                indices->push_back(i * ring_vertex_count + j);
                indices->push_back((i + 1) * ring_vertex_count + j + 1);
                indices->push_back(i * ring_vertex_count + j + 1);
            }
        }

        // build top cap
        int base_index = (int)vertices->size();
        float y = 0.5f * height;
        const float theta_step = 2.0f * pi / slices;

        Vector3 normal;
        Vector3 tangent;

        for (int i = 0; i <= slices; i++)
        {
            const float x = radius_top * cos(i*theta_step);
            const float z = radius_top * sin(i*theta_step);
            const float u = x / height + 0.5f;
            const float v = z / height + 0.5f;

            normal = Vector3(0, 1, 0);
            tangent = Vector3(1, 0, 0);
            vertices->emplace_back(Vector3(x, y, z), Vector2(u, v), normal, tangent);
        }

        normal = Vector3(0, 1, 0);
        tangent = Vector3(1, 0, 0);
        vertices->emplace_back(Vector3(0, y, 0), Vector2(0.5f, 0.5f), normal, tangent);

        int center_index = (int)vertices->size() - 1;
        for (int i = 0; i < slices; i++)
        {
            indices->push_back(center_index);
            indices->push_back(base_index + i + 1);
            indices->push_back(base_index + i);
        }

        // build bottom cap
        base_index = (int)vertices->size();
        y = -0.5f * height;

        for (int i = 0; i <= slices; i++)
        {
            const float x = radius_bottom * cos(i * theta_step);
            const float z = radius_bottom * sin(i * theta_step);
            const float u = x / height + 0.5f;
            const float v = z / height + 0.5f;

            normal  = Vector3(0, -1, 0);
            tangent = Vector3(1, 0, 0);
            vertices->emplace_back(Vector3(x, y, z), Vector2(u, v), normal, tangent);
        }

        normal  = Vector3(0, -1, 0);
        tangent = Vector3(1, 0, 0);
        vertices->emplace_back(Vector3(0, y, 0), Vector2(0.5f, 0.5f), normal, tangent);

        center_index = (int)vertices->size() - 1;
        for (int i = 0; i < slices; i++)
        {
            indices->push_back(center_index);
            indices->push_back(base_index + i);
            indices->push_back(base_index + i + 1);
        }
    
    }

    void generate_cone(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices, float radius, float height)
    {

        generate_cylinder(vertices, indices, 0.0f, radius, height, 32, 8);
    
    }

    void generate_rounded_box(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        const math::Vector3& size,
        float radius,
        uint32_t segments
    )
    {

        using namespace math;

        const Vector3 half_size = size * 0.5f;
        radius = std::clamp(
            radius,
            0.0001f,
            std::min({ half_size.x, half_size.y, half_size.z })
        );
        segments = std::max(segments, 1u);

        const Vector3 inner(
            half_size.x - radius,
            half_size.y - radius,
            half_size.z - radius
        );

        auto axis_coordinates = [segments](
            float half_extent,
            float inner_extent
        )
        {
            std::vector<float> coordinates;
            coordinates.reserve(segments * 2 + 2);

            for (uint32_t i = 0; i <= segments; i++)
            {
                const float t = static_cast<float>(i) /
                    static_cast<float>(segments);
                coordinates.push_back(
                    -half_extent + t * (half_extent - inner_extent)
                );
            }

            for (uint32_t i = 0; i <= segments; i++)
            {
                const float t = static_cast<float>(i) /
                    static_cast<float>(segments);
                coordinates.push_back(
                    inner_extent + t * (half_extent - inner_extent)
                );
            }

            return coordinates;
        };

        auto append_face = [&](
            const Vector3& face_normal,
            const Vector3& axis_u,
            const Vector3& axis_v,
            float half_u,
            float inner_u,
            float half_v,
            float inner_v
        )
        {
            const std::vector<float> coordinates_u =
                axis_coordinates(half_u, inner_u);
            const std::vector<float> coordinates_v =
                axis_coordinates(half_v, inner_v);
            const uint32_t count_u =
                static_cast<uint32_t>(coordinates_u.size());
            const uint32_t count_v =
                static_cast<uint32_t>(coordinates_v.size());
            const uint32_t vertex_offset =
                static_cast<uint32_t>(vertices->size());

            const Vector3 face_point(
                face_normal.x * half_size.x,
                face_normal.y * half_size.y,
                face_normal.z * half_size.z
            );

            for (uint32_t u = 0; u < count_u; u++)
            {
                for (uint32_t v = 0; v < count_v; v++)
                {
                    const Vector3 point =
                        face_point +
                        axis_u * coordinates_u[u] +
                        axis_v * coordinates_v[v];
                    const Vector3 closest(
                        std::clamp(point.x, -inner.x, inner.x),
                        std::clamp(point.y, -inner.y, inner.y),
                        std::clamp(point.z, -inner.z, inner.z)
                    );
                    const Vector3 normal = (point - closest).Normalized();
                    const Vector3 position = closest + normal * radius;
                    const Vector3 tangent = (
                        axis_u -
                        normal * Vector3::Dot(axis_u, normal)
                    ).Normalized();
                    const Vector2 uv(
                        static_cast<float>(u) /
                            static_cast<float>(count_u - 1),
                        1.0f - static_cast<float>(v) /
                            static_cast<float>(count_v - 1)
                    );

                    vertices->emplace_back(
                        position,
                        uv,
                        normal,
                        tangent
                    );
                }
            }

            for (uint32_t u = 0; u < count_u - 1; u++)
            {
                for (uint32_t v = 0; v < count_v - 1; v++)
                {
                    const uint32_t a =
                        vertex_offset + u * count_v + v;
                    const uint32_t b = a + 1;
                    const uint32_t c = a + count_v;
                    const uint32_t d = c + 1;

                    indices->push_back(a);
                    indices->push_back(b);
                    indices->push_back(c);
                    indices->push_back(c);
                    indices->push_back(b);
                    indices->push_back(d);
                }
            }
        };

        append_face(
            Vector3(1, 0, 0),
            Vector3(0, 0, 1),
            Vector3(0, 1, 0),
            half_size.z,
            inner.z,
            half_size.y,
            inner.y
        );
        append_face(
            Vector3(-1, 0, 0),
            Vector3(0, 0, -1),
            Vector3(0, 1, 0),
            half_size.z,
            inner.z,
            half_size.y,
            inner.y
        );
        append_face(
            Vector3(0, 1, 0),
            Vector3(1, 0, 0),
            Vector3(0, 0, 1),
            half_size.x,
            inner.x,
            half_size.z,
            inner.z
        );
        append_face(
            Vector3(0, -1, 0),
            Vector3(1, 0, 0),
            Vector3(0, 0, -1),
            half_size.x,
            inner.x,
            half_size.z,
            inner.z
        );
        append_face(
            Vector3(0, 0, 1),
            Vector3(-1, 0, 0),
            Vector3(0, 1, 0),
            half_size.x,
            inner.x,
            half_size.y,
            inner.y
        );
        append_face(
            Vector3(0, 0, -1),
            Vector3(1, 0, 0),
            Vector3(0, 1, 0),
            half_size.x,
            inner.x,
            half_size.y,
            inner.y
        );
    
    }

    void generate_beveled_box(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        const math::Vector3& size,
        float bevel
    )
    {

        generate_rounded_box(
            vertices,
            indices,
            size,
            bevel,
            1
        );
    
    }

    void generate_wedge(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        const math::Vector3& size
    )
    {

        using namespace math;

        const Vector3 half_size = size * 0.5f;
        const Vector3 points[] =
        {
            Vector3(-half_size.x, -half_size.y, -half_size.z),
            Vector3(half_size.x, -half_size.y, -half_size.z),
            Vector3(-half_size.x, -half_size.y, half_size.z),
            Vector3(half_size.x, -half_size.y, half_size.z),
            Vector3(-half_size.x, half_size.y, half_size.z),
            Vector3(half_size.x, half_size.y, half_size.z)
        };

        auto append_face = [&](
            std::initializer_list<uint32_t> face
        )
        {
            const uint32_t offset =
                static_cast<uint32_t>(vertices->size());
            const std::vector<uint32_t> face_indices(face);
            const Vector3 edge_a =
                points[face_indices[1]] - points[face_indices[0]];
            const Vector3 edge_b =
                points[face_indices[2]] - points[face_indices[0]];
            const Vector3 normal =
                Vector3::Cross(edge_a, edge_b).Normalized();
            const Vector3 tangent = edge_a.Normalized();

            for (uint32_t i = 0; i < face_indices.size(); i++)
            {
                const Vector2 uv(
                    i == 1 || i == 2 ? 1.0f : 0.0f,
                    i >= 2 ? 0.0f : 1.0f
                );
                vertices->emplace_back(
                    points[face_indices[i]],
                    uv,
                    normal,
                    tangent
                );
            }

            for (uint32_t i = 1; i + 1 < face_indices.size(); i++)
            {
                indices->push_back(offset);
                indices->push_back(offset + i);
                indices->push_back(offset + i + 1);
            }
        };

        append_face({ 0, 1, 3, 2 });
        append_face({ 2, 3, 5, 4 });
        append_face({ 0, 4, 5, 1 });
        append_face({ 0, 2, 4 });
        append_face({ 1, 5, 3 });
    
    }

    void generate_extruded_profile(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        const std::vector<math::Vector2>& profile,
        float depth
    )
    {

        using namespace math;

        const uint32_t point_count =
            static_cast<uint32_t>(profile.size());
        const float half_depth = depth * 0.5f;
        std::vector<uint32_t> remaining(point_count);
        std::iota(
            remaining.begin(),
            remaining.end(),
            0
        );
        std::vector<uint32_t> cap_triangles;
        cap_triangles.reserve((point_count - 2) * 3);
        const auto cross_2d = [](
            const Vector2& a,
            const Vector2& b,
            const Vector2& c
        )
        {
            return
                (b.x - a.x) * (c.y - a.y) -
                (b.y - a.y) * (c.x - a.x);
        };
        const auto point_in_triangle = [&](
            const Vector2& point,
            const Vector2& a,
            const Vector2& b,
            const Vector2& c
        )
        {
            return
                cross_2d(a, b, point) >= -0.000001f &&
                cross_2d(b, c, point) >= -0.000001f &&
                cross_2d(c, a, point) >= -0.000001f;
        };
        size_t guard = point_count * point_count;
        while (remaining.size() > 3 && guard-- > 0)
        {
            bool clipped = false;
            for (size_t i = 0; i < remaining.size(); i++)
            {
                const size_t previous_index =
                    (i + remaining.size() - 1) %
                    remaining.size();
                const size_t next_index =
                    (i + 1) % remaining.size();
                const uint32_t previous =
                    remaining[previous_index];
                const uint32_t current = remaining[i];
                const uint32_t next = remaining[next_index];
                const float turn = cross_2d(
                    profile[previous],
                    profile[current],
                    profile[next]
                );
                if (std::abs(turn) <= 0.000001f)
                {
                    remaining.erase(remaining.begin() + i);
                    clipped = true;
                    break;
                }
                if (turn < 0.0f)
                {
                    continue;
                }

                bool contains_point = false;
                for (const uint32_t candidate : remaining)
                {
                    if (
                        candidate == previous ||
                        candidate == current ||
                        candidate == next
                    )
                    {
                        continue;
                    }
                    if (
                        point_in_triangle(
                            profile[candidate],
                            profile[previous],
                            profile[current],
                            profile[next]
                        )
                    )
                    {
                        contains_point = true;
                        break;
                    }
                }
                if (contains_point)
                {
                    continue;
                }

                cap_triangles.push_back(previous);
                cap_triangles.push_back(current);
                cap_triangles.push_back(next);
                remaining.erase(remaining.begin() + i);
                clipped = true;
                break;
            }
            if (!clipped)
            {
                break;
            }
        }
        if (remaining.size() == 3)
        {
            cap_triangles.push_back(remaining[0]);
            cap_triangles.push_back(remaining[1]);
            cap_triangles.push_back(remaining[2]);
        }

        for (uint32_t side = 0; side < 2; side++)
        {
            const float z = side == 0 ? -half_depth : half_depth;
            const Vector3 normal =
                side == 0 ? Vector3(0, 0, -1) : Vector3(0, 0, 1);
            const uint32_t offset =
                static_cast<uint32_t>(vertices->size());

            for (const Vector2& point : profile)
            {
                vertices->emplace_back(
                    Vector3(point.x, point.y, z),
                    point,
                    normal,
                    Vector3(1, 0, 0)
                );
            }

            for (
                size_t i = 0;
                i + 2 < cap_triangles.size();
                i += 3
            )
            {
                if (side == 0)
                {
                    indices->push_back(
                        offset + cap_triangles[i]
                    );
                    indices->push_back(
                        offset + cap_triangles[i + 2]
                    );
                    indices->push_back(
                        offset + cap_triangles[i + 1]
                    );
                }
                else
                {
                    indices->push_back(
                        offset + cap_triangles[i]
                    );
                    indices->push_back(
                        offset + cap_triangles[i + 1]
                    );
                    indices->push_back(
                        offset + cap_triangles[i + 2]
                    );
                }
            }
        }

        for (uint32_t i = 0; i < point_count; i++)
        {
            const uint32_t next = (i + 1) % point_count;
            const Vector2 edge = profile[next] - profile[i];
            const Vector3 normal =
                Vector3(edge.y, -edge.x, 0).Normalized();
            const Vector3 tangent =
                Vector3(edge.x, edge.y, 0).Normalized();
            const uint32_t offset =
                static_cast<uint32_t>(vertices->size());

            vertices->emplace_back(
                Vector3(profile[i].x, profile[i].y, -half_depth),
                Vector2(0, 1),
                normal,
                tangent
            );
            vertices->emplace_back(
                Vector3(profile[i].x, profile[i].y, half_depth),
                Vector2(1, 1),
                normal,
                tangent
            );
            vertices->emplace_back(
                Vector3(profile[next].x, profile[next].y, -half_depth),
                Vector2(0, 0),
                normal,
                tangent
            );
            vertices->emplace_back(
                Vector3(profile[next].x, profile[next].y, half_depth),
                Vector2(1, 0),
                normal,
                tangent
            );

            indices->push_back(offset);
            indices->push_back(offset + 2);
            indices->push_back(offset + 1);
            indices->push_back(offset + 2);
            indices->push_back(offset + 3);
            indices->push_back(offset + 1);
        }
    
    }

    void generate_revolved_profile(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        const std::vector<math::Vector2>& profile,
        uint32_t segments,
        float start_radians,
        float sweep_radians
    )
    {

        using namespace math;

        const uint32_t point_count =
            static_cast<uint32_t>(profile.size());
        const uint32_t ring_count = segments + 1;

        for (uint32_t segment = 0; segment < ring_count; segment++)
        {
            const float u = static_cast<float>(segment) /
                static_cast<float>(segments);
            const float angle = start_radians + u * sweep_radians;
            const float cosine = std::cos(angle);
            const float sine = std::sin(angle);
            const Vector3 tangent(-sine, 0, cosine);

            for (uint32_t i = 0; i < point_count; i++)
            {
                const Vector2 previous =
                    profile[i == 0 ? i : i - 1];
                const Vector2 next =
                    profile[i + 1 < point_count ? i + 1 : i];
                const Vector2 profile_tangent =
                    (next - previous).Normalized();
                const Vector3 normal = Vector3(
                    profile_tangent.y * cosine,
                    -profile_tangent.x,
                    profile_tangent.y * sine
                ).Normalized();
                const float v = static_cast<float>(i) /
                    static_cast<float>(point_count - 1);

                vertices->emplace_back(
                    Vector3(
                        profile[i].x * cosine,
                        profile[i].y,
                        profile[i].x * sine
                    ),
                    Vector2(u, 1.0f - v),
                    normal,
                    tangent
                );
            }
        }

        for (uint32_t segment = 0; segment < segments; segment++)
        {
            for (uint32_t i = 0; i < point_count - 1; i++)
            {
                const uint32_t a =
                    segment * point_count + i;
                const uint32_t b = a + point_count;
                const uint32_t c = a + 1;
                const uint32_t d = b + 1;

                indices->push_back(a);
                indices->push_back(c);
                indices->push_back(b);
                indices->push_back(c);
                indices->push_back(d);
                indices->push_back(b);
            }
        }
    
    }

    void generate_torus(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        float major_radius,
        float minor_radius,
        uint32_t major_segments,
        uint32_t minor_segments
    )
    {

        using namespace math;

        for (uint32_t major = 0; major <= major_segments; major++)
        {
            const float u = static_cast<float>(major) /
                static_cast<float>(major_segments);
            const float major_angle = u * pi_2;
            const float major_cos = std::cos(major_angle);
            const float major_sin = std::sin(major_angle);
            const Vector3 tangent(
                -major_sin,
                0,
                major_cos
            );

            for (uint32_t minor = 0; minor <= minor_segments; minor++)
            {
                const float v = static_cast<float>(minor) /
                    static_cast<float>(minor_segments);
                const float minor_angle = v * pi_2;
                const float minor_cos = std::cos(minor_angle);
                const float minor_sin = std::sin(minor_angle);
                const float radial =
                    major_radius + minor_radius * minor_cos;
                const Vector3 normal(
                    major_cos * minor_cos,
                    minor_sin,
                    major_sin * minor_cos
                );

                vertices->emplace_back(
                    Vector3(
                        radial * major_cos,
                        minor_radius * minor_sin,
                        radial * major_sin
                    ),
                    Vector2(u, v),
                    normal,
                    tangent
                );
            }
        }

        const uint32_t ring_size = minor_segments + 1;
        for (uint32_t major = 0; major < major_segments; major++)
        {
            for (uint32_t minor = 0; minor < minor_segments; minor++)
            {
                const uint32_t a = major * ring_size + minor;
                const uint32_t b = a + ring_size;
                const uint32_t c = a + 1;
                const uint32_t d = b + 1;

                indices->push_back(a);
                indices->push_back(c);
                indices->push_back(b);
                indices->push_back(c);
                indices->push_back(d);
                indices->push_back(b);
            }
        }
    
    }

    void generate_capsule(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        float radius,
        float height,
        uint32_t segments
    )
    {

        using namespace math;

        const uint32_t slices = segments * 2;
        const uint32_t stacks = segments;
        const float cylinder_half =
            std::max(0.0f, height * 0.5f - radius);

        for (uint32_t stack = 0; stack <= stacks; stack++)
        {
            const float v = static_cast<float>(stack) /
                static_cast<float>(stacks);
            const float phi = v * pi;
            const float ring_radius = radius * std::sin(phi);
            const float sphere_y = radius * std::cos(phi);
            const float center_y =
                sphere_y >= 0.0f ? cylinder_half : -cylinder_half;

            for (uint32_t slice = 0; slice <= slices; slice++)
            {
                const float u = static_cast<float>(slice) /
                    static_cast<float>(slices);
                const float theta = u * pi_2;
                const float cosine = std::cos(theta);
                const float sine = std::sin(theta);
                const Vector3 normal(
                    std::sin(phi) * cosine,
                    std::cos(phi),
                    std::sin(phi) * sine
                );

                vertices->emplace_back(
                    Vector3(
                        ring_radius * cosine,
                        center_y + sphere_y,
                        ring_radius * sine
                    ),
                    Vector2(u, v),
                    normal,
                    Vector3(-sine, 0, cosine)
                );
            }
        }

        const uint32_t ring_size = slices + 1;
        for (uint32_t stack = 0; stack < stacks; stack++)
        {
            for (uint32_t slice = 0; slice < slices; slice++)
            {
                const uint32_t a = stack * ring_size + slice;
                const uint32_t b = a + ring_size;
                const uint32_t c = a + 1;
                const uint32_t d = b + 1;

                indices->push_back(a);
                indices->push_back(c);
                indices->push_back(b);
                indices->push_back(c);
                indices->push_back(d);
                indices->push_back(b);
            }
        }
    
    }

    void generate_rounded_cylinder(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        float radius,
        float height,
        float bevel,
        uint32_t radial_segments,
        uint32_t bevel_segments
    )
    {

        using namespace math;

        const float half_height = height * 0.5f;
        const float side_radius = radius - bevel;
        std::vector<Vector2> profile;
        profile.emplace_back(0.0f, -half_height);
        profile.emplace_back(side_radius, -half_height);

        for (uint32_t i = 1; i <= bevel_segments; i++)
        {
            const float t = static_cast<float>(i) /
                static_cast<float>(bevel_segments);
            const float angle = -pi * 0.5f + t * pi * 0.5f;
            profile.emplace_back(
                side_radius + std::cos(angle) * bevel,
                -half_height + bevel + std::sin(angle) * bevel
            );
        }

        profile.emplace_back(radius, half_height - bevel);
        for (uint32_t i = 1; i <= bevel_segments; i++)
        {
            const float t = static_cast<float>(i) /
                static_cast<float>(bevel_segments);
            const float angle = t * pi * 0.5f;
            profile.emplace_back(
                side_radius + std::cos(angle) * bevel,
                half_height - bevel + std::sin(angle) * bevel
            );
        }
        profile.emplace_back(0.0f, half_height);

        generate_revolved_profile(
            vertices,
            indices,
            profile,
            radial_segments
        );
    
    }

    void generate_loft(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        const std::vector<math::Vector3>& path,
        const std::vector<std::vector<math::Vector2>>& profiles,
        const std::vector<float>& twists)
    {

        using namespace math;

        const uint32_t path_count =
            static_cast<uint32_t>(path.size());
        const uint32_t profile_count =
            static_cast<uint32_t>(profiles.front().size());
        Vector3 transported_axis_x = Vector3::Zero;

        for (uint32_t i = 0; i < path_count; i++)
        {
            const std::vector<Vector2>& profile = profiles[i];
            const Vector3 previous =
                path[i == 0 ? i : i - 1];
            const Vector3 next =
                path[i + 1 < path_count ? i + 1 : i];
            const Vector3 path_tangent =
                (next - previous).Normalized();
            const Vector3 reference =
                std::abs(Vector3::Dot(path_tangent, Vector3::Up)) >
                0.95f
                ? Vector3::Right
                : Vector3::Up;
            Vector3 axis_x =
                Vector3::Cross(reference, path_tangent).Normalized();
            if (i > 0)
            {
                const Vector3 projected_axis =
                    transported_axis_x -
                    path_tangent * Vector3::Dot(
                        transported_axis_x,
                        path_tangent
                    );
                if (
                    projected_axis.LengthSquared() >
                    0.0000001f
                )
                {
                    axis_x = projected_axis.Normalized();
                }
            }
            const Vector3 axis_y =
                Vector3::Cross(path_tangent, axis_x).Normalized();
            transported_axis_x = axis_x;
            const float twist =
                twists.empty() ? 0.0f : twists[i];
            const float twist_cos = std::cos(twist);
            const float twist_sin = std::sin(twist);
            const float u = static_cast<float>(i) /
                static_cast<float>(path_count - 1);

            for (uint32_t j = 0; j < profile_count; j++)
            {
                const Vector2 rotated_point(
                    profile[j].x * twist_cos -
                        profile[j].y * twist_sin,
                    profile[j].x * twist_sin +
                        profile[j].y * twist_cos
                );

                vertices->emplace_back(
                    path[i] +
                    axis_x * rotated_point.x +
                    axis_y * rotated_point.y,
                    Vector2(
                        u,
                        static_cast<float>(j) /
                            static_cast<float>(profile_count)
                    ),
                    Vector3::Up,
                    path_tangent
                );
            }
        }

        for (uint32_t i = 0; i < path_count; i++)
        {
            const uint32_t previous_i = i == 0 ? i : i - 1;
            const uint32_t next_i =
                i + 1 < path_count ? i + 1 : i;
            for (uint32_t j = 0; j < profile_count; j++)
            {
                const uint32_t previous_j =
                    j == 0 ? profile_count - 1 : j - 1;
                const uint32_t next_j =
                    (j + 1) % profile_count;
                const uint32_t vertex_index =
                    i * profile_count + j;
                const Vector3 circumferential =
                    (*vertices)[
                        i * profile_count + next_j
                    ].get_position() -
                    (*vertices)[
                        i * profile_count + previous_j
                    ].get_position();
                const Vector3 longitudinal =
                    (*vertices)[
                        next_i * profile_count + j
                    ].get_position() -
                    (*vertices)[
                        previous_i * profile_count + j
                    ].get_position();
                const Vector3 normal = Vector3::Cross(
                    circumferential,
                    longitudinal
                );
                const Vector3 tangent =
                    longitudinal.LengthSquared() > 0.0000001f
                    ? longitudinal.Normalized()
                    : (*vertices)[vertex_index].get_tangent();
                (*vertices)[vertex_index].set_normal(
                    normal.LengthSquared() > 0.0000001f
                    ? normal.Normalized()
                    : Vector3::Up
                );
                (*vertices)[vertex_index].set_tangent(
                    tangent
                );
            }
        }

        for (uint32_t i = 0; i < path_count - 1; i++)
        {
            for (uint32_t j = 0; j < profile_count; j++)
            {
                const uint32_t next_j = (j + 1) % profile_count;
                const uint32_t a = i * profile_count + j;
                const uint32_t b = (i + 1) * profile_count + j;
                const uint32_t c = i * profile_count + next_j;
                const uint32_t d =
                    (i + 1) * profile_count + next_j;

                indices->push_back(a);
                indices->push_back(c);
                indices->push_back(b);
                indices->push_back(c);
                indices->push_back(d);
                indices->push_back(b);
            }
        }
    
    }

    void generate_swept_profile(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        const std::vector<math::Vector3>& path,
        const std::vector<math::Vector2>& profile,
        const std::vector<float>& scales,
        const std::vector<float>& twists)
    {

        std::vector<std::vector<math::Vector2>> profiles;
        profiles.reserve(path.size());
        for (size_t i = 0; i < path.size(); i++)
        {
            const float scale = scales.empty() ? 1.0f : scales[i];
            std::vector<math::Vector2> scaled_profile;
            scaled_profile.reserve(profile.size());
            for (const math::Vector2& point : profile)
            {
                scaled_profile.push_back(point * scale);
            }
            profiles.push_back(std::move(scaled_profile));
        }
        generate_loft(
            vertices,
            indices,
            path,
            profiles,
            twists
        );
    
    }

    void generate_pipe(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        const std::vector<math::Vector3>& path,
        float radius,
        uint32_t sides,
        const std::vector<float>& scales,
        const std::vector<float>& twists)
    {

        using namespace math;

        std::vector<Vector2> profile;
        profile.reserve(sides);
        for (uint32_t i = 0; i < sides; i++)
        {
            const float angle =
                static_cast<float>(i) /
                static_cast<float>(sides) *
                pi_2;
            profile.emplace_back(
                std::cos(angle) * radius,
                std::sin(angle) * radius
            );
        }

        generate_swept_profile(
            vertices,
            indices,
            path,
            profile,
            scales,
            twists
        );
    
    }

    void generate_arch(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        float width,
        float height,
        float depth,
        float thickness,
        uint32_t segments
    )
    {

        using namespace math;

        const float outer_radius = width * 0.5f;
        const float inner_radius = outer_radius - thickness;
        const float spring_y = height - outer_radius;
        std::vector<Vector2> outer;
        std::vector<Vector2> inner;

        outer.emplace_back(-outer_radius, 0.0f);
        inner.emplace_back(-inner_radius, 0.0f);
        for (uint32_t i = 0; i <= segments; i++)
        {
            const float angle =
                pi - static_cast<float>(i) /
                static_cast<float>(segments) *
                pi;
            outer.emplace_back(
                std::cos(angle) * outer_radius,
                spring_y + std::sin(angle) * outer_radius
            );
            inner.emplace_back(
                std::cos(angle) * inner_radius,
                spring_y + std::sin(angle) * inner_radius
            );
        }
        outer.emplace_back(outer_radius, 0.0f);
        inner.emplace_back(inner_radius, 0.0f);

        auto append_quad = [&](
            const Vector3& a,
            const Vector3& b,
            const Vector3& c,
            const Vector3& d
        )
        {
            const uint32_t offset =
                static_cast<uint32_t>(vertices->size());
            const Vector3 normal =
                Vector3::Cross(b - a, c - a).Normalized();
            const Vector3 tangent = (b - a).Normalized();
            vertices->emplace_back(
                a,
                Vector2(0, 1),
                normal,
                tangent
            );
            vertices->emplace_back(
                b,
                Vector2(1, 1),
                normal,
                tangent
            );
            vertices->emplace_back(
                c,
                Vector2(0, 0),
                normal,
                tangent
            );
            vertices->emplace_back(
                d,
                Vector2(1, 0),
                normal,
                tangent
            );
            indices->push_back(offset);
            indices->push_back(offset + 1);
            indices->push_back(offset + 2);
            indices->push_back(offset + 2);
            indices->push_back(offset + 1);
            indices->push_back(offset + 3);
        };

        const float front = -depth * 0.5f;
        const float back = depth * 0.5f;
        for (uint32_t i = 0; i + 1 < outer.size(); i++)
        {
            const Vector3 outer_front_a(
                outer[i].x,
                outer[i].y,
                front
            );
            const Vector3 outer_front_b(
                outer[i + 1].x,
                outer[i + 1].y,
                front
            );
            const Vector3 inner_front_a(
                inner[i].x,
                inner[i].y,
                front
            );
            const Vector3 inner_front_b(
                inner[i + 1].x,
                inner[i + 1].y,
                front
            );
            const Vector3 outer_back_a(
                outer[i].x,
                outer[i].y,
                back
            );
            const Vector3 outer_back_b(
                outer[i + 1].x,
                outer[i + 1].y,
                back
            );
            const Vector3 inner_back_a(
                inner[i].x,
                inner[i].y,
                back
            );
            const Vector3 inner_back_b(
                inner[i + 1].x,
                inner[i + 1].y,
                back
            );

            append_quad(
                outer_front_b,
                inner_front_b,
                outer_front_a,
                inner_front_a
            );
            append_quad(
                outer_back_a,
                inner_back_a,
                outer_back_b,
                inner_back_b
            );
            append_quad(
                outer_front_b,
                outer_front_a,
                outer_back_b,
                outer_back_a
            );
            append_quad(
                inner_front_a,
                inner_front_b,
                inner_back_a,
                inner_back_b
            );
        }

        append_quad(
            Vector3(outer.front().x, outer.front().y, front),
            Vector3(inner.front().x, inner.front().y, front),
            Vector3(outer.front().x, outer.front().y, back),
            Vector3(inner.front().x, inner.front().y, back)
        );
        append_quad(
            Vector3(inner.back().x, inner.back().y, front),
            Vector3(outer.back().x, outer.back().y, front),
            Vector3(inner.back().x, inner.back().y, back),
            Vector3(outer.back().x, outer.back().y, back)
        );
    
    }

    void generate_inset_panel(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        const math::Vector3& size,
        float border,
        float inset,
        float bevel
    )
    {

        using namespace math;

        generate_beveled_box(
            vertices,
            indices,
            size,
            bevel
        );

        auto append_rail = [&](
            const Vector3& rail_size,
            const Vector3& offset
        )
        {
            std::vector<RHI_Vertex_PosTexNorTan> rail_vertices;
            std::vector<uint32_t> rail_indices;
            generate_beveled_box(
                &rail_vertices,
                &rail_indices,
                rail_size,
                std::min(
                    bevel,
                    std::min({
                        rail_size.x,
                        rail_size.y,
                        rail_size.z
                    }) * 0.24f
                )
            );
            const uint32_t vertex_offset =
                static_cast<uint32_t>(vertices->size());
            for (RHI_Vertex_PosTexNorTan& vertex : rail_vertices)
            {
                vertex.pos[0] += offset.x;
                vertex.pos[1] += offset.y;
                vertex.pos[2] += offset.z;
                vertices->push_back(vertex);
            }
            for (uint32_t index : rail_indices)
            {
                indices->push_back(vertex_offset + index);
            }
        };

        const float rail_depth = inset;
        const float front =
            size.z * 0.5f + rail_depth * 0.5f;
        append_rail(
            Vector3(size.x, border, rail_depth),
            Vector3(
                0,
                size.y * 0.5f - border * 0.5f,
                front
            )
        );
        append_rail(
            Vector3(size.x, border, rail_depth),
            Vector3(
                0,
                -size.y * 0.5f + border * 0.5f,
                front
            )
        );
        append_rail(
            Vector3(border, size.y - border * 2, rail_depth),
            Vector3(
                -size.x * 0.5f + border * 0.5f,
                0,
                front
            )
        );
        append_rail(
            Vector3(border, size.y - border * 2, rail_depth),
            Vector3(
                size.x * 0.5f - border * 0.5f,
                0,
                front
            )
        );
    
    }

    void generate_tapered_extrusion(
        std::vector<RHI_Vertex_PosTexNorTan>* vertices,
        std::vector<uint32_t>* indices,
        const std::vector<math::Vector2>& profile,
        float depth,
        float scale_start,
        float scale_end
    )
    {

        using namespace math;

        const uint32_t point_count =
            static_cast<uint32_t>(profile.size());
        const float half_depth = depth * 0.5f;

        for (uint32_t side = 0; side < 2; side++)
        {
            const float scale =
                side == 0 ? scale_start : scale_end;
            const float z = side == 0 ? -half_depth : half_depth;
            const Vector3 normal =
                side == 0 ? Vector3(0, 0, -1) : Vector3(0, 0, 1);
            const uint32_t offset =
                static_cast<uint32_t>(vertices->size());
            for (const Vector2& point : profile)
            {
                vertices->emplace_back(
                    Vector3(point.x * scale, point.y * scale, z),
                    point,
                    normal,
                    Vector3(1, 0, 0)
                );
            }
            for (uint32_t i = 1; i + 1 < point_count; i++)
            {
                indices->push_back(offset);
                if (side == 0)
                {
                    indices->push_back(offset + i + 1);
                    indices->push_back(offset + i);
                }
                else
                {
                    indices->push_back(offset + i);
                    indices->push_back(offset + i + 1);
                }
            }
        }

        for (uint32_t i = 0; i < point_count; i++)
        {
            const uint32_t next = (i + 1) % point_count;
            const Vector3 a(
                profile[i].x * scale_start,
                profile[i].y * scale_start,
                -half_depth
            );
            const Vector3 b(
                profile[next].x * scale_start,
                profile[next].y * scale_start,
                -half_depth
            );
            const Vector3 c(
                profile[i].x * scale_end,
                profile[i].y * scale_end,
                half_depth
            );
            const Vector3 d(
                profile[next].x * scale_end,
                profile[next].y * scale_end,
                half_depth
            );
            const Vector3 normal =
                Vector3::Cross(b - a, c - a).Normalized();
            const uint32_t offset =
                static_cast<uint32_t>(vertices->size());
            vertices->emplace_back(
                a,
                Vector2(0, 1),
                normal,
                (b - a).Normalized()
            );
            vertices->emplace_back(
                c,
                Vector2(1, 1),
                normal,
                (d - c).Normalized()
            );
            vertices->emplace_back(
                b,
                Vector2(0, 0),
                normal,
                (b - a).Normalized()
            );
            vertices->emplace_back(
                d,
                Vector2(1, 0),
                normal,
                (d - c).Normalized()
            );
            indices->push_back(offset);
            indices->push_back(offset + 2);
            indices->push_back(offset + 1);
            indices->push_back(offset + 2);
            indices->push_back(offset + 3);
            indices->push_back(offset + 1);
        }
    
    }

    void generate_pebble(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices, const uint32_t subdivisions, const uint32_t seed)
    {

        using namespace math;

        // an icosahedron is the most even way to put twelve points on a sphere, so the displacement
        // below never has a pole to pinch and every facet ends up about the same size
        const float t = 0.5f * (1.0f + sqrtf(5.0f));
        std::vector<Vector3> points =
        {
            Vector3(-1.0f,  t,     0.0f), Vector3( 1.0f,  t,     0.0f),
            Vector3(-1.0f, -t,     0.0f), Vector3( 1.0f, -t,     0.0f),
            Vector3( 0.0f, -1.0f,  t),    Vector3( 0.0f,  1.0f,  t),
            Vector3( 0.0f, -1.0f, -t),    Vector3( 0.0f,  1.0f, -t),
            Vector3( t,     0.0f, -1.0f), Vector3( t,     0.0f,  1.0f),
            Vector3(-t,     0.0f, -1.0f), Vector3(-t,     0.0f,  1.0f)
        };
        for (Vector3& point : points)
        {
            point.Normalize();
        }

        std::vector<uint32_t> faces =
        {
            0, 11, 5,  0, 5,  1,  0, 1, 7,  0, 7,  10, 0,  10, 11,
            1, 5,  9,  5, 11, 4,  11, 10, 2, 10, 7, 6,  7,  1,  8,
            3, 9,  4,  3, 4,  2,  3, 2, 6,  3, 6,  8,  3,  8,  9,
            4, 9,  5,  2, 4,  11, 6, 2, 10, 8, 6,  7,  9,  8,  1
        };

        // the radius is a function of the direction alone, so two faces that share an edge derive the
        // same corner and the surface never cracks, which is what lets the subdivision skip a weld pass
        auto surface_point = [seed](const Vector3& direction)
        {
            const float phase = static_cast<float>(seed) * 0.618f;
            float radius      = 1.0f;
            radius += 0.20f * sinf(3.1f * direction.x + phase) * cosf(2.7f * direction.y + phase * 1.7f);
            radius += 0.14f * sinf(4.3f * direction.z + phase * 2.3f);
            radius += 0.09f * cosf(6.7f * direction.x + 5.1f * direction.z + phase * 3.1f);

            Vector3 point = direction * (0.5f * radius);
            // a chip that has come to rest is wider than it is tall, and it sits low enough in the
            // ground that it reads as embedded rather than dropped on top
            point.y = point.y * 0.62f + 0.12f;

            return point;
        };

        for (uint32_t step = 0; step < subdivisions; step++)
        {
            std::vector<uint32_t> split;
            split.reserve(faces.size() * 4);

            const uint32_t face_count = static_cast<uint32_t>(faces.size() / 3);
            for (uint32_t face = 0; face < face_count; face++)
            {
                const uint32_t i0 = faces[face * 3 + 0];
                const uint32_t i1 = faces[face * 3 + 1];
                const uint32_t i2 = faces[face * 3 + 2];

                const uint32_t m0 = static_cast<uint32_t>(points.size());
                points.push_back((points[i0] + points[i1]).Normalized());
                const uint32_t m1 = static_cast<uint32_t>(points.size());
                points.push_back((points[i1] + points[i2]).Normalized());
                const uint32_t m2 = static_cast<uint32_t>(points.size());
                points.push_back((points[i2] + points[i0]).Normalized());

                const uint32_t children[4][3] =
                {
                    { i0, m0, m2 },
                    { m0, i1, m1 },
                    { m2, m1, i2 },
                    { m0, m1, m2 }
                };
                for (const uint32_t* child : children)
                {
                    split.push_back(child[0]);
                    split.push_back(child[1]);
                    split.push_back(child[2]);
                }
            }

            faces = split;
        }

        // flat shaded, one vertex triple per facet, a shared normal would round the chip off and it
        // would read as a ball of mud instead of stone
        const uint32_t face_count = static_cast<uint32_t>(faces.size() / 3);
        vertices->reserve(face_count * 3);
        indices->reserve(face_count * 3);

        for (uint32_t face = 0; face < face_count; face++)
        {
            const Vector3 a = surface_point(points[faces[face * 3 + 0]]);
            const Vector3 b = surface_point(points[faces[face * 3 + 1]]);
            const Vector3 c = surface_point(points[faces[face * 3 + 2]]);

            Vector3 normal = Vector3::Cross(b - a, c - a).Normalized();

            // the chip is convex around its own centre, so the centroid direction says which way is
            // out and the normal is right whatever the winding of the source list turned out to be
            const Vector3 centroid = (a + b + c) / 3.0f;
            if (Vector3::Dot(normal, centroid) < 0.0f)
            {
                normal = Vector3(-normal.x, -normal.y, -normal.z);
            }

            Vector3 tangent = Vector3::Cross(Vector3(0.0f, 1.0f, 0.0f), normal);
            if (tangent.Length() < 0.001f)
            {
                tangent = Vector3(1.0f, 0.0f, 0.0f);
            }
            tangent.Normalize();

            // planar uv from above, a stone texture has no seam to respect so this is enough
            const uint32_t offset = static_cast<uint32_t>(vertices->size());
            vertices->emplace_back(a, Vector2(a.x + 0.5f, a.z + 0.5f), normal, tangent);
            vertices->emplace_back(b, Vector2(b.x + 0.5f, b.z + 0.5f), normal, tangent);
            vertices->emplace_back(c, Vector2(c.x + 0.5f, c.z + 0.5f), normal, tangent);

            indices->push_back(offset);
            indices->push_back(offset + 1);
            indices->push_back(offset + 2);
        }

    }

    void generate_foliage_grass_blade(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices, const uint32_t segment_count)
    {

        using namespace math;

        // constants
        const float grass_width    = 0.024f;
        const float grass_height   = 0.36f;
        const float thinning_start = 0.22f;
        const float thinning_power = 1.08f;

        // clear output vectors
        vertices->clear();
        indices->clear();

        // helper to compute width factor
        auto compute_width_factor = [=](float t) -> float
        {
            return (t <= thinning_start) ? 1.0f : std::pow(1.0f - ((t - thinning_start) / (1.0f - thinning_start)), thinning_power);
        };

        // helper to push vertex
        auto push_vertex = [&](const Vector3& pos, const Vector2& tex)
        {
            RHI_Vertex_PosTexNorTan v{};
            v.pos[0] = pos.x; v.pos[1] = pos.y; v.pos[2] = pos.z;
            v.set_uv(tex);
            vertices->push_back(v);
        };

        // total verts per face
        uint32_t verts_per_strip = (segment_count + 1) * 2 - 1;
        uint32_t total_vertices  = verts_per_strip;
        vertices->reserve(total_vertices);

        // generate vertices for front face
        for (uint32_t i = 0; i <= segment_count; ++i)
        {
            float t            = float(i) / segment_count;
            float y            = t * grass_height;
            float width_factor = compute_width_factor(t);
            if (i < segment_count)
            {
                // left vertex
                push_vertex(Vector3(-grass_width * 0.5f * width_factor, y, 0.0f), Vector2(0.0f, t));
                // right vertex
                push_vertex(Vector3(grass_width * 0.5f * width_factor, y, 0.0f), Vector2(1.0f, t));
            }
            else
            {
                // top vertex (single vertex at tip)
                push_vertex(Vector3(0.0f, y, 0.0f), Vector2(0.5f, t));
            }
        }

        // bend organically downward along a quadratic cantilever curve (graceful tip droop, firm root)
        const float bend_amount = 0.20f;
        for (RHI_Vertex_PosTexNorTan& v : *vertices)
        {
            float uv_misc_z     = v.get_uv().y;
            float gravity_angle = bend_amount * uv_misc_z * uv_misc_z;
            float c             = std::cos(gravity_angle);
            float s             = std::sin(gravity_angle);
            float y             = v.pos[1];
            float z             = v.pos[2];
            v.pos[1]            = c * y - s * z;
            v.pos[2]            = s * y + c * z;
        }

        // build indices for front face
        uint32_t verts_per_face = verts_per_strip;
        uint32_t offset         = 0;
        bool invert_winding     = false;
        for (uint32_t i = 0; i < segment_count; ++i)
        {
            if (i < segment_count - 1)
            {
                if (!invert_winding)
                {
                    indices->push_back(offset + i * 2);
                    indices->push_back(offset + i * 2 + 1);
                    indices->push_back(offset + i * 2 + 2);
                    indices->push_back(offset + i * 2 + 2);
                    indices->push_back(offset + i * 2 + 1);
                    indices->push_back(offset + i * 2 + 3);
                }
                else
                {
                    indices->push_back(offset + i * 2 + 2);
                    indices->push_back(offset + i * 2 + 1);
                    indices->push_back(offset + i * 2);
                    indices->push_back(offset + i * 2 + 3);
                    indices->push_back(offset + i * 2 + 1);
                    indices->push_back(offset + i * 2 + 2);
                }
            }
            else
            {
                // last triangle at tip
                if (!invert_winding)
                {
                    indices->push_back(offset + i * 2);
                    indices->push_back(offset + i * 2 + 1);
                    indices->push_back(offset + i * 2 + 2);
                }
                else
                {
                    indices->push_back(offset + i * 2 + 2);
                    indices->push_back(offset + i * 2 + 1);
                    indices->push_back(offset + i * 2);
                }
            }
        }

        // compute normals and tangents in float buffers, then pack at the end
        std::vector<Vector3> tmp_normals(vertices->size(), Vector3::Zero);
        std::vector<Vector3> tmp_tangents(vertices->size(), Vector3::Zero);
        for (size_t i = 0; i < indices->size(); i += 3)
        {
            uint32_t i0 = (*indices)[i];
            uint32_t i1 = (*indices)[i + 1];
            uint32_t i2 = (*indices)[i + 2];
            Vector3 p0((*vertices)[i0].pos[0], (*vertices)[i0].pos[1], (*vertices)[i0].pos[2]);
            Vector3 p1((*vertices)[i1].pos[0], (*vertices)[i1].pos[1], (*vertices)[i1].pos[2]);
            Vector3 p2((*vertices)[i2].pos[0], (*vertices)[i2].pos[1], (*vertices)[i2].pos[2]);
            Vector3 edge1 = p1 - p0;
            Vector3 edge2 = p2 - p0;
            Vector3 face_normal = Vector3::Normalize(Vector3::Cross(edge1, edge2));

            tmp_normals[i0] += face_normal;
            tmp_normals[i1] += face_normal;
            tmp_normals[i2] += face_normal;

            // approximate tangent as direction along width (x axis), assuming grass blade vertical along y
            Vector3 tangent = Vector3::Normalize(Vector3(edge1.x, 0.0f, edge1.z));
            tmp_tangents[i0] += tangent;
            tmp_tangents[i1] += tangent;
            tmp_tangents[i2] += tangent;
        }

        for (size_t i = 0; i < vertices->size(); ++i)
        {
            (*vertices)[i].set_normal(Vector3::Normalize(tmp_normals[i]));
            (*vertices)[i].set_tangent(Vector3::Normalize(tmp_tangents[i]));
        }
    
    }

    void generate_foliage_flower(std::vector<RHI_Vertex_PosTexNorTan>* vertices, std::vector<uint32_t>* indices, const uint32_t stem_segment_count, const uint32_t petal_count, const uint32_t petal_segment_count)
    {
        using namespace math;

        // Botanical wildflower encoded via uv.y:
        //   [0, 1) -> slender curved stem, stem leaves & calyx cup
        //   [1, 2) -> rounded cupped overlapping petals (uv.x across width, uv.y - 1 base-to-tip)
        //   [2, 3) -> domed stamen/pollen center disc (uv.y - 2 center-to-rim)
        const uint32_t stem_segs         = std::max(stem_segment_count, 3u);
        const uint32_t stem_sides        = 5;
        const float stem_radius_base     = 0.007f;
        const float stem_radius_top      = 0.004f;
        const float stem_height          = 0.38f;
        const float stem_lean_x          = 0.028f;
        const float stem_lean_z          = 0.012f;

        const uint32_t petals            = std::clamp(petal_count, 5u, 8u);
        const uint32_t petal_segs        = std::max(petal_segment_count, 3u);
        const uint32_t petal_width_segs  = 2;
        const float petal_width          = 0.064f;
        const float petal_length         = 0.084f;
        const float disc_radius          = 0.025f;
        const float disc_height          = 0.014f;

        vertices->clear();
        indices->clear();

        auto push_vertex = [&](const Vector3& pos, const Vector2& tex)
        {
            RHI_Vertex_PosTexNorTan v{};
            v.pos[0] = pos.x; v.pos[1] = pos.y; v.pos[2] = pos.z;
            v.set_uv(tex);
            vertices->push_back(v);
        };

        auto stem_center = [&](const float t) -> Vector3
        {
            const float sway = t * t;
            return Vector3(stem_lean_x * sway, t * stem_height, stem_lean_z * std::sin(t * math::pi));
        };

        // 1. Slender organically curved stem
        const uint32_t stem_offset = static_cast<uint32_t>(vertices->size());
        for (uint32_t i = 0; i <= stem_segs; ++i)
        {
            const float t  = static_cast<float>(i) / static_cast<float>(stem_segs);
            const Vector3 c = stem_center(t);
            const float r  = stem_radius_base + (stem_radius_top - stem_radius_base) * t;
            for (uint32_t j = 0; j < stem_sides; ++j)
            {
                const float a = static_cast<float>(j) / static_cast<float>(stem_sides) * math::pi_2;
                push_vertex(Vector3(c.x + std::cos(a) * r, c.y, c.z + std::sin(a) * r), Vector2(static_cast<float>(j) / static_cast<float>(stem_sides), t * 0.85f));
            }
        }
        for (uint32_t i = 0; i < stem_segs; ++i)
        {
            for (uint32_t j = 0; j < stem_sides; ++j)
            {
                const uint32_t a = stem_offset + i * stem_sides + j;
                const uint32_t b = stem_offset + i * stem_sides + (j + 1) % stem_sides;
                const uint32_t c = a + stem_sides;
                const uint32_t d = b + stem_sides;
                indices->push_back(a); indices->push_back(c); indices->push_back(b);
                indices->push_back(b); indices->push_back(c); indices->push_back(d);
            }
        }

        // 2. Two graceful arched stem leaves sprouting off mid-lower stem
        for (uint32_t l = 0; l < 2; ++l)
        {
            const float st_t   = l == 0 ? 0.28f : 0.48f;
            const Vector3 base = stem_center(st_t);
            const float yaw    = l == 0 ? 0.55f : 3.55f;
            const float ca     = std::cos(yaw);
            const float sa     = std::sin(yaw);
            const float len    = l == 0 ? 0.165f : 0.135f;
            const float wid    = l == 0 ? 0.044f : 0.036f;
            const uint32_t l_off = static_cast<uint32_t>(vertices->size());
            const uint32_t l_segs = 3;
            for (uint32_t i = 0; i < l_segs; ++i)
            {
                const float t  = static_cast<float>(i) / static_cast<float>(l_segs);
                const float wf = std::pow(std::sin(t * math::pi), 0.75f);
                const float reach = t * len;
                const float rise  = (0.48f * t - 0.36f * t * t) * len;
                for (uint32_t j = 0; j < 2; ++j)
                {
                    const float side = (j == 0 ? -0.5f : 0.5f) * wid * wf;
                    const float lx   = ca * reach - sa * side;
                    const float lz   = sa * reach + ca * side;
                    push_vertex(Vector3(base.x + lx, base.y + rise, base.z + lz), Vector2(static_cast<float>(j), 0.2f + 0.65f * t));
                }
            }
            // tip vertex
            push_vertex(Vector3(base.x + ca * len, base.y + 0.12f * len, base.z + sa * len), Vector2(0.5f, 0.85f));
            for (uint32_t i = 0; i + 1 < l_segs; ++i)
            {
                const uint32_t a = l_off + i * 2;
                const uint32_t b = a + 1;
                const uint32_t c = a + 2;
                const uint32_t d = a + 3;
                indices->push_back(a); indices->push_back(c); indices->push_back(b);
                indices->push_back(b); indices->push_back(c); indices->push_back(d);
            }
            const uint32_t tip = l_off + l_segs * 2;
            const uint32_t last = l_off + (l_segs - 1) * 2;
            indices->push_back(last); indices->push_back(tip); indices->push_back(last + 1);
        }

        // 3. Flower head basis at stem tip (gently tilted toward the sun)
        const Vector3 head_center = stem_center(1.0f);
        const float head_tilt     = 0.18f;
        const float ht_c          = std::cos(head_tilt);
        const float ht_s          = std::sin(head_tilt);
        auto to_head = [&](const Vector3& local) -> Vector3
        {
            return Vector3(
                head_center.x + local.x * ht_c + local.y * ht_s,
                head_center.y - local.x * ht_s + local.y * ht_c,
                head_center.z + local.z
            );
        };

        // Small green calyx cup directly beneath the corolla
        {
            const uint32_t calyx_off = static_cast<uint32_t>(vertices->size());
            push_vertex(to_head(Vector3(0.0f, -0.022f, 0.0f)), Vector2(0.5f, 0.90f));
            for (uint32_t j = 0; j < stem_sides; ++j)
            {
                const float a = static_cast<float>(j) / static_cast<float>(stem_sides) * math::pi_2;
                push_vertex(to_head(Vector3(std::cos(a) * 0.042f, -0.004f, std::sin(a) * 0.042f)), Vector2(static_cast<float>(j) / static_cast<float>(stem_sides), 0.96f));
            }
            for (uint32_t j = 0; j < stem_sides; ++j)
            {
                const uint32_t a = calyx_off + 1 + j;
                const uint32_t b = calyx_off + 1 + (j + 1) % stem_sides;
                indices->push_back(calyx_off); indices->push_back(b); indices->push_back(a);
            }
        }

        // 4. Sculpted broad rounded overlapping petals (obovate poppy/daisy/cistus silhouette)
        const uint32_t row_size = petal_width_segs + 1;
        for (uint32_t p = 0; p < petals; ++p)
        {
            const float angle       = (static_cast<float>(p) + 0.15f * ((p % 2) ? 1.0f : -1.0f)) / static_cast<float>(petals) * math::pi_2;
            const float ca          = std::cos(angle);
            const float sa          = std::sin(angle);
            // Alternate inner/outer overlap slightly so neighbouring petals never z-fight
            const float tier        = (p % 2 == 0) ? 0.0f : 1.0f;
            const float tilt        = (24.0f + tier * 9.0f) * deg_to_rad;
            const float cos_t       = std::cos(tilt);
            const float sin_t       = std::sin(tilt);
            const float scale       = 0.95f + 0.09f * (1.0f - tier);
            const float y_lift      = tier * 0.005f;
            const float base_r      = disc_radius * 0.55f;
            const uint32_t p_offset = static_cast<uint32_t>(vertices->size());

            for (uint32_t i = 0; i <= petal_segs; ++i)
            {
                const float t = static_cast<float>(i) / static_cast<float>(petal_segs);
                // Broad obovate outline: narrow claw at base, wide rounded shoulder around t=0.65, softly rounded apex
                const float wf = (i == 0) ? 0.24f : (i == petal_segs ? 0.36f : std::pow(std::sin(std::clamp(t * 0.92f + 0.06f, 0.0f, 1.0f) * math::pi), 0.52f) * (0.68f + 0.52f * t));
                for (uint32_t j = 0; j <= petal_width_segs; ++j)
                {
                    const float fj   = static_cast<float>(j) / static_cast<float>(petal_width_segs);
                    const float nx   = 2.0f * (fj - 0.5f); // -1..1
                    const float px   = (fj - 0.5f) * petal_width * wf * scale;
                    const float pz   = base_r + t * petal_length * scale;
                    // Gentle upward cup across width + natural arching droop toward outer rim
                    float py         = 0.022f * nx * nx * (0.35f + 0.65f * t) + 0.036f * std::sin(t * math::pi) - 0.028f * t * t;
                    // Tilt upward around petal base
                    const float ty   = cos_t * py + sin_t * (pz - base_r);
                    const float tz   = base_r + (-sin_t * py + cos_t * (pz - base_r));
                    // Rotate around flower head axis
                    const Vector3 lp(ca * px - sa * tz, ty + y_lift, sa * px + ca * tz);
                    push_vertex(to_head(lp), Vector2(fj, 1.0f + std::clamp(t, 0.0f, 0.99f)));
                }
            }
            for (uint32_t i = 0; i < petal_segs; ++i)
            {
                for (uint32_t j = 0; j < petal_width_segs; ++j)
                {
                    const uint32_t a = p_offset + i * row_size + j;
                    const uint32_t b = a + 1;
                    const uint32_t c = a + row_size;
                    const uint32_t d = c + 1;
                    indices->push_back(a); indices->push_back(c); indices->push_back(b);
                    indices->push_back(b); indices->push_back(c); indices->push_back(d);
                }
            }
        }

        // 5. Domed pollen / stamen center disc
        {
            const uint32_t disc_sides = 6;
            const uint32_t disc_off   = static_cast<uint32_t>(vertices->size());
            push_vertex(to_head(Vector3(0.0f, disc_height, 0.0f)), Vector2(0.5f, 2.05f));
            for (uint32_t j = 0; j < disc_sides; ++j)
            {
                const float a = static_cast<float>(j) / static_cast<float>(disc_sides) * math::pi_2;
                push_vertex(to_head(Vector3(std::cos(a) * disc_radius * 0.65f, disc_height * 0.72f, std::sin(a) * disc_radius * 0.65f)), Vector2(static_cast<float>(j) / static_cast<float>(disc_sides), 2.45f));
            }
            for (uint32_t j = 0; j < disc_sides; ++j)
            {
                const float a = static_cast<float>(j) / static_cast<float>(disc_sides) * math::pi_2;
                push_vertex(to_head(Vector3(std::cos(a) * disc_radius, 0.004f, std::sin(a) * disc_radius)), Vector2(static_cast<float>(j) / static_cast<float>(disc_sides), 2.95f));
            }
            for (uint32_t j = 0; j < disc_sides; ++j)
            {
                const uint32_t r1a = disc_off + 1 + j;
                const uint32_t r1b = disc_off + 1 + (j + 1) % disc_sides;
                const uint32_t r2a = disc_off + 1 + disc_sides + j;
                const uint32_t r2b = disc_off + 1 + disc_sides + (j + 1) % disc_sides;
                indices->push_back(disc_off); indices->push_back(r1a); indices->push_back(r1b);
                indices->push_back(r1a); indices->push_back(r2a); indices->push_back(r1b);
                indices->push_back(r1b); indices->push_back(r2a); indices->push_back(r2b);
            }
        }

        // Compute smooth vertex normals and tangents
        std::vector<Vector3> tmp_normals(vertices->size(), Vector3::Zero);
        std::vector<Vector3> tmp_tangents(vertices->size(), Vector3::Zero);
        for (size_t i = 0; i < indices->size(); i += 3)
        {
            const uint32_t i0 = (*indices)[i];
            const uint32_t i1 = (*indices)[i + 1];
            const uint32_t i2 = (*indices)[i + 2];
            const Vector3 p0((*vertices)[i0].pos[0], (*vertices)[i0].pos[1], (*vertices)[i0].pos[2]);
            const Vector3 p1((*vertices)[i1].pos[0], (*vertices)[i1].pos[1], (*vertices)[i1].pos[2]);
            const Vector3 p2((*vertices)[i2].pos[0], (*vertices)[i2].pos[1], (*vertices)[i2].pos[2]);
            const Vector3 edge1 = p1 - p0;
            const Vector3 edge2 = p2 - p0;
            const Vector3 cross = Vector3::Cross(edge1, edge2);
            const float len_sq  = cross.LengthSquared();
            if (len_sq > 1e-12f)
            {
                const Vector3 face_normal = cross / std::sqrt(len_sq);
                tmp_normals[i0] += face_normal; tmp_normals[i1] += face_normal; tmp_normals[i2] += face_normal;
            }
            const Vector3 t_raw(edge1.x, 0.0f, edge1.z);
            const Vector3 tangent = t_raw.LengthSquared() > 1e-10f ? Vector3::Normalize(t_raw) : Vector3::Right;
            tmp_tangents[i0] += tangent; tmp_tangents[i1] += tangent; tmp_tangents[i2] += tangent;
        }
        for (size_t i = 0; i < vertices->size(); ++i)
        {
            const Vector3 n = tmp_normals[i].LengthSquared() > 1e-10f ? Vector3::Normalize(tmp_normals[i]) : Vector3::Up;
            const Vector3 t = tmp_tangents[i].LengthSquared() > 1e-10f ? Vector3::Normalize(tmp_tangents[i]) : Vector3::Right;
            (*vertices)[i].set_normal(n);
            (*vertices)[i].set_tangent(t);
        }
    }

}
