/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>
#include "physx/foundation/PxPhysicsVersion.h"
#include "physx/cooking/PxCooking.h"
#include "../geometry/generated_cache.h"

namespace car::chassis_collision
{
    using namespace physx;
    using triangle = std::array<PxVec3, 3>;
    constexpr size_t max_hulls = 6;
    constexpr PxU16 max_vertices = 48;
    constexpr PxU32 max_planes = 48; // SurfaceBody packs this many planes per hull for vegetation

    struct mesh_release
    {
        void operator()(PxConvexMesh* mesh) const { if (mesh) mesh->release(); }
    };
    using mesh_ptr = std::unique_ptr<PxConvexMesh, mesh_release>;

    inline mesh_ptr cook(const std::vector<PxVec3>& points, const PxCookingParams& params, PxInsertionCallback& insertion, PxU16 limit = max_vertices)
    {
        if (points.size() < 4) return {};
        PxCookingParams precise_params = params;
        precise_params.planeTolerance = 0.0001f;
        auto cook_points = [&](const std::vector<PxVec3>& input)
        {
            PxConvexMeshDesc desc;
            desc.points.count = static_cast<PxU32>(input.size());
            desc.points.stride = sizeof(PxVec3);
            desc.points.data = input.data();
            desc.flags = PxConvexFlag::eCOMPUTE_CONVEX | PxConvexFlag::eSHIFT_VERTICES;
            desc.vertexLimit = limit;
            PxConvexMeshCookingResult::Enum status;
            mesh_ptr result(PxCreateConvexMesh(precise_params, desc, insertion, &status));
            if (status != PxConvexMeshCookingResult::eSUCCESS) return mesh_ptr{};
            return result;
        };

        // Cached hulls already meet the budget: preserve their planes exactly.
        if (points.size() <= limit)
        {
            auto result = cook_points(points);
            if (result) return result;
        }

        // Start with directional extrema, then add the worst missed support point
        // of every face. Unlike stride sampling, every input point participates.
        // Small cook inputs avoid PhysX's 255 intermediate-polygon limit on curved
        // panels; the default OBB reduction also keeps the final vertex budget.
        std::vector<PxVec3> input;
        for (int x = -1; x <= 1; ++x)
            for (int y = -1; y <= 1; ++y)
                for (int z = -1; z <= 1; ++z)
                {
                    if (x == 0 && y == 0 && z == 0) continue;
                    const PxVec3 direction{float(x), float(y), float(z)};
                    const PxVec3* best = &points.front();
                    float support = best->dot(direction);
                    for (const PxVec3& p : points)
                    {
                        const float distance = p.dot(direction);
                        if (distance > support) { support = distance; best = &p; }
                    }
                    input.push_back(*best);
                }
        for (int iteration = 0; iteration < 8; ++iteration)
        {
            auto result = cook_points(input);
            if (!result) break;
            input.assign(result->getVertices(), result->getVertices() + result->getNbVertices());
            bool covered = true;
            for (PxU32 i = 0; i < result->getNbPolygons(); ++i)
            {
                PxHullPolygon face;
                result->getPolygonData(i, face);
                const PxVec3 normal(face.mPlane[0], face.mPlane[1], face.mPlane[2]);
                float distance = 0.0005f; // sub-millimetre cooking tolerance
                const PxVec3* missed = nullptr;
                for (const PxVec3& p : points)
                {
                    const float outside = normal.dot(p) + face.mPlane[3];
                    if (outside > distance) { distance = outside; missed = &p; }
                }
                if (missed) { covered = false; input.push_back(*missed); }
            }
            if (covered) return result;
        }
        return {};
    }

    inline float volume(const PxConvexMesh& mesh)
    {
        PxReal mass;
        PxMat33 inertia;
        PxVec3 center;
        mesh.getMassInformation(mass, inertia, center);
        return mass; // unit-density cooked hull
    }

    inline std::vector<PxVec3> points_of(const std::vector<triangle>& triangles)
    {
        std::vector<PxVec3> points;
        points.reserve(triangles.size() * 3);
        for (const triangle& t : triangles) points.insert(points.end(), t.begin(), t.end());
        // Exact deduplication keeps extrema and makes cooking independent of mesh order.
        std::sort(points.begin(), points.end(), [](const PxVec3& a, const PxVec3& b)
        {
            if (a.x != b.x) return a.x < b.x;
            if (a.y != b.y) return a.y < b.y;
            return a.z < b.z;
        });
        points.erase(std::unique(points.begin(), points.end()), points.end());
        return points;
    }

    // Clip the actual surface, including new vertices on every crossing edge.
    // Selecting only existing vertices would leave holes on sparse, large panels.
    inline void clip(const triangle& t, int axis, float plane, bool lower, std::vector<triangle>& output)
    {
        std::array<PxVec3, 4> polygon;
        size_t count = 0;
        PxVec3 a = t.back();
        bool a_inside = lower ? a[axis] <= plane : a[axis] >= plane;
        for (const PxVec3& b : t)
        {
            const bool b_inside = lower ? b[axis] <= plane : b[axis] >= plane;
            if (a_inside != b_inside)
            {
                PxVec3 intersection = a + (b - a) * ((plane - a[axis]) / (b[axis] - a[axis]));
                intersection[axis] = plane;
                polygon[count++] = intersection;
            }
            if (b_inside) polygon[count++] = b;
            a = b;
            a_inside = b_inside;
        }
        for (size_t i = 1; i + 1 < count; ++i)
        {
            if ((polygon[i] - polygon[0]).cross(polygon[i + 1] - polygon[0]).magnitudeSquared() > 1e-16f)
                output.push_back({polygon[0], polygon[i], polygon[i + 1]});
        }
    }

    // Evaluate cuts along the car's length. A convex piece bridges any dip in
    // its profile, for example between a wing and the roof, or beside a mirror.
    // Measure that gap before cooking, in the top, side and diagonal views.
    constexpr int slice_count = 128;
    using profile = std::array<float, 8>;
    using profiles = std::array<profile, slice_count>;

    inline profiles measure_profiles(const std::vector<triangle>& surface, float start, float step)
    {
        profiles sections;
        for (auto& s : sections) s.fill(-PX_MAX_F32);
        auto index = [&](float z) { return std::clamp(int((z - start) / step), 0, slice_count - 1); };
        auto sample = [&](int i, const PxVec3& p)
        {
            const float diagonal = (p.x + p.y) * 0.70710678f;
            const float opposite = (p.x - p.y) * 0.70710678f;
            const profile distances = {p.y, -p.y, p.x, -p.x, diagonal, -diagonal, opposite, -opposite};
            for (size_t d = 0; d < distances.size(); ++d)
                sections[i][d] = PxMax(sections[i][d], distances[d]);
        };

        for (const auto& t : surface)
        {
            PxVec3 a = t.back();
            for (const auto& b : t)
            {
                const int first = index(a.z), last = index(b.z);
                sample(last, b);
                // Include both rims of a slice even when a single panel spans it.
                for (int i = std::min(first, last) + 1; i <= std::max(first, last); ++i)
                {
                    const float fraction = (start + step * i - a.z) / (b.z - a.z);
                    const PxVec3 p = a + (b - a) * PxClamp(fraction, 0.0f, 1.0f);
                    sample(i - 1, p);
                    sample(i, p);
                }
                a = b;
            }
        }
        return sections;
    }

    // Cost of covering [start, end) with one convex. Grow the upper convex
    // chain of each projected profile. Replacing two edges by a chord adds
    // exactly the area of the triangle over the valley that would get filled.
    inline std::vector<int> choose_cuts(const profiles& sections)
    {
        // Give the hood/roof line priority over the clearance-clamped underside.
        constexpr profile weights = {3.0f, 0.25f, 1, 1, 1, 1, 1, 1};
        std::vector<std::array<float, slice_count + 1>> cost(slice_count);
        for (int start = 0; start < slice_count; ++start)
        {
            for (size_t d = 0; d < weights.size(); ++d)
            {
                int chain[slice_count];
                int count = 0;
                float excess = 0, area = 0;
                auto trapezoid = [&](int i, int j) { return 0.5f * (j - i) * (sections[i][d] + sections[j][d]); };
                for (int end = start; end < slice_count; ++end)
                {
                    if (sections[end][d] != -PX_MAX_F32)
                    {
                        if (count) area += trapezoid(chain[count - 1], end);
                        while (count >= 2)
                        {
                            const int a = chain[count - 2], b = chain[count - 1];
                            const float gap = (sections[end][d] - sections[b][d]) * (b - a)
                                            - (sections[b][d] - sections[a][d]) * (end - b);
                            if (gap < 0) break;
                            excess += 0.5f * gap;
                            --count;
                        }
                        chain[count++] = end;
                    }
                    // Strong convex curves also benefit from more vertices. A
                    // straight panel has zero cost regardless of its length.
                    const float curvature = count > 1 ? area + excess - trapezoid(chain[0], chain[count - 1]) : 0;
                    cost[start][end + 1] += weights[d] * (excess + 0.035f * curvature) / weights.size();
                }
            }
        }

        // Minimize total error across all pieces together. This can put two
        // cuts around a short protrusion even if neither cut helps on its own.
        constexpr int min_span = 4;
        constexpr float shape_cost = 0.05f; // metres summed over samples, about 0.4 mm mean error
        float error[max_hulls + 1][slice_count + 1];
        int previous[max_hulls + 1][slice_count + 1]{};
        for (auto& row : error) std::fill_n(row, slice_count + 1, PX_MAX_F32);
        error[0][0] = 0;
        size_t best = 1;
        for (size_t k = 1; k <= max_hulls; ++k)
        {
            for (int end = min_span; end <= slice_count; ++end)
            {
                for (int start = 0; start <= end - min_span; ++start)
                {
                    const float value = error[k - 1][start] + cost[start][end] + shape_cost;
                    if (value < error[k][end])
                    {
                        error[k][end] = value;
                        previous[k][end] = start;
                    }
                }
            }
            if (error[k][slice_count] < error[best][slice_count]) best = k;
        }
        std::vector<int> cuts;
        int end = slice_count;
        for (size_t k = best; k > 1; --k)
        {
            end = previous[k][end];
            cuts.push_back(end);
        }
        return cuts;
    }

    inline mesh_ptr fit_piece(const std::vector<triangle>& triangles, const PxCookingParams& params, PxInsertionCallback& insertion)
    {
        const auto points = points_of(triangles);
        if (points.size() < 4) return {};
        // Keep the cheaper hull when the additional vertices buy less than
        // one percent of its volume. Check the same vertex-only recook used by
        // traffic and the disk cache, including the grass renderer's face limit.
        auto fit = [&](PxU16 limit) -> mesh_ptr
        {
            auto mesh = cook(points, params, insertion, limit);
            if (!mesh || mesh->getNbPolygons() > max_planes) return {};
            const auto* vertices = mesh->getVertices();
            auto cached = cook({vertices, vertices + mesh->getNbVertices()}, params, insertion);
            if (!cached || cached->getNbPolygons() > max_planes || cached->getNbVertices() != mesh->getNbVertices()) return {};
            return mesh;
        };
        auto light = fit(32);
        auto detailed = fit(max_vertices);
        if (light && (!detailed || volume(*light) * 0.99f <= volume(*detailed))) return light;
        if (detailed) return detailed;
        if (auto fallback = fit(24)) return fallback;

        // Numerical/pathological input must not leave an uncovered part of the
        // chassis. Fall back to the bounds of this section only.
        PxVec3 lo(PX_MAX_F32), hi(-PX_MAX_F32);
        for (const PxVec3& p : points) { lo = lo.minimum(p); hi = hi.maximum(p); }
        if ((hi - lo).minElement() < 0.0001f) return {};
        std::vector<PxVec3> input;
        for (int i = 0; i < 8; ++i)
            input.emplace_back(i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z);
        return cook(input, params, insertion);
    }

    inline std::vector<mesh_ptr> build(const std::vector<triangle>& surface, const PxCookingParams& params, PxInsertionCallback& insertion)
    {
        std::vector<triangle> remaining;
        remaining.reserve(surface.size());
        float lo = PX_MAX_F32, hi = -PX_MAX_F32;
        for (const auto& t : surface)
        {
            if (!t[0].isFinite() || !t[1].isFinite() || !t[2].isFinite()) continue;
            for (const auto& p : t) { lo = PxMin(lo, p.z); hi = PxMax(hi, p.z); }
            remaining.push_back(t);
        }
        if (remaining.empty() || hi - lo < 0.0001f) return {};
        const float step = (hi - lo) / slice_count;
        const auto cuts = choose_cuts(measure_profiles(remaining, lo, step));
        std::vector<std::vector<triangle>> pieces;
        for (int cut : cuts)
        {
            const float plane = lo + step * cut;
            std::vector<triangle> left, right;
            for (const auto& t : remaining)
            {
                if (t[0].z >= plane && t[1].z >= plane && t[2].z >= plane) right.push_back(t);
                else if (t[0].z <= plane && t[1].z <= plane && t[2].z <= plane) left.push_back(t);
                else
                {
                    clip(t, 2, plane, true, left);
                    clip(t, 2, plane, false, right);
                }
            }
            pieces.push_back(std::move(right));
            remaining = std::move(left);
        }
        pieces.push_back(std::move(remaining));

        // Merge a flat or otherwise uncookable section into a neighbour. If
        // the last piece fails, retry the preceding piece with both surfaces.
        std::vector<mesh_ptr> result;
        while (result.size() < pieces.size())
        {
            const size_t i = result.size();
            if (auto mesh = fit_piece(pieces[i], params, insertion))
            {
                result.push_back(std::move(mesh));
                continue;
            }
            if (pieces.size() == 1) return {};
            if (i + 1 == pieces.size()) result.pop_back();
            const size_t merge = result.size();
            auto& next = pieces[merge + 1];
            next.insert(next.end(), pieces[merge].begin(), pieces[merge].end());
            pieces.erase(pieces.begin() + merge);
        }
        return result;
    }

    // Cache plain hull vertices, not SDK objects, so worlds/PhysX can be torn down
    // safely. Caller serializes access. Traffic instances only recook tiny hulls.
    struct cache
    {
        struct entry
        {
            uint64_t hash;
            size_t triangle_count;
            std::vector<std::vector<PxVec3>> hulls;
        };
        std::vector<entry> entries;

        std::vector<mesh_ptr> get(const std::vector<triangle>& triangles, const PxCookingParams& params, PxInsertionCallback& insertion, const std::string& resources = {})
        {
            uint64_t hash = 14695981039346656037ull;
            for (const triangle& t : triangles)
                for (const PxVec3& p : t)
                    for (int axis = 0; axis < 3; ++axis)
                    {
                        uint32_t bits;
                        const float value = p[axis] == 0 ? 0.0f : p[axis];
                        std::memcpy(&bits, &value, sizeof(bits));
                        hash = (hash ^ bits) * 1099511628211ull;
                    }
            spartan::generated_cache::Hash key;
            key.Add(uint32_t(2)); key.Add(uint32_t(PX_PHYSICS_VERSION)); key.Add(hash);
            key.Add(max_hulls); key.Add(max_vertices); key.Add(params.scale.length); key.Add(params.scale.speed);
            key.Add(params.gaussMapLimit); key.Add(params.convexMeshCookingType);
            hash = key.value;
            const auto path = spartan::generated_cache::Path(resources, "chassis_hulls", hash);
            bool memory_hit = std::any_of(entries.begin(), entries.end(), [&](const entry& e)
                { return e.hash == hash && e.triangle_count == triangles.size(); });
            if (!memory_hit)
            {
                std::vector<uint32_t> counts;
                std::vector<std::array<float, 3>> points;
                if (spartan::generated_cache::Load(path, hash, counts, points) && !counts.empty() && counts.size() <= max_hulls)
                {
                    entry e{hash, triangles.size(), {}};
                    size_t cursor = 0;
                    bool valid = true;
                    for (uint32_t count : counts)
                    {
                        if (count < 4 || count > max_vertices || count > points.size() - cursor) { valid = false; break; }
                        auto& hull = e.hulls.emplace_back();
                        for (size_t i = cursor; i < cursor + count; ++i)
                        {
                            const auto& point = points[i];
                            PxVec3 vertex(point[0], point[1], point[2]);
                            valid &= vertex.isFinite();
                            hull.push_back(vertex);
                        }
                        cursor += count;
                    }
                    if (valid && cursor == points.size())
                    {
                        if (entries.size() == 16) entries.erase(entries.begin());
                        entries.push_back(std::move(e));
                    }
                }
            }
            for (const entry& e : entries)
            {
                if (e.hash != hash || e.triangle_count != triangles.size()) continue;
                std::vector<mesh_ptr> result;
                for (const auto& points : e.hulls)
                {
                    auto mesh = cook(points, params, insertion);
                    if (!mesh) return build(triangles, params, insertion);
                    result.push_back(std::move(mesh));
                }
                return result;
            }
            auto result = build(triangles, params, insertion);
            if (!result.empty())
            {
                entry e{hash, triangles.size(), {}};
                for (const auto& mesh : result)
                    e.hulls.emplace_back(mesh->getVertices(), mesh->getVertices() + mesh->getNbVertices());
                std::vector<uint32_t> counts;
                std::vector<std::array<float, 3>> points;
                for (const auto& hull : e.hulls)
                {
                    counts.push_back(static_cast<uint32_t>(hull.size()));
                    for (const auto& point : hull) points.push_back({point.x, point.y, point.z});
                }
                spartan::generated_cache::Save(path, hash, counts, points);
                if (entries.size() == 16) entries.erase(entries.begin());
                entries.push_back(std::move(e));
            }
            return result;
        }

        // Identical source meshes, transforms and clearances produce the same surface.
        // Keyed on those, a traffic spawn skips collecting and hashing the whole body.
        struct source_entry
        {
            uint64_t key;
            std::vector<std::vector<PxVec3>> hulls;
        };
        std::vector<source_entry> sources;

        std::vector<mesh_ptr> get_by_source(uint64_t key, const PxCookingParams& params, PxInsertionCallback& insertion)
        {
            std::vector<mesh_ptr> result;
            for (const source_entry& e : sources)
            {
                if (e.key != key) continue;
                for (const auto& points : e.hulls)
                {
                    auto mesh = cook(points, params, insertion);
                    if (!mesh) return {};
                    result.push_back(std::move(mesh));
                }
                break;
            }
            return result;
        }

        // The same fit on disk, under a key that holds across sessions. The first car of
        // a kind then skips reading its body back just to find out that it is unchanged.
        static uint64_t source_file_key(uint64_t key, const PxCookingParams& params)
        {
            spartan::generated_cache::Hash hash;
            hash.Add(uint32_t(1)); hash.Add(uint32_t(PX_PHYSICS_VERSION)); hash.Add(key);
            hash.Add(max_hulls); hash.Add(max_vertices); hash.Add(params.scale.length); hash.Add(params.scale.speed);
            hash.Add(params.gaussMapLimit); hash.Add(params.convexMeshCookingType);
            return hash.value;
        }

        std::vector<mesh_ptr> load_source(uint64_t key, const PxCookingParams& params, PxInsertionCallback& insertion, const std::string& resources)
        {
            key = source_file_key(key, params);
            std::vector<uint32_t> counts;
            std::vector<std::array<float, 3>> points;
            if (!spartan::generated_cache::Load(spartan::generated_cache::Path(resources, "chassis_sources", key), key, counts, points) || counts.size() > max_hulls)
                return {};
            std::vector<mesh_ptr> result;
            size_t cursor = 0;
            for (uint32_t count : counts)
            {
                if (count < 4 || count > max_vertices || count > points.size() - cursor) return {};
                std::vector<PxVec3> hull;
                for (size_t i = cursor; i < cursor + count; ++i)
                {
                    hull.emplace_back(points[i][0], points[i][1], points[i][2]);
                    if (!hull.back().isFinite()) return {};
                }
                cursor += count;
                auto mesh = cook(hull, params, insertion);
                if (!mesh) return {};
                result.push_back(std::move(mesh));
            }
            if (cursor != points.size()) return {};
            return result;
        }

        static void save_source(uint64_t key, const PxCookingParams& params, const std::vector<mesh_ptr>& hulls, const std::string& resources)
        {
            key = source_file_key(key, params);
            std::vector<uint32_t> counts;
            std::vector<std::array<float, 3>> points;
            for (const auto& mesh : hulls)
            {
                counts.push_back(mesh->getNbVertices());
                for (PxU32 i = 0; i < mesh->getNbVertices(); ++i)
                {
                    const PxVec3& point = mesh->getVertices()[i];
                    points.push_back({point.x, point.y, point.z});
                }
            }
            spartan::generated_cache::Save(spartan::generated_cache::Path(resources, "chassis_sources", key), key, counts, points);
        }

        void remember_source(uint64_t key, const std::vector<mesh_ptr>& hulls)
        {
            source_entry e{key, {}};
            for (const auto& mesh : hulls)
                e.hulls.emplace_back(mesh->getVertices(), mesh->getVertices() + mesh->getNbVertices());
            if (sources.size() == 16) sources.erase(sources.begin());
            sources.push_back(std::move(e));
        }
    };
}
