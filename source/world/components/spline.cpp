/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ============================
#include "pch.h"
#include "../../profiling/profiler.h"
#include "spline.h"
#include "../../core/thread_pool.h"
#include "spline_mesh_geometry.h"
#include "../roads/road_vertical_profile.h"
#include "physics.h"
#include "render.h"
#include "camera.h"
#include "terrain.h"
#include "water.h"
#include "../entity.h"
#include "../world.h"
#include "../../rendering/renderer.h"
#include "../../resource/resource_cache.h"
#include "../../physics/physics_world.h"
#include "../../core/progress_tracker.h"
#include "../../car/racing_line.h"
SP_WARNINGS_OFF
#include "../../../third_party/pugixml/pugixml.hpp"
SP_WARNINGS_ON
//=======================================

//= NAMESPACES ===============
using namespace std;
using namespace spartan::math;
//============================

#include "spline_road_surface.h"
#include "../../geometry/generated_cache.h"

namespace spartan
{
    // prefix used to identify control point child entities
    static const string prefix_control_point = "spline_point_";
    static const string prefix_instance      = "spline_instance_";
    static bool road_junctions_dirty = false;
    static uint64_t road_activity_revision = 0;
    static uint64_t road_network_revision = 1;
    static set<Spline*> road_network_members;
    static set<Spline*> pending_road_regeneration;
    static set<Spline*> pending_road_uploads;

    static const float min_ground_clearance = 0.25f;
    static const float conform_sag          = 0.05f;

    static float applied_terrain_offset(float offset)
    {
        return max(offset, min_ground_clearance);
    }

    static bool entity_is_terrain(Entity* entity)
    {
        for (Entity* current = entity; current != nullptr; current = current->GetParent())
        {
            if (current->GetComponent<Spline>())
            {
                return false;
            }
        }

        for (Entity* current = entity; current != nullptr; current = current->GetParent())
        {
            if (current->GetComponent<Terrain>())
            {
                return true;
            }
        }

        return false;
    }

    static Water* find_active_water()
    {
        for (Entity* entity : World::GetEntities())
        {
            if (!entity)
            {
                continue;
            }

            if (Water* water = entity->GetComponent<Water>())
            {
                return water;
            }
        }

        return nullptr;
    }

    struct GroundQuery
    {
        Terrain* terrain      = nullptr;
        Entity* ignored       = nullptr;
        float water_surface_y = 0.0f;
        bool has_water        = false;
        // A sampling pass revisits interval endpoints and midpoints during refinement.
        mutable unordered_map<uint64_t, pair<bool, float>> heights;
    };

    static GroundQuery make_ground_query(Entity* ignored)
    {
        GroundQuery query;
        query.ignored = ignored;
        query.terrain = Terrain::FindActive();

        if (Water* water = find_active_water())
        {
            query.has_water        = true;
            query.water_surface_y  = water->GetSeaLevel();
        }
        else if (query.terrain)
        {
            query.has_water        = true;
            query.water_surface_y  = query.terrain->GetSeaLevel();
        }

        return query;
    }

    // heightfield first, sky ray to unbury, never below the water surface
    static bool sample_ground_height(
        float world_x,
        float world_z,
        const GroundQuery& query,
        float& height_out
    )
    {
        uint32_t x_bits, z_bits;
        memcpy(&x_bits, &world_x, sizeof(x_bits));
        memcpy(&z_bits, &world_z, sizeof(z_bits));
        const uint64_t key = (static_cast<uint64_t>(x_bits) << 32) | z_bits;
        if (auto it = query.heights.find(key); it != query.heights.end())
        {
            height_out = it->second.second;
            return it->second.first;
        }

        // roads grade the terrain, so they have to conform to the ground as it was before any road
        // touched it, otherwise every rebuild would chase the fill it laid down last time
        float heightfield_y  = 0.0f;
        bool has_heightfield = false;
        if (query.terrain)
        {
            has_heightfield = query.terrain->SampleHeightBase(world_x, world_z, heightfield_y);
        }

        const float sky_y = 10000.0f;
        PhysicsRaycastHit hit;
        // The base heightfield contains sculpting. Avoid thousands of scene
        // raycasts against another representation of the same ground; use rays only without terrain.
        bool ray_hit = !has_heightfield && PhysicsWorld::RaycastStatic(
            Vector3(world_x, sky_y, world_z),
            Vector3::Down,
            sky_y + 5000.0f,
            hit,
            query.ignored
        );

        bool terrain_ray = ray_hit && entity_is_terrain(hit.entity);
        bool found       = false;

        if (has_heightfield)
        {
            height_out = heightfield_y;

            found = true;
        }
        else if (terrain_ray || ray_hit)
        {
            height_out = hit.position.y;
            found = true;
        }

        if (query.has_water)
        {
            if (!found || height_out < query.water_surface_y)
            {
                height_out = query.water_surface_y;
                found      = true;
            }
        }

        query.heights.emplace(key, make_pair(found, found ? height_out : 0.0f));
        return found;
    }

    static float spline_half_extent(const Spline* spline)
    {
        float half_extent = max(spline->GetRoadWidth(), spline->GetRoadWidthEnd()) * 0.5f;
        if (spline->GetProfile() == SplineProfile::Road && spline->GetSidewalkEnabled())
        {
            half_extent += spline->GetSidewalkWidth();
        }

        return max(half_extent, 0.01f);
    }

    static bool sample_deck_height(
        const Vector3& world_pos,
        const Vector3& world_right,
        float half_extent,
        const GroundQuery& query,
        float& height_out,
        float* edge_left_out  = nullptr,
        float* edge_right_out = nullptr
    )
    {
        const uint32_t cross_count = 7;
        float base = -numeric_limits<float>::max();
        bool any_valid = false;

        for (uint32_t s = 0; s < cross_count; s++)
        {
            const float u = -half_extent + (2.0f * half_extent) * (static_cast<float>(s) / static_cast<float>(cross_count - 1));
            const Vector3 p = world_pos + world_right * u;

            float ground_height = 0.0f;
            if (sample_ground_height(p.x, p.z, query, ground_height))
            {
                base = max(base, ground_height);
                any_valid = true;

                // the outermost samples sit exactly on the road edges, the skirt needs them
                if (s == 0 && edge_left_out)
                {
                    *edge_left_out = ground_height;
                }
                if (s == cross_count - 1 && edge_right_out)
                {
                    *edge_right_out = ground_height;
                }
            }
        }

        if (!any_valid)
        {
            return false;
        }

        height_out = base;
        return true;
    }

    // raise samples until no segment climbs or drops faster than the slope limit
    static void grade_limit_from_below(vector<float>& heights, const vector<float>& spans, float slope, bool closed)
    {
        const size_t count = heights.size();
        if (count < 2)
        {
            return;
        }

        const uint32_t rounds = closed ? 3u : 1u;
        for (uint32_t round = 0; round < rounds; round++)
        {
            if (closed)
            {
                const float shared = max(heights.front(), heights.back());
                heights.front()    = shared;
                heights.back()     = shared;
            }

            for (size_t i = 1; i < count; i++)
            {
                heights[i] = max(heights[i], heights[i - 1] - slope * spans[i - 1]);
            }

            for (size_t i = count - 1; i-- > 0;)
            {
                heights[i] = max(heights[i], heights[i + 1] - slope * spans[i]);
            }
        }
    }

    // mirror of the above, lowers samples instead
    static void grade_limit_from_above(vector<float>& heights, const vector<float>& spans, float slope, bool closed)
    {
        const size_t count = heights.size();
        if (count < 2)
        {
            return;
        }

        const uint32_t rounds = closed ? 3u : 1u;
        for (uint32_t round = 0; round < rounds; round++)
        {
            if (closed)
            {
                const float shared = min(heights.front(), heights.back());
                heights.front()    = shared;
                heights.back()     = shared;
            }

            for (size_t i = 1; i < count; i++)
            {
                heights[i] = min(heights[i], heights[i - 1] + slope * spans[i - 1]);
            }

            for (size_t i = count - 1; i-- > 0;)
            {
                heights[i] = min(heights[i], heights[i + 1] + slope * spans[i]);
            }
        }
    }

    // running average of the profile over a fixed arc length, the window is in meters so the result
    // does not change when the spline happens to be sampled more densely
    static void smooth_profile_by_length(vector<float>& heights, const vector<float>& spans, float length, bool closed)
    {
        const size_t count = heights.size();
        if (count < 3 || length <= 0.0f || spans.size() + 1 != count)
        {
            return;
        }

        vector<float> distance(count, 0.0f);
        for (size_t i = 1; i < count; i++)
        {
            distance[i] = distance[i - 1] + spans[i - 1];
        }

        const float total = distance.back();
        if (total < 1e-3f)
        {
            return;
        }

        const float radius = min(length * 0.5f, total * 0.5f);
        if (radius < 1e-3f)
        {
            return;
        }

        // integrating first turns each window average into two lookups instead of a scan
        vector<double> integral(count, 0.0);
        for (size_t i = 1; i < count; i++)
        {
            integral[i] = integral[i - 1] + (heights[i] + heights[i - 1]) * 0.5f * spans[i - 1];
        }

        auto integral_at = [&](float s) -> double
        {
            // Closed roads wrap the integration window across the seam. Averaging the two
            // endpoints afterwards only hides the height discontinuity, not the grade kink.
            double offset = 0.0;
            if (closed)
            {
                const float cycles = floorf(s / total);
                s -= cycles * total;
                offset = cycles * integral.back();
            }

            // Open roads continue flat outside their endpoints.
            if (s <= 0.0f)
            {
                return offset + heights.front() * s;
            }

            if (s >= total)
            {
                return offset + integral.back() + heights.back() * (s - total);
            }

            const size_t hi  = static_cast<size_t>(lower_bound(distance.begin(), distance.end(), s) - distance.begin());
            const size_t lo  = (hi > 0) ? hi - 1 : 0;
            const float span = distance[hi] - distance[lo];
            const float t    = (span > 1e-6f) ? (s - distance[lo]) / span : 0.0f;
            const float h    = heights[lo] + (heights[hi] - heights[lo]) * t;

            return offset + integral[lo] + (heights[lo] + h) * 0.5f * (s - distance[lo]);
        };

        vector<float> result(count);
        for (size_t i = 0; i < count; i++)
        {
            const float a = distance[i] - radius;
            const float b = distance[i] + radius;
            result[i]     = static_cast<float>((integral_at(b) - integral_at(a)) / (b - a));
        }

        if (closed)
        {
            const float shared = (result.front() + result.back()) * 0.5f;
            result.front()     = shared;
            result.back()      = shared;
        }

        heights = move(result);
    }

    // a designed road is a long smooth curve fitted through the hills, not a drape over them, so the
    // profile is first averaged over a design length, then clamped to the deepest allowed cut, then
    // turned into the higher of two slope limited profiles which gives fill on the approach to a crest
    // and a cut through it
    static void apply_grade_limit(
        vector<float>& deck_heights,
        const vector<float>& ground_heights,
        const vector<float>& spans,
        float slope,
        float max_cut,
        float smoothing,
        float smoothing_length,
        bool closed
    )
    {
        const size_t count = deck_heights.size();
        if (count < 3 || spans.size() + 1 != count)
        {
            return;
        }

        const float blend = saturate(smoothing);
        if (blend > 0.0f && smoothing_length > 0.0f)
        {
            // two box passes approximate a triangular kernel, enough to kill the curvature kinks
            vector<float> target = deck_heights;
            smooth_profile_by_length(target, spans, smoothing_length, closed);
            smooth_profile_by_length(target, spans, smoothing_length, closed);

            for (size_t i = 0; i < count; i++)
            {
                deck_heights[i] += (target[i] - deck_heights[i]) * blend;
            }
        }

        // the lowest the deck may ever sit, cutting into a hill is cheaper than an endless ramp
        vector<float> floor_heights(count);
        for (size_t i = 0; i < count; i++)
        {
            floor_heights[i] = ground_heights[i] - max_cut;
            deck_heights[i]  = max(deck_heights[i], floor_heights[i]);
        }

        vector<float> fill_profile = floor_heights;
        grade_limit_from_below(fill_profile, spans, slope, closed);

        vector<float> cut_profile = deck_heights;
        grade_limit_from_above(cut_profile, spans, slope, closed);

        // both profiles respect the slope limit, so their maximum does too
        for (size_t i = 0; i < count; i++)
        {
            deck_heights[i] = max(fill_profile[i], cut_profile[i]);
        }

        // Never blend the sharp constrained profile back into the final surface.
        // Even zero artistic smoothing must retain a safe vertical transition.
        const double radius = max(static_cast<double>(smoothing_length) * blend,
            2.0 * slope / road_vertical_profile::max_curvature);
        road_vertical_profile::RoundAboveFloor(deck_heights, fill_profile, spans, radius, closed);

    }

    static float snapped_control_point_y(
        const Vector3& world_pos,
        const Vector3& world_right,
        float half_extent,
        float terrain_offset,
        const GroundQuery& query
    )
    {
        float base = world_pos.y;
        if (!sample_deck_height(world_pos, world_right, half_extent, query, base))
        {
            return world_pos.y;
        }

        return base + applied_terrain_offset(terrain_offset) + conform_sag;
    }

    // drop from the entity origin to the lowest point of its meshes, pivots are rarely at the base
    static float pivot_to_bottom(Entity* entity)
    {
        if (!entity)
        {
            return 0.0f;
        }

        vector<Entity*> parts;
        parts.push_back(entity);
        entity->GetDescendants(&parts);

        float lowest = numeric_limits<float>::max();
        for (Entity* part : parts)
        {
            Render* render = part ? part->GetComponent<Render>() : nullptr;
            if (!render || !render->GetMesh())
            {
                continue;
            }

            const BoundingBox box = render->GetBoundingBoxMesh() * part->GetMatrix();
            lowest                = min(lowest, box.GetMin().y);
        }

        if (lowest == numeric_limits<float>::max())
        {
            return 0.0f;
        }

        return entity->GetPosition().y - lowest;
    }

    Spline::Spline(Entity* entity) : Component(entity)
    {
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_closed_loop, SetClosedLoop, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_show_racing_line, SetShowRacingLine, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_resolution, SetResolution, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_road_width, SetRoadWidth, float);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_needs_road_regeneration, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_mesh_enabled, SetMeshEnabled, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_profile, SetProfile, SplineProfile);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_height, SetHeight, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_thickness, SetThickness, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_tube_sides, SetTubeSides, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_road_width_end, SetRoadWidthEnd, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_uv_tiling_u, SetUvTilingU, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_uv_tiling_v, SetUvTilingV, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_sidewalk_enabled, SetSidewalkEnabled, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_sidewalk_width, SetSidewalkWidth, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_sidewalk_ranges, SetSidewalkRanges, vector<Vector2>);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_curb_height, SetCurbHeight, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_conform_to_terrain, SetConformToTerrain, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_terrain_offset, SetTerrainOffset, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_grade_limit_enabled, SetGradeLimitEnabled, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_max_grade_degrees, SetMaxGradeDegrees, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_max_cut, SetMaxCut, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_grade_smoothing, SetGradeSmoothing, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_smoothing_length, SetSmoothingLength, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_embankment_enabled, SetEmbankmentEnabled, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_embankment_slope_degrees, SetEmbankmentSlopeDegrees, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_embankment_max_height, SetEmbankmentMaxHeight, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_carve_terrain, SetCarveConforming, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_carve_fixed_height, SetCarveFixedHeight, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_carve_bed_drop, SetCarveBedDrop, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_carve_fill_slope_degrees, SetCarveFillSlopeDegrees, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_carve_cut_slope_degrees, SetCarveCutSlopeDegrees, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_carve_max_shoulder, SetCarveMaxShoulder, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_source_spline_entity_id, SetSourceSplineEntityId, uint64_t);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_attach_mode, SetAttachMode, SplineAttachMode);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_attach_lateral_offset, SetAttachLateralOffset, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_attach_vertical_offset, SetAttachVerticalOffset, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_attach_inherit_closed_loop, SetAttachInheritClosedLoop, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_attach_sample_count, SetAttachSampleCount, uint32_t);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_instance_spacing, SetInstanceSpacing, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_align_instances_to_spline, SetAlignInstancesToSpline, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_instance_mesh_path, SetInstanceMeshPath, std::string);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_instance_template_id, SetInstanceTemplateId, uint64_t);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_instance_lateral_offset, SetInstanceLateralOffset, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_instance_mirror, SetInstanceMirror, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_instance_face_inward, SetInstanceFaceInward, bool);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_instance_random_offset, SetInstanceRandomOffset, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_instance_random_scale_min, SetInstanceRandomScaleMin, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_instance_random_scale_max, SetInstanceRandomScaleMax, float);
        SP_REGISTER_ATTRIBUTE_VALUE_SET(m_instance_random_yaw, SetInstanceRandomYaw, float);
        SP_REGISTER_ATTRIBUTE_VALUE_VALUE(m_saved_material_name, std::string);

        // regenerate the mesh on scene boot so meshes appear without requiring play mode
        m_world_loaded_handle = SP_SUBSCRIBE_TO_EVENT(EventType::WorldLoaded, SP_EVENT_HANDLER(OnWorldLoaded));
    }

    Spline::~Spline()
    {
        pending_road_regeneration.erase(this);
        pending_road_uploads.erase(this);
        if (m_world_loaded_handle != 0)
        {
            SP_UNSUBSCRIBE_FROM_EVENT(EventType::WorldLoaded, m_world_loaded_handle);
            m_world_loaded_handle = 0;
        }

        ClearRoadMesh(false); // descendants may already have been destroyed during world teardown

        // the terrain still holds this road's cut and fill, tell it to hand that ground back
        if (m_carve_entity_id != 0)
        {
            if (Terrain* terrain = Terrain::FindActive())
            {
                terrain->MarkSplineHeightCarvesDirty(m_carve_entity_id);
            }
        }

        // no ClearInstances here, shutdown may leave dangling entities and the world already removes descendants
    }

    void Spline::OnWorldLoaded()
    {
        // resolve the source spline entity once the world finished loading so order doesn't matter
        ResolveSourceSplineEntity();

        // inherit closed loop from source if requested
        if (IsAttached() && m_attach_inherit_closed_loop && m_source_spline_entity)
        {
            if (Spline* source = m_source_spline_entity->GetComponent<Spline>())
            {
                m_closed_loop = source->GetClosedLoop();
            }
        }

        // regenerate the road mesh if the saved scene had one
        if (m_needs_road_regeneration)
        {
            m_needs_road_regeneration = false;

            bool has_input = IsAttached() ? (m_source_spline_entity != nullptr) : (GetControlPointCount() >= 2);
            if (m_mesh_enabled && has_input)
            {
                // Terrain::CommitGpu queues roads that use or grade the surface.
                // Avoid sampling and uploading these twice during world load.
                Terrain* terrain = (m_conform_to_terrain || CarvesTerrain()) ? Terrain::FindActive() : nullptr;
                // Tick's missing-mesh path runs once the road queue has drained.
                // Avoid uploading a temporary attachment along the ungraded controls.
                const Spline* source = IsAttached() ? m_source_spline_entity->GetComponent<Spline>() : nullptr;
                const bool wait_for_deck = source && !m_conform_to_terrain && source->GetProfile() == SplineProfile::Road && source->GetMeshEnabled();
                if (!wait_for_deck && (!terrain || !terrain->IsMeshCommitPending()))
                {
                    QueueRoadRegeneration();
                }
                SnapshotState();
            }
        }

        // auto-spawn instances when a template is configured
        // spawned instances are transient (not saved) so they always regenerate from the spline config
        bool can_spawn = IsAttached() ? (m_source_spline_entity != nullptr) : (GetControlPointCount() >= 2);
        if (m_instance_template_id != 0 && can_spawn)
        {
            SpawnInstances();
        }
    }

    void Spline::SnapshotState()
    {
        m_prev_road_nodes         = GetRoadNodeSignature();
        if (Render* render = m_entity_ptr->GetComponent<Render>())
            if (Material* material = render->GetMaterial())
                m_prev_material_tiling_v = material->GetProperty(MaterialProperty::TextureTilingY);
        m_prev_closed_loop        = m_closed_loop;
        m_prev_resolution         = m_resolution;
        m_prev_road_width         = m_road_width;
        m_prev_curve_alpha        = m_curve_alpha;
        m_prev_road_width_end     = m_road_width_end;
        m_prev_profile            = m_profile;
        m_prev_height             = m_height;
        m_prev_thickness          = m_thickness;
        m_prev_tube_sides         = m_tube_sides;
        m_prev_uv_tiling_u        = m_uv_tiling_u;
        m_prev_uv_tiling_v        = m_uv_tiling_v;
        m_prev_sidewalk_enabled   = m_sidewalk_enabled;
        m_prev_sidewalk_width     = m_sidewalk_width;
        m_prev_sidewalk_ranges    = m_sidewalk_ranges;
        m_prev_curb_height        = m_curb_height;
        m_prev_conform_to_terrain = m_conform_to_terrain;
        m_prev_terrain_offset     = m_terrain_offset;
        m_prev_control_points     = GetControlPointsLocal();

        m_prev_grade_limit_enabled       = m_grade_limit_enabled;
        m_prev_max_grade_degrees         = m_max_grade_degrees;
        m_prev_max_cut                   = m_max_cut;
        m_prev_grade_smoothing           = m_grade_smoothing;
        m_prev_smoothing_length          = m_smoothing_length;
        m_prev_embankment_enabled        = m_embankment_enabled;
        m_prev_embankment_slope_degrees  = m_embankment_slope_degrees;
        m_prev_embankment_max_height     = m_embankment_max_height;
        m_prev_carve_terrain             = CarvesTerrain();
        m_prev_carve_bed_drop            = m_carve_bed_drop;
        m_prev_carve_fill_slope_degrees  = m_carve_fill_slope_degrees;
        m_prev_carve_cut_slope_degrees   = m_carve_cut_slope_degrees;
        m_prev_carve_max_shoulder        = m_carve_max_shoulder;

        m_prev_attach_mode                = m_attach_mode;
        m_prev_source_spline_entity_id    = m_source_spline_entity_id;
        m_prev_attach_lateral_offset      = m_attach_lateral_offset;
        m_prev_attach_vertical_offset     = m_attach_vertical_offset;
        m_prev_attach_inherit_closed_loop = m_attach_inherit_closed_loop;
        m_prev_attach_sample_count        = m_attach_sample_count;
        m_prev_source_hash                = ComputeSourceHash();

        if (m_entity_ptr)
        {
            m_prev_world_position      = m_entity_ptr->GetPosition();
            m_prev_world_rotation      = m_entity_ptr->GetRotation();
            m_prev_world_scale         = m_entity_ptr->GetScale();
            m_prev_world_revision      = m_entity_ptr->GetTransformRevision();
            m_prev_child_data_revision = m_entity_ptr->GetChildDataRevision();
        }
        if (m_source_spline_entity)
        {
            m_prev_source_transform_revision = m_source_spline_entity->GetTransformRevision();
            m_prev_source_child_revision     = m_source_spline_entity->GetChildDataRevision();
            if (Spline* source = m_source_spline_entity->GetComponent<Spline>())
            {
                m_prev_source_frames_revision = source->GetRoadFramesRevision();
            }
            else
            {
                m_prev_source_frames_revision = uint64_t(-1);
            }
        }
        else
        {
            m_prev_source_transform_revision = uint64_t(-1);
            m_prev_source_child_revision     = uint64_t(-1);
            m_prev_source_frames_revision    = uint64_t(-1);
        }
        m_state_snapshotted = true;
    }

    std::shared_ptr<RacingLine> Spline::GetRacingLine(float edge_margin)
    {
        if (m_profile != SplineProfile::Road || !m_mesh_enabled || m_generated_road_frames.empty()) return nullptr;
        const uint64_t revision = m_entity_ptr->GetTransformRevision();
        if (revision != m_racing_line_transform_revision)
        {
            m_racing_lines.clear();
            m_racing_line_transform_revision = revision;
        }
        auto [entry, inserted] = m_racing_lines.try_emplace(edge_margin);
        if (inserted) entry->second = RacingLine::Build(m_entity_ptr, edge_margin);
        return entry->second;
    }

    void Spline::Tick()
    {
        SP_PROFILE_CPU();
        if (ProgressTracker::IsLoading() && !World::IsPreparing())
        {
            return;
        }

        // Queued roads must not also rebuild from the missing-mesh check below.
        if (pending_road_regeneration.count(this) || pending_road_uploads.count(this) ||
            (!m_base_road_frames.empty() && road_junctions_dirty) ||
            (IsAttached() && World::IsPreparing() && HasPendingRoadWork()))
        {
            return;
        }

        // resolve the source if it has not been resolved yet (e.g. after a fresh component add)
        if (m_source_spline_entity_id != 0 && !m_source_spline_entity)
        {
            ResolveSourceSplineEntity();
        }

        // mirror the source closed loop state when requested
        if (IsAttached() && m_attach_inherit_closed_loop && m_source_spline_entity)
        {
            if (Spline* source = m_source_spline_entity->GetComponent<Spline>())
            {
                m_closed_loop = source->GetClosedLoop();
            }
        }

        const bool world_transform_changed = m_entity_ptr &&
            m_entity_ptr->GetTransformRevision() != m_prev_world_revision;

        // auto-regenerate mesh when any property/control point changes, or when mesh is enabled but missing
        if (!m_mesh_enabled && HasRoadMesh()) ClearRoadMesh();

        // Fast path: when neither the entity transform, its children, the attached source spline,
        // nor any scalar spline property has changed since SnapshotState(), avoid scanning children,
        // allocating control-point vectors, and rehashing every road spline every frame.
        bool needs_full_dirty_check = true;
        if (m_state_snapshotted && m_entity_ptr && !world_transform_changed &&
            m_entity_ptr->GetChildDataRevision() == m_prev_child_data_revision &&
            (!m_mesh_enabled || HasRoadMesh()))
        {
            bool source_unchanged = true;
            if (IsAttached())
            {
                if (!m_source_spline_entity)
                {
                    source_unchanged = (m_prev_source_transform_revision == uint64_t(-1));
                }
                else
                {
                    Spline* source = m_source_spline_entity->GetComponent<Spline>();
                    source_unchanged =
                        (m_source_spline_entity->GetTransformRevision() == m_prev_source_transform_revision) &&
                        (m_source_spline_entity->GetChildDataRevision() == m_prev_source_child_revision) &&
                        ((source ? source->GetRoadFramesRevision() : uint64_t(-1)) == m_prev_source_frames_revision);
                }
            }

            float material_tiling_v = m_prev_material_tiling_v;
            if (Render* render = m_entity_ptr->GetComponent<Render>())
            {
                if (Material* material = render->GetMaterial())
                {
                    material_tiling_v = material->GetProperty(MaterialProperty::TextureTilingY);
                }
            }

            const bool props_unchanged =
                (material_tiling_v            == m_prev_material_tiling_v) &&
                (m_closed_loop                == m_prev_closed_loop) &&
                (m_resolution                 == m_prev_resolution) &&
                (m_road_width                 == m_prev_road_width) &&
                (m_curve_alpha                == m_prev_curve_alpha) &&
                (m_road_width_end             == m_prev_road_width_end) &&
                (m_profile                    == m_prev_profile) &&
                (m_height                     == m_prev_height) &&
                (m_thickness                  == m_prev_thickness) &&
                (m_tube_sides                 == m_prev_tube_sides) &&
                (m_uv_tiling_u                == m_prev_uv_tiling_u) &&
                (m_uv_tiling_v                == m_prev_uv_tiling_v) &&
                (m_sidewalk_enabled           == m_prev_sidewalk_enabled) &&
                (m_sidewalk_width             == m_prev_sidewalk_width) &&
                (m_sidewalk_ranges            == m_prev_sidewalk_ranges) &&
                (m_curb_height                == m_prev_curb_height) &&
                (m_conform_to_terrain         == m_prev_conform_to_terrain) &&
                (m_terrain_offset             == m_prev_terrain_offset) &&
                (m_grade_limit_enabled        == m_prev_grade_limit_enabled) &&
                (m_max_grade_degrees          == m_prev_max_grade_degrees) &&
                (m_max_cut                    == m_prev_max_cut) &&
                (m_grade_smoothing            == m_prev_grade_smoothing) &&
                (m_smoothing_length           == m_prev_smoothing_length) &&
                (m_embankment_enabled         == m_prev_embankment_enabled) &&
                (m_embankment_slope_degrees   == m_prev_embankment_slope_degrees) &&
                (m_embankment_max_height      == m_prev_embankment_max_height) &&
                (CarvesTerrain()              == m_prev_carve_terrain) &&
                (m_carve_bed_drop             == m_prev_carve_bed_drop) &&
                (m_carve_fill_slope_degrees   == m_prev_carve_fill_slope_degrees) &&
                (m_carve_cut_slope_degrees    == m_prev_carve_cut_slope_degrees) &&
                (m_carve_max_shoulder         == m_prev_carve_max_shoulder) &&
                (m_attach_mode                == m_prev_attach_mode) &&
                (m_source_spline_entity_id    == m_prev_source_spline_entity_id) &&
                (m_attach_lateral_offset      == m_prev_attach_lateral_offset) &&
                (m_attach_vertical_offset     == m_prev_attach_vertical_offset) &&
                (m_attach_inherit_closed_loop == m_prev_attach_inherit_closed_loop) &&
                (m_attach_sample_count        == m_prev_attach_sample_count);

            if (source_unchanged && props_unchanged)
            {
                needs_full_dirty_check = false;
            }
        }

        if (needs_full_dirty_check)
        {
            uint64_t road_nodes = 0;
            const vector<Vector3> current_points = GetControlPointsLocal(&road_nodes);
            const uint32_t control_point_count = static_cast<uint32_t>(current_points.size());
            bool has_mesh_input = IsAttached() ? (m_source_spline_entity != nullptr) : (control_point_count >= 2);

            if (has_mesh_input)
            {
                bool mesh_missing              = m_mesh_enabled && !HasRoadMesh();
                uint64_t source_hash           = ComputeSourceHash();

                bool transform_dirty = false;
                if (world_transform_changed && (m_conform_to_terrain || CarvesTerrain()))
                {
                    transform_dirty =
                        m_entity_ptr->GetPosition() != m_prev_world_position ||
                        m_entity_ptr->GetRotation() != m_prev_world_rotation ||
                        m_entity_ptr->GetScale()    != m_prev_world_scale;
                }

                float material_tiling_v = m_prev_material_tiling_v;
                if (Render* render = m_entity_ptr->GetComponent<Render>())
                    if (Material* material = render->GetMaterial())
                        material_tiling_v = material->GetProperty(MaterialProperty::TextureTilingY);
                bool dirty = (material_tiling_v            != m_prev_material_tiling_v)
                          || (road_nodes                      != m_prev_road_nodes)
                          || (m_closed_loop                != m_prev_closed_loop)
                          || (m_resolution                 != m_prev_resolution)
                          || (m_road_width                 != m_prev_road_width)
                          || (m_curve_alpha                != m_prev_curve_alpha)
                          || (m_road_width_end             != m_prev_road_width_end)
                          || (m_profile                    != m_prev_profile)
                          || (m_height                     != m_prev_height)
                          || (m_thickness                  != m_prev_thickness)
                          || (m_tube_sides                 != m_prev_tube_sides)
                          || (m_uv_tiling_u                != m_prev_uv_tiling_u)
                          || (m_uv_tiling_v                != m_prev_uv_tiling_v)
                          || (m_sidewalk_enabled           != m_prev_sidewalk_enabled)
                          || (m_sidewalk_width             != m_prev_sidewalk_width)
                          || (m_sidewalk_ranges            != m_prev_sidewalk_ranges)
                          || (m_curb_height                != m_prev_curb_height)
                          || (m_conform_to_terrain         != m_prev_conform_to_terrain)
                          || (m_terrain_offset             != m_prev_terrain_offset)
                          || (m_grade_limit_enabled        != m_prev_grade_limit_enabled)
                          || (m_max_grade_degrees          != m_prev_max_grade_degrees)
                          || (m_max_cut                    != m_prev_max_cut)
                          || (m_grade_smoothing            != m_prev_grade_smoothing)
                          || (m_smoothing_length           != m_prev_smoothing_length)
                          || (m_embankment_enabled         != m_prev_embankment_enabled)
                          || (m_embankment_slope_degrees   != m_prev_embankment_slope_degrees)
                          || (m_embankment_max_height      != m_prev_embankment_max_height)
                          || (CarvesTerrain()              != m_prev_carve_terrain)
                          || (m_carve_bed_drop             != m_prev_carve_bed_drop)
                          || (m_carve_fill_slope_degrees   != m_prev_carve_fill_slope_degrees)
                          || (m_carve_cut_slope_degrees    != m_prev_carve_cut_slope_degrees)
                          || (m_carve_max_shoulder         != m_prev_carve_max_shoulder)
                          || (current_points               != m_prev_control_points)
                          || (m_attach_mode                != m_prev_attach_mode)
                          || (m_source_spline_entity_id    != m_prev_source_spline_entity_id)
                          || (m_attach_lateral_offset      != m_prev_attach_lateral_offset)
                          || (m_attach_vertical_offset     != m_prev_attach_vertical_offset)
                          || (m_attach_inherit_closed_loop != m_prev_attach_inherit_closed_loop)
                          || (m_attach_sample_count        != m_prev_attach_sample_count)
                          || (source_hash                  != m_prev_source_hash)
                          || transform_dirty;

                if (dirty || mesh_missing)
                {
                    if (m_mesh_enabled)
                    {
                        GenerateRoadMesh();
                    }

                    // instances ride the same frames as the road, they have to move with it
                    if (HasSpawnedInstances())
                    {
                        SpawnInstances();
                    }

                    SnapshotState();
                    RefreshHandlePositions();
                }
                else
                {
                    if (m_entity_ptr)
                    {
                        m_prev_child_data_revision = m_entity_ptr->GetChildDataRevision();
                    }
                    if (m_source_spline_entity)
                    {
                        m_prev_source_transform_revision = m_source_spline_entity->GetTransformRevision();
                        m_prev_source_child_revision     = m_source_spline_entity->GetChildDataRevision();
                        if (Spline* source = m_source_spline_entity->GetComponent<Spline>())
                        {
                            m_prev_source_frames_revision = source->GetRoadFramesRevision();
                        }
                    }
                    m_state_snapshotted = true;
                }
            }
            else if (m_mesh_enabled && !has_mesh_input && HasRoadMesh())
            {
                ClearRoadMesh();
            }
        }

        if (world_transform_changed)
        {
            m_prev_world_position = m_entity_ptr->GetPosition();
            m_prev_world_rotation = m_entity_ptr->GetRotation();
            m_prev_world_scale    = m_entity_ptr->GetScale();
            m_prev_world_revision = m_entity_ptr->GetTransformRevision();
        }

        // The overlay uses the exact cached path handed to the drivers.
        if (m_show_racing_line)
        {
            if (const auto line = GetRacingLine())
            {
                const Color color(0.15f, 1.0f, 0.25f, 1.0f);
                const Vector3 lift(0.0f, 0.08f, 0.0f);
                const size_t segments = line->GetCount() - (line->IsClosed() ? 0 : 1);
                for (size_t i = 0; i < segments; ++i)
                    Renderer::DrawLine(line->GetPoint(i).position + lift, line->GetPoint(line->Wrap(static_cast<int64_t>(i) + 1)).position + lift, color, color);
            }
        }

        // debug lines are edit only, road meshes already generated above
        if (Engine::IsFlagSet(EngineMode::Playing))
        {
            return;
        }

        const Color color_curve = Color(0.3f, 0.85f, 0.75f, 1.0f);
        const Color color_point = Color(1.0f, 0.8f, 0.3f, 1.0f);

        // attached splines visualize their derived path by walking GetPoint
        if (IsAttached() && m_source_spline_entity)
        {
            // the generated mesh is the path, keep the flying guide for path mode only
            if (m_mesh_enabled)
            {
                return;
            }

            Spline* source = m_source_spline_entity->GetComponent<Spline>();
            if (source && source->GetControlPointCount() >= 2)
            {
                uint32_t total_segments = max(2u, m_resolution * 4u);
                Vector3 prev_point      = GetPoint(0.0f);
                for (uint32_t i = 1; i <= total_segments; i++)
                {
                    float t            = static_cast<float>(i) / static_cast<float>(total_segments);
                    Vector3 curr_point = GetPoint(t);
                    Renderer::DrawLine(prev_point, curr_point, color_curve, color_curve);
                    prev_point = curr_point;
                }
            }
            return;
        }

        // path mode keeps the flying guide, road mode is the mesh itself
        if (!m_mesh_enabled)
        {
            vector<Vector3> points = GetControlPoints();
            if (points.size() < 2)
            {
                return;
            }

            uint32_t span_count = m_closed_loop ? static_cast<uint32_t>(points.size()) : static_cast<uint32_t>(points.size()) - 1;
            for (uint32_t span = 0; span < span_count; span++)
            {
                Vector3 prev_point;
                for (uint32_t seg = 0; seg <= m_resolution; seg++)
                {
                    float local_t = static_cast<float>(seg) / static_cast<float>(m_resolution);

                    // determine the four control points for this span
                    int32_t i0 = 0;
                    int32_t i1 = 0;
                    int32_t i2 = 0;
                    int32_t i3 = 0;
                    GetSpanIndices(span, points.size(), i0, i1, i2, i3);

                    Vector3 current_point = CatmullRom(points[i0], points[i1], points[i2], points[i3], local_t, m_curve_alpha);

                    if (seg > 0)
                    {
                        Renderer::DrawLine(prev_point, current_point, color_curve, color_curve);
                    }

                    prev_point = current_point;
                }
            }

            if (m_handle_positions.size() != points.size())
            {
                RefreshHandlePositions();
            }
        }
        else
        {
            if (m_prev_control_points.size() < 2)
            {
                return;
            }
            if (m_handle_positions.size() != m_prev_control_points.size())
            {
                RefreshHandlePositions();
            }
        }

        // draw markers at nearby control points from the cache (0.15 m crosshairs are sub-pixel past 150 m)
        Camera* view_camera          = Renderer::GetViewCamera();
        const bool has_camera        = view_camera && view_camera->GetEntity();
        const Vector3 camera_pos     = has_camera ? view_camera->GetEntity()->GetPosition() : Vector3::Zero;
        constexpr float max_dist_sq  = 150.0f * 150.0f;
        float marker_size            = 0.15f;
        for (const Vector3& point : m_handle_positions)
        {
            if (has_camera && Vector3::DistanceSquared(point, camera_pos) > max_dist_sq)
            {
                continue;
            }
            Renderer::DrawLine(point - Vector3(marker_size, 0, 0), point + Vector3(marker_size, 0, 0), color_point, color_point);
            Renderer::DrawLine(point - Vector3(0, marker_size, 0), point + Vector3(0, marker_size, 0), color_point, color_point);
            Renderer::DrawLine(point - Vector3(0, 0, marker_size), point + Vector3(0, 0, marker_size), color_point, color_point);
        }
    }

    void Spline::Save(pugi::xml_node& node)
    {
        node.append_attribute("show_racing_line") = m_show_racing_line;
        node.append_attribute("closed_loop")   = m_closed_loop;
        node.append_attribute("resolution")    = m_resolution;
        node.append_attribute("road_width")    = m_road_width;
        node.append_attribute("curve_alpha")   = m_curve_alpha;
        node.append_attribute("mesh_enabled")  = m_mesh_enabled;
        node.append_attribute("has_road_mesh") = HasRoadMesh();

        // profile
        node.append_attribute("profile")       = static_cast<uint32_t>(m_profile);
        node.append_attribute("height")        = m_height;
        node.append_attribute("thickness")     = m_thickness;
        node.append_attribute("tube_sides")    = m_tube_sides;
        node.append_attribute("road_width_end") = m_road_width_end;

        // uv tiling
        node.append_attribute("uv_tiling_u") = m_uv_tiling_u;
        node.append_attribute("uv_tiling_v") = m_uv_tiling_v;

        // sidewalk
        node.append_attribute("sidewalk_enabled") = m_sidewalk_enabled;
        node.append_attribute("sidewalk_width")   = m_sidewalk_width;
        node.append_attribute("curb_height")      = m_curb_height;
        for (const Vector2& range : m_sidewalk_ranges)
        {
            auto section = node.append_child("sidewalk_range");
            section.append_attribute("start") = range.x;
            section.append_attribute("end") = range.y;
        }

        // terrain conforming
        node.append_attribute("conform_to_terrain") = m_conform_to_terrain;
        node.append_attribute("terrain_offset")     = m_terrain_offset;

        // grade limiting and embankment
        node.append_attribute("grade_limit_enabled")      = m_grade_limit_enabled;
        node.append_attribute("max_grade_degrees")        = m_max_grade_degrees;
        node.append_attribute("max_cut")                  = m_max_cut;
        node.append_attribute("grade_smoothing")          = m_grade_smoothing;
        node.append_attribute("smoothing_length")         = m_smoothing_length;
        node.append_attribute("embankment_enabled")       = m_embankment_enabled;
        node.append_attribute("embankment_slope_degrees") = m_embankment_slope_degrees;
        node.append_attribute("embankment_max_height")    = m_embankment_max_height;

        // terrain carving
        node.append_attribute("carve_terrain")             = m_carve_terrain;
        if (m_carve_fixed_height) node.append_attribute("carve_fixed_height") = true;
        node.append_attribute("carve_bed_drop")            = m_carve_bed_drop;
        node.append_attribute("carve_fill_slope_degrees")  = m_carve_fill_slope_degrees;
        node.append_attribute("carve_cut_slope_degrees")   = m_carve_cut_slope_degrees;
        node.append_attribute("carve_max_shoulder")        = m_carve_max_shoulder;

        // instancing
        node.append_attribute("instance_spacing")          = m_instance_spacing;
        node.append_attribute("align_instances")           = m_align_instances_to_spline;
        node.append_attribute("instance_mesh_path")        = m_instance_mesh_path.c_str();
        node.append_attribute("instance_template_id")      = m_instance_template_id;
        node.append_attribute("instance_lateral_offset")   = m_instance_lateral_offset;
        node.append_attribute("instance_mirror")           = m_instance_mirror;
        node.append_attribute("instance_face_inward")      = m_instance_face_inward;
        node.append_attribute("instance_random_offset")    = m_instance_random_offset;
        node.append_attribute("instance_random_scale_min") = m_instance_random_scale_min;
        node.append_attribute("instance_random_scale_max") = m_instance_random_scale_max;
        node.append_attribute("instance_random_yaw")       = m_instance_random_yaw;

        // attachment
        node.append_attribute("source_spline_id")           = m_source_spline_entity_id;
        node.append_attribute("attach_mode")                = static_cast<uint32_t>(m_attach_mode);
        node.append_attribute("attach_lateral_offset")      = m_attach_lateral_offset;
        node.append_attribute("attach_vertical_offset")     = m_attach_vertical_offset;
        node.append_attribute("attach_inherit_closed_loop") = m_attach_inherit_closed_loop;
        node.append_attribute("attach_sample_count")        = m_attach_sample_count;
    }

    void Spline::Load(pugi::xml_node& node)
    {
        m_show_racing_line = node.attribute("show_racing_line").as_bool(false);
        m_closed_loop             = node.attribute("closed_loop").as_bool(false);
        m_resolution              = node.attribute("resolution").as_uint(20);
        m_road_width              = node.attribute("road_width").as_float(8.0f);
        m_curve_alpha             = clamp(node.attribute("curve_alpha").as_float(0.5f), 0.0f, 1.0f);
        m_needs_road_regeneration = node.attribute("has_road_mesh").as_bool(false);
        SetMeshEnabled(node.attribute("mesh_enabled").as_bool(m_needs_road_regeneration));

        // profile
        m_profile        = static_cast<SplineProfile>(node.attribute("profile").as_uint(static_cast<uint32_t>(SplineProfile::Road)));
        m_height         = node.attribute("height").as_float(3.0f);
        m_thickness      = node.attribute("thickness").as_float(0.3f);
        m_tube_sides     = node.attribute("tube_sides").as_uint(12);
        m_road_width_end = node.attribute("road_width_end").as_float(m_road_width);

        // uv tiling
        m_uv_tiling_u = node.attribute("uv_tiling_u").as_float(1.0f);
        m_uv_tiling_v = node.attribute("uv_tiling_v").as_float(1.0f);

        // sidewalk
        m_sidewalk_enabled = node.attribute("sidewalk_enabled").as_bool(false);
        m_sidewalk_width   = node.attribute("sidewalk_width").as_float(2.0f);
        m_curb_height      = node.attribute("curb_height").as_float(0.15f);
        m_sidewalk_ranges.clear();
        for (auto section : node.children("sidewalk_range"))
        {
            const float start = clamp(section.attribute("start").as_float(), 0.0f, 1.0f);
            const float end = clamp(section.attribute("end").as_float(), 0.0f, 1.0f);
            if (end > start) m_sidewalk_ranges.emplace_back(start, end);
        }

        // terrain conforming
        m_conform_to_terrain = node.attribute("conform_to_terrain").as_bool(false);
        m_terrain_offset     = node.attribute("terrain_offset").as_float(0.25f);
        if (m_terrain_offset < min_ground_clearance)
        {
            m_terrain_offset = min_ground_clearance;
        }

        // grade limiting and embankment, older worlds get the new behaviour by default
        m_grade_limit_enabled      = node.attribute("grade_limit_enabled").as_bool(true);
        m_max_grade_degrees        = node.attribute("max_grade_degrees").as_float(8.0f);
        m_max_cut                  = node.attribute("max_cut").as_float(20.0f);
        m_grade_smoothing          = node.attribute("grade_smoothing").as_float(1.0f);
        m_smoothing_length         = node.attribute("smoothing_length").as_float(160.0f);
        m_embankment_enabled       = node.attribute("embankment_enabled").as_bool(true);
        m_embankment_slope_degrees = node.attribute("embankment_slope_degrees").as_float(50.0f);
        m_embankment_max_height    = node.attribute("embankment_max_height").as_float(8.0f);

        m_carve_terrain             = node.attribute("carve_terrain").as_bool(true);
        m_carve_fixed_height        = node.attribute("carve_fixed_height").as_bool(false);
        m_carve_bed_drop            = node.attribute("carve_bed_drop").as_float(0.15f);
        m_carve_fill_slope_degrees  = node.attribute("carve_fill_slope_degrees").as_float(33.0f);
        m_carve_cut_slope_degrees   = node.attribute("carve_cut_slope_degrees").as_float(45.0f);
        m_carve_max_shoulder        = node.attribute("carve_max_shoulder").as_float(60.0f);

        // instancing
        m_instance_spacing           = node.attribute("instance_spacing").as_float(5.0f);
        m_align_instances_to_spline  = node.attribute("align_instances").as_bool(true);
        m_instance_mesh_path         = node.attribute("instance_mesh_path").as_string("");
        m_instance_template_id       = node.attribute("instance_template_id").as_ullong(0);
        m_instance_lateral_offset    = node.attribute("instance_lateral_offset").as_float(0.0f);
        m_instance_mirror            = node.attribute("instance_mirror").as_bool(false);
        m_instance_face_inward       = node.attribute("instance_face_inward").as_bool(false);
        m_instance_random_offset     = node.attribute("instance_random_offset").as_float(0.0f);
        m_instance_random_scale_min  = node.attribute("instance_random_scale_min").as_float(1.0f);
        m_instance_random_scale_max  = node.attribute("instance_random_scale_max").as_float(1.0f);
        m_instance_random_yaw        = node.attribute("instance_random_yaw").as_float(0.0f);

        // attachment
        m_source_spline_entity_id     = node.attribute("source_spline_id").as_ullong(0);
        m_attach_mode                 = static_cast<SplineAttachMode>(node.attribute("attach_mode").as_uint(static_cast<uint32_t>(SplineAttachMode::None)));
        m_attach_lateral_offset       = node.attribute("attach_lateral_offset").as_float(0.0f);
        m_attach_vertical_offset      = node.attribute("attach_vertical_offset").as_float(0.0f);
        m_attach_inherit_closed_loop  = node.attribute("attach_inherit_closed_loop").as_bool(true);
        m_attach_sample_count         = node.attribute("attach_sample_count").as_uint(0);
        m_source_spline_entity        = nullptr;

        // if a mesh was saved, remove the render and physics components as they will be recreated
        // save the material name first so it can be restored after regeneration
        if (m_needs_road_regeneration && m_entity_ptr)
        {
            if (Render* render = m_entity_ptr->GetComponent<Render>())
            {
                if (Material* material = render->GetMaterial())
                {
                    m_saved_material_name = material->GetObjectName();
                }
            }

            KeepRenderSettings();
            m_entity_ptr->RemoveComponent<Render>();
            m_entity_ptr->RemoveComponent<Physics>();
        }
    }

    // Sample the published deck, including junction grades and adaptive subdivisions.
    // The authored parameter is shared by the road and all its attached profiles.
    static bool sample_attached_deck(const Spline* source, float t, SplineFrame& result, const SplineFrame* exact = nullptr)
    {
        const auto& frames = source->GetRoadFrames();
        if (source->GetProfile() != SplineProfile::Road || frames.size() < 2) return false;

        if (exact)
        {
            result = *exact;
        }
        else
        {
            auto next = lower_bound(frames.begin() + 1, frames.end(), t, [](const SplineFrame& f, float u) { return f.t < u; });
            if (next == frames.end()) --next;
            const SplineFrame& a = *(next - 1);
            const SplineFrame& b = *next;
            const float u = b.t > a.t ? clamp((t - a.t) / (b.t - a.t), 0.0f, 1.0f) : 0.0f;
            result.position = a.position.Lerp(b.position, u);
            result.tangent = a.tangent.Lerp(b.tangent, u);
            result.right = a.right.Lerp(b.right, u);
        }
        const Matrix& matrix = source->GetEntity()->GetMatrix();
        const Vector3 origin = matrix * Vector3::Zero;
        result.position = matrix * result.position;
        result.tangent = (matrix * result.tangent - origin).Normalized();
        result.right = (matrix * result.right - origin).Normalized();
        return true;
    }

    Vector3 Spline::GetPoint(float t) const
    {
        if (IsAttached() && m_source_spline_entity)
        {
            if (Spline* source = m_source_spline_entity->GetComponent<Spline>())
            {
                SplineFrame deck;
                if (m_conform_to_terrain || !sample_attached_deck(source, t, deck))
                {
                    deck.position = source->GetPoint(t);
                    Vector3 tangent = source->GetTangent(t);
                    if (tangent.LengthSquared() < 1e-6f) tangent = Vector3::Forward;
                    tangent.Normalize();
                    deck.right = tangent.Cross(abs(tangent.Dot(Vector3::Up)) > 0.99f ? Vector3::Forward : Vector3::Up).Normalized();
                }

                float side = 0.0f;
                switch (m_attach_mode)
                {
                    case SplineAttachMode::LeftEdge:
                    case SplineAttachMode::LeftOuter:  side = -1.0f; break;
                    case SplineAttachMode::RightEdge:
                    case SplineAttachMode::RightOuter: side = +1.0f; break;
                    default:                           side =  0.0f; break;
                }

                float source_half_width  = (source->GetRoadWidth() + (source->GetRoadWidthEnd() - source->GetRoadWidth()) * t) * 0.5f;
                float edge_offset        = 0.0f;
                if (m_attach_mode == SplineAttachMode::LeftEdge || m_attach_mode == SplineAttachMode::RightEdge)
                {
                    edge_offset = source_half_width;
                }
                else if (m_attach_mode == SplineAttachMode::LeftOuter || m_attach_mode == SplineAttachMode::RightOuter)
                {
                    edge_offset = source_half_width + source->GetSidewalkWidthAt(t);
                }

                float lateral = (m_attach_mode == SplineAttachMode::Centerline)
                                ? m_attach_lateral_offset
                                : side * (edge_offset + m_attach_lateral_offset);

                return deck.position + deck.right * lateral + Vector3::Up * m_attach_vertical_offset;
            }
        }

        return EvaluatePoint(GetControlPoints(), t);
    }

    Vector3 Spline::GetTangent(float t) const
    {
        if (IsAttached() && m_source_spline_entity)
        {
            if (Spline* source = m_source_spline_entity->GetComponent<Spline>())
            {
                SplineFrame deck;
                if (!m_conform_to_terrain && sample_attached_deck(source, t, deck)) return deck.tangent;
                return source->GetTangent(t);
            }
        }
        return EvaluateTangent(GetControlPoints(), t);
    }

    float Spline::GetLength(uint32_t samples_per_span) const
    {
        if (IsAttached() && m_source_spline_entity)
        {
            // walk the offset curve to compute its arc length
            uint32_t total_samples = max(2u, samples_per_span * 4);
            float length           = 0.0f;
            Vector3 prev_point     = GetPoint(0.0f);
            for (uint32_t i = 1; i <= total_samples; i++)
            {
                float t            = static_cast<float>(i) / static_cast<float>(total_samples);
                Vector3 curr_point = GetPoint(t);
                length            += prev_point.Distance(curr_point);
                prev_point         = curr_point;
            }
            return length;
        }

        vector<Vector3> points = GetControlPoints();
        if (points.size() < 2)
        {
            return 0.0f;
        }

        uint32_t span_count    = m_closed_loop ? static_cast<uint32_t>(points.size()) : static_cast<uint32_t>(points.size()) - 1;
        uint32_t total_samples = span_count * samples_per_span;
        float length           = 0.0f;
        Vector3 prev_point     = EvaluatePoint(points, 0.0f);

        for (uint32_t i = 1; i <= total_samples; i++)
        {
            float t            = static_cast<float>(i) / static_cast<float>(total_samples);
            Vector3 curr_point = EvaluatePoint(points, t);
            length            += prev_point.Distance(curr_point);
            prev_point         = curr_point;
        }

        return length;
    }

    float Spline::GetTAtDistance(float distance, uint32_t samples_per_span) const
    {
        // spans are unevenly spaced so parametric t is not proportional to distance, walk the arc length to invert it
        uint32_t span_count    = m_closed_loop ? GetControlPointCount() : (GetControlPointCount() > 0 ? GetControlPointCount() - 1 : 0);
        uint32_t total_samples = max(2u, span_count * samples_per_span);

        if (distance <= 0.0f)
        {
            return 0.0f;
        }

        float accumulated  = 0.0f;
        Vector3 prev_point = GetPoint(0.0f);
        for (uint32_t i = 1; i <= total_samples; i++)
        {
            float t             = static_cast<float>(i) / static_cast<float>(total_samples);
            Vector3 curr_point  = GetPoint(t);
            float segment       = prev_point.Distance(curr_point);
            if (accumulated + segment >= distance && segment > 0.0f)
            {
                float prev_t = static_cast<float>(i - 1) / static_cast<float>(total_samples);
                return prev_t + (t - prev_t) * ((distance - accumulated) / segment);
            }
            accumulated += segment;
            prev_point   = curr_point;
        }

        return 1.0f;
    }

    uint32_t Spline::GetControlPointCount() const
    {
        if (!m_entity_ptr)
        {
            return 0;
        }

        // count only children that are control points (not instances)
        uint32_t count       = 0;
        const vector<Entity*> children = m_entity_ptr->GetChildren();
        for (Entity* child : children)
        {
            if (child)
            {
                if (child->GetObjectName().find(prefix_control_point) == 0)
                {
                    count++;
                }
            }
        }

        return count;
    }

    void Spline::AddControlPoint(const Vector3& local_position)
    {
        if (!m_entity_ptr)
        {
            return;
        }

        Entity* point = World::CreateEntity();

        // name the point based on its index
        uint32_t index = GetControlPointCount();
        point->SetObjectName(prefix_control_point + to_string(index));
        point->SetParent(m_entity_ptr);
        point->SetPositionLocal(local_position);
    }

    void Spline::RemoveLastControlPoint()
    {
        if (!m_entity_ptr || m_entity_ptr->GetChildrenCount() == 0)
        {
            return;
        }

        // find the last control point child (not an instance)
        Entity* last_point    = nullptr;
        uint32_t child_count  = m_entity_ptr->GetChildrenCount();
        for (uint32_t i = child_count; i > 0; i--)
        {
            if (Entity* child = m_entity_ptr->GetChildByIndex(i - 1))
            {
                if (child->GetObjectName().find(prefix_control_point) == 0)
                {
                    last_point = child;
                    break;
                }
            }
        }

        if (last_point)
        {
            World::RemoveEntity(last_point);
        }
    }

    // rewrite the control point children so they match the given local positions, in order
    static void set_control_points_local(Entity* parent, const vector<Vector3>& local_points)
    {
        vector<Entity*> existing;
        const uint32_t child_count = parent->GetChildrenCount();
        for (uint32_t i = 0; i < child_count; i++)
        {
            if (Entity* child = parent->GetChildByIndex(i))
            {
                if (child->GetObjectName().find(prefix_control_point) == 0)
                {
                    existing.push_back(child);
                }
            }
        }

        // surplus children go first so the naming below stays dense
        for (size_t i = local_points.size(); i < existing.size(); i++)
        {
            World::RemoveEntity(existing[i]);
        }

        for (size_t i = 0; i < local_points.size(); i++)
        {
            Entity* point = nullptr;
            if (i < existing.size())
            {
                point = existing[i];
            }
            else
            {
                point = World::CreateEntity();
                point->SetParent(parent);
            }

            point->SetObjectName(prefix_control_point + to_string(i));
            point->SetPositionLocal(local_points[i]);
        }
    }

    void Spline::ResampleControlPoints(float spacing_meters)
    {
        if (!m_entity_ptr || IsAttached() || spacing_meters <= 0.0f)
        {
            return;
        }

        const vector<Vector3> points = GetControlPointsLocal();
        if (points.size() < 2)
        {
            return;
        }

        // dense polyline of the current curve with cumulative arc length
        const uint32_t span_count    = m_closed_loop ? static_cast<uint32_t>(points.size()) : static_cast<uint32_t>(points.size()) - 1;
        const uint32_t total_samples = max(2u, span_count * 16u);
        vector<Vector3> dense(total_samples + 1);
        vector<float> arc(total_samples + 1, 0.0f);
        for (uint32_t i = 0; i <= total_samples; i++)
        {
            const float t = static_cast<float>(i) / static_cast<float>(total_samples);
            dense[i]      = EvaluatePoint(points, t);
            if (i > 0)
            {
                arc[i] = arc[i - 1] + Vector3::Distance(dense[i - 1], dense[i]);
            }
        }

        const float length = arc.back();
        if (length <= spacing_meters * 0.5f)
        {
            return;
        }

        // whole number of equal spans so the ends stay where they are
        const uint32_t new_span_count = max(m_closed_loop ? 3u : 1u, static_cast<uint32_t>(roundf(length / spacing_meters)));
        const uint32_t new_point_count = m_closed_loop ? new_span_count : new_span_count + 1;
        const float step               = length / static_cast<float>(new_span_count);

        vector<Vector3> resampled;
        resampled.reserve(new_point_count);
        size_t cursor = 0;
        for (uint32_t k = 0; k < new_point_count; k++)
        {
            const float target = min(step * static_cast<float>(k), length);
            while (cursor + 1 < arc.size() && arc[cursor + 1] < target)
            {
                cursor++;
            }

            Vector3 position = dense[cursor];
            if (cursor + 1 < arc.size())
            {
                const float segment = arc[cursor + 1] - arc[cursor];
                const float blend   = segment > 1e-6f ? (target - arc[cursor]) / segment : 0.0f;
                position            = dense[cursor] + (dense[cursor + 1] - dense[cursor]) * blend;
            }
            resampled.push_back(position);
        }

        // the original end points are exact, the dense walk only approximates them
        resampled.front() = points.front();
        if (!m_closed_loop)
        {
            resampled.back() = points.back();
        }

        set_control_points_local(m_entity_ptr, resampled);
    }

    // douglas peucker, marks the points that survive
    static void simplify_polyline(const vector<Vector3>& points, size_t first, size_t last, float tolerance, vector<bool>& keep)
    {
        if (last <= first + 1)
        {
            return;
        }

        const Vector3 a       = points[first];
        const Vector3 b       = points[last];
        const Vector3 ab      = b - a;
        const float ab_length = ab.LengthSquared();

        float max_distance = -1.0f;
        size_t max_index   = first;
        for (size_t i = first + 1; i < last; i++)
        {
            const Vector3 ap = points[i] - a;
            float distance   = 0.0f;
            if (ab_length > 1e-8f)
            {
                const float projection = clamp(ap.Dot(ab) / ab_length, 0.0f, 1.0f);
                distance               = Vector3::Distance(points[i], a + ab * projection);
            }
            else
            {
                distance = ap.Length();
            }

            if (distance > max_distance)
            {
                max_distance = distance;
                max_index    = i;
            }
        }

        if (max_distance > tolerance)
        {
            keep[max_index] = true;
            simplify_polyline(points, first, max_index, tolerance, keep);
            simplify_polyline(points, max_index, last, tolerance, keep);
        }
    }

    void Spline::SimplifyControlPoints(float tolerance_meters)
    {
        if (!m_entity_ptr || IsAttached() || tolerance_meters < 0.0f)
        {
            return;
        }

        const vector<Vector3> points = GetControlPointsLocal();
        if (points.size() < 3)
        {
            return;
        }

        vector<bool> keep(points.size(), false);
        keep.front() = true;
        keep.back()  = true;

        if (m_closed_loop)
        {
            // split the loop at its farthest point from the start so both halves have a real chord
            size_t far_index = 0;
            float far_distance = -1.0f;
            for (size_t i = 1; i < points.size(); i++)
            {
                const float distance = Vector3::Distance(points[0], points[i]);
                if (distance > far_distance)
                {
                    far_distance = distance;
                    far_index    = i;
                }
            }
            keep[far_index] = true;
            simplify_polyline(points, 0, far_index, tolerance_meters, keep);
            simplify_polyline(points, far_index, points.size() - 1, tolerance_meters, keep);
        }
        else
        {
            simplify_polyline(points, 0, points.size() - 1, tolerance_meters, keep);
        }

        vector<Vector3> simplified;
        simplified.reserve(points.size());
        for (size_t i = 0; i < points.size(); i++)
        {
            if (keep[i])
            {
                simplified.push_back(points[i]);
            }
        }

        if (simplified.size() == points.size())
        {
            return;
        }

        set_control_points_local(m_entity_ptr, simplified);
    }

    uint64_t Spline::GetRoadNodeSignature() const
    {
        uint64_t signature = 0;
        GetControlPointsLocal(&signature);
        return signature;
    }

    uint64_t Spline::GetRoadNetworkRevision()
    {
        return road_network_revision;
    }

    void Spline::SetMeshEnabled(bool enabled)
    {
        if (m_mesh_enabled == enabled) return;
        m_mesh_enabled = enabled;
        // Only registered roads participate. A toggle need not change effective activity.
        if (!m_base_road_frames.empty()) road_activity_revision = 0;
    }

    void Spline::RebuildRoadJunctions()
    {
        // Membership changes dirty junctions directly. Entity watches include inherited
        // activation and fire once, so rearm every member before reading its state.
        const uint64_t revision = Entity::GetWatchedTransformRevision();
        if (!road_junctions_dirty && road_activity_revision == revision) return;
        road_activity_revision = revision;
        for (Spline* spline : road_network_members)
        {
            spline->m_entity_ptr->WatchTransform();
            const bool active = spline->m_entity_ptr->GetActive() && spline->m_mesh_enabled;
            if (active != spline->m_prev_junction_active)
            {
                road_junctions_dirty = true;
                ++road_network_revision;
            }
            spline->m_prev_junction_active = active;
        }
        if (!road_junctions_dirty || (ProgressTracker::IsLoading() && !World::IsPreparing()) || !pending_road_regeneration.empty()) return;
        road_junctions_dirty = false;
        // Independent authored networks cannot influence each other's junction solver.
        // Stable IDs/order keep their cache keys independent of unrelated entity insertion.
        vector<Spline*> members;
        for (Spline* spline : road_network_members)
            if (spline->m_entity_ptr->GetActive() && spline->m_mesh_enabled && !spline->m_base_road_frames.empty())
                members.push_back(spline);
        sort(members.begin(), members.end(), [](Spline* a, Spline* b)
            { return a->m_entity_ptr->GetObjectId() < b->m_entity_ptr->GetObjectId(); });
        vector<size_t> parents(members.size());
        for (size_t i = 0; i < parents.size(); ++i) parents[i] = i;
        auto root = [&](size_t i) { while (parents[i] != i) { parents[i] = parents[parents[i]]; i = parents[i]; } return i; };
        map<string, size_t> owners;
        for (size_t i = 0; i < members.size(); ++i)
        {
            for (Entity* child : members[i]->m_entity_ptr->GetChildren())
            {
                if (!child || child->GetObjectName().find(prefix_control_point) != 0) continue;
                for (const string& tag : child->GetTags())
                {
                    if (tag.find("road_node_") != 0) continue;
                    auto [it, inserted] = owners.emplace(tag, i);
                    if (!inserted) parents[root(i)] = root(it->second);
                    break;
                }
            }
        }
        map<size_t, vector<Spline*>> groups;
        for (size_t i = 0; i < members.size(); ++i) groups[root(i)].push_back(members[i]);
        for (const auto& [id, group] : groups) SolveRoadJunctions(group);
    }

    // one connected road network, the phases below run in order over this state
    struct Spline::JunctionSolve
    {
        struct Road
        {
            Spline* spline;
            vector<SplineFrame> frames;
            vector<Vector3> positions;
            vector<float> distance;
            vector<size_t> nodes;
            vector<uint8_t> previous_segments;
            vector<JunctionPatch> previous_patches;
        };
        struct Node { size_t road; size_t frame; size_t end; };
        struct Mouth { size_t road; size_t frame; Vector3 a; Vector3 b; Vector3 inward; };
        struct Cut { size_t road; size_t lo; size_t hi; };
        struct Border { Mouth a; Mouth b; vector<Vector3> points; };
        struct Junction
        {
            string name;
            Vector3 center;
            vector<Vector3> boundary;
            vector<Cut> cuts;
            float radius;
            vector<Border> borders;
        };

        Stopwatch timer;
        vector<Road> roads;
        map<string, vector<Node>> nodes;
        vector<Junction> junctions;
        generated_cache::Hash network_hash;
        bool cache_network = false;

        void CollectRoads(const vector<Spline*>& members);
        void HashNetwork();
        filesystem::path CachePath(size_t index) const;
        bool RestoreCached();
        void BuildJunctions();
        void SolveHeights();
        void BuildPatches();
        uint32_t Commit();
        void SaveCache();
    };

    void Spline::JunctionSolve::CollectRoads(const vector<Spline*>& members)
    {
        for (Spline* spline : members)
        {
            Entity* entity = spline->m_entity_ptr;
            if (!spline || !entity->GetActive() || !spline->m_mesh_enabled || spline->m_base_road_frames.empty()) continue;
            Road road;
            road.spline = spline;
            road.frames = spline->m_base_road_frames;
            for (const SplineFrame& frame : road.frames)
            {
                Vector3 p = entity->GetMatrix() * frame.position;
                float distance = 0.0f;
                if (!road.positions.empty())
                {
                    Vector3 d = p - road.positions.back();
                    distance = road.distance.back() + sqrtf(d.x * d.x + d.z * d.z);
                }
                road.positions.push_back(p);
                road.distance.push_back(distance);
            }
            const size_t count = spline->GetControlPointCount();
            size_t point = 0;
            for (uint32_t i = 0; i < entity->GetChildrenCount(); i++)
            {
                Entity* child = entity->GetChildByIndex(i);
                if (!child || child->GetObjectName().find(prefix_control_point) != 0) continue;
                const float t = static_cast<float>(point++) / static_cast<float>(spline->m_closed_loop ? count : count - 1);
                auto it = lower_bound(road.frames.begin(), road.frames.end(), t, [](const SplineFrame& f, float t) { return f.t < t; });
                size_t frame = min(static_cast<size_t>(it - road.frames.begin()), road.frames.size() - 1);
                if (frame > 0 && fabsf(road.frames[frame - 1].t - t) < fabsf(road.frames[frame].t - t)) frame--;
                for (const string& tag : child->GetTags())
                {
                    if (tag.find("road_node_") != 0) continue;
                    nodes[tag].push_back({roads.size(), frame, frame});
                    road.nodes.push_back(frame);
                    break;
                }
            }
            road.previous_segments = move(spline->m_junction_segments);
            road.previous_patches = move(spline->m_junction_patches);
            spline->m_junction_segments.assign(road.frames.size() - 1, 0);
            spline->m_junction_patches.clear();
            roads.push_back(move(road));
        }
    }

    void Spline::JunctionSolve::HashNetwork()
    {
        network_hash.Add(uint32_t(9)); // fixed junctions clip terminating fills to the through road
        cache_network = !roads.empty();
        for (const Road& road : roads)
        {
            const Spline* spline = road.spline;
            cache_network &= spline->m_sampled_surface_hash != 0;
            network_hash.Add(spline->m_sampled_surface_hash);
            network_hash.Add(spline->m_entity_ptr->GetObjectId());
            network_hash.Add(spline->m_entity_ptr->GetMatrix());
            network_hash.Add(road.frames);
            network_hash.Add(spline->m_sidewalk_enabled);
            network_hash.Add(spline->UsesEmbankment());
            network_hash.Add(spline->CarvesTerrain());
            network_hash.Add(spline->m_conform_to_terrain);
            network_hash.Add(spline->m_grade_limit_enabled);
            network_hash.Add(road_surface::Enabled(spline->m_entity_ptr));
            network_hash.Add(spline->m_sidewalk_ranges);
            for (float value : {spline->m_road_width, spline->m_road_width_end, spline->m_smoothing_length,
                spline->m_max_grade_degrees, spline->m_grade_smoothing, spline->m_max_cut,
                spline->m_sidewalk_width, spline->m_sidewalk_ramp_t, spline->m_curb_height,
                spline->m_embankment_slope_degrees, spline->m_embankment_max_height, spline->m_terrain_offset,
                spline->m_carve_bed_drop}) network_hash.Add(value);
        }
        for (const auto& [name, members] : nodes)
        {
            network_hash.Add(name);
            for (const Node& node : members) { network_hash.Add(node.road); network_hash.Add(node.frame); }
        }
        if (Water* water = find_active_water()) network_hash.Add(water->GetSeaLevel());
        else if (Terrain* terrain = Terrain::FindActive()) network_hash.Add(terrain->GetSeaLevel());
    }

    filesystem::path Spline::JunctionSolve::CachePath(size_t index) const
    {
        generated_cache::Hash hash = network_hash;
        hash.Add(index);
        return generated_cache::Path(World::GetResourceDirectory(), "junctions", hash.value);
    }

    bool Spline::JunctionSolve::RestoreCached()
    {
        struct CachedRoad { vector<SplineFrame> frames; vector<uint8_t> segments; vector<JunctionPatch> patches; vector<SplineCarveSample> carves; };
        vector<CachedRoad> cached(roads.size());
        vector<filesystem::path> paths(roads.size());
        for (size_t i = 0; i < roads.size(); ++i) paths[i] = CachePath(i);
        atomic<bool> valid{true};
        auto load_range = [&](uint32_t begin, uint32_t end)
        {
            for (size_t i = begin; i < end && valid.load(memory_order_relaxed); ++i)
            {
                vector<uint64_t> counts;
                vector<Vector3> points;
                auto& entry = cached[i];
                bool ok = generated_cache::Load(paths[i], network_hash.value, entry.frames, entry.segments, counts, points, entry.carves) &&
                    entry.frames.size() == roads[i].frames.size() && entry.segments.size() + 1 == entry.frames.size() && counts.size() % 3 == 0;
                size_t cursor = 0;
                for (size_t k = 0; ok && k < counts.size(); k += 3)
                {
                    if (cursor >= points.size()) { ok = false; break; }
                    JunctionPatch patch;
                    patch.center = points[cursor++];
                    size_t part = 0;
                    for (auto* output : {&patch.boundary, &patch.sidewalk_quads, &patch.skirt_quads})
                    {
                        const uint64_t count = counts[k + part++];
                        if (count > points.size() - cursor) { ok = false; break; }
                        output->assign(points.begin() + cursor, points.begin() + cursor + count);
                        cursor += static_cast<size_t>(count);
                    }
                    if (patch.boundary.size() < 3 || patch.sidewalk_quads.size() % 4 || patch.skirt_quads.size() % 4) ok = false;
                    entry.patches.push_back(move(patch));
                }
                ok &= cursor == points.size();
                if (!ok) valid.store(false, memory_order_relaxed);
            }
        };
        if (roads.size() > 1) ThreadPool::ParallelLoop(load_range, static_cast<uint32_t>(roads.size()));
        else if (roads.size() == 1) load_range(0, 1);
        if (valid.load(memory_order_relaxed))
        {
            for (size_t i = 0; i < roads.size(); i++)
            {
                Spline* spline = roads[i].spline;
                const auto& entry = cached[i];
                const bool same_frames = entry.frames.size() == spline->m_junction_frames.size() &&
                    (entry.frames.empty() || memcmp(entry.frames.data(), spline->m_junction_frames.data(), entry.frames.size() * sizeof(SplineFrame)) == 0);
                const bool same_segments = entry.segments.size() == roads[i].previous_segments.size() &&
                    equal(entry.segments.begin(), entry.segments.end(), roads[i].previous_segments.begin());
                const bool same_patches = entry.patches.size() == roads[i].previous_patches.size() &&
                    equal(entry.patches.begin(), entry.patches.end(), roads[i].previous_patches.begin(), [](const JunctionPatch& a, const JunctionPatch& b)
                    { return a.center == b.center && a.boundary == b.boundary && a.sidewalk_quads == b.sidewalk_quads && a.skirt_quads == b.skirt_quads; });
                spline->m_junction_frames = move(cached[i].frames);
                spline->m_junction_segments.assign(cached[i].segments.begin(), cached[i].segments.end());
                spline->m_junction_patches = move(cached[i].patches);
                spline->m_carve_samples = move(cached[i].carves);
                if (!same_frames || !same_segments || !same_patches)
                {
                    pending_road_uploads.insert(spline);
                    if (Terrain* terrain = Terrain::FindActive()) terrain->MarkSplineHeightCarvesDirty(spline->m_entity_ptr->GetObjectId());
                }
            }
            SP_LOG_INFO("restored baked junctions for %zu roads in %.2f ms", roads.size(), timer.GetElapsedTimeMs());
            return true;
        }

        return false;
    }

    void Spline::JunctionSolve::BuildJunctions()
    {
        // Nearby graph nodes can describe a single traffic island or staggered junction.
        // Combine only nodes sharing a road, never unrelated geometric crossings.
        vector<string> node_names;
        for (const auto& [name, members] : nodes)
        {
            if (members.size() < 2) continue;
            Vector3 anchor = Vector3::Zero;
            for (const Node& node : members) anchor += roads[node.road].positions[node.frame];
            anchor /= static_cast<float>(members.size());
            const bool aligned = all_of(members.begin(), members.end(), [&](const Node& node)
            {
                const Vector3 d = roads[node.road].positions[node.frame] - anchor;
                return d.x * d.x + d.z * d.z <= 0.25f;
            });
            if (aligned) node_names.push_back(name);
            else SP_LOG_WARNING("road junction %s: control points no longer coincide, leaving approaches intact", name.c_str());
        }
        vector<size_t> parents(node_names.size());
        for (size_t i = 0; i < parents.size(); i++) parents[i] = i;
        auto root = [&](size_t i) { while (parents[i] != i) i = parents[i]; return i; };
        for (size_t i = 0; i < node_names.size(); i++)
        for (size_t j = i + 1; j < node_names.size(); j++)
        {
            for (const Node& a : nodes[node_names[i]])
            for (const Node& b : nodes[node_names[j]])
            {
                if (a.road != b.road) continue;
                const Road& road = roads[a.road];
                const float width = max(road.spline->m_road_width, road.spline->m_road_width_end);
                if (fabsf(road.distance[a.frame] - road.distance[b.frame]) < width)
                    parents[root(j)] = root(i);
            }
        }
        map<string, vector<Node>> groups;
        for (size_t i = 0; i < node_names.size(); i++)
        {
            auto& group = groups[node_names[root(i)]];
            for (const Node& node : nodes[node_names[i]])
            {
                // A returning road can visit the same junction at both ends.
                // Merge only adjacent anchors: merging a whole loop would consume
                // its two mouths and leave the approach with no junction surface.
                auto found = find_if(group.begin(), group.end(), [&](const Node& n)
                {
                    if (n.road != node.road) return false;
                    const Road& road = roads[node.road];
                    const float gap = max(road.distance[node.frame] - road.distance[n.end], road.distance[n.frame] - road.distance[node.end]);
                    return gap < max(road.spline->m_road_width, road.spline->m_road_width_end);
                });
                if (found == group.end()) group.push_back(node);
                else { found->frame = min(found->frame, node.frame); found->end = max(found->end, node.end); }
            }
        }

        for (const auto& [name, members] : groups)
        {
            if (members.size() < 2) continue;
            Vector3 center = Vector3::Zero;
            float radius = 0.0f;
            for (const Node& node : members)
            {
                Road& road = roads[node.road];
                center += (road.positions[node.frame] + road.positions[node.end]) * 0.5f;
                radius = max(radius, max(road.spline->m_road_width, road.spline->m_road_width_end));
            }
            center /= static_cast<float>(members.size());
            const bool compound = any_of(members.begin(), members.end(), [](const Node& node) { return node.end != node.frame; });
            bool aligned = true;
            for (const Node& node : members)
            {
                Vector3 d = roads[node.road].positions[node.frame] - center;
                if (!compound && d.x * d.x + d.z * d.z > 0.25f) aligned = false;
            }
            if (!aligned)
            {
                SP_LOG_WARNING("road junction %s: control points no longer coincide, leaving approaches intact", name.c_str());
                continue;
            }

            bool accepted = false;
            for (uint32_t attempt = 0; attempt < 12 && !accepted; attempt++, radius *= 1.5f)
            {
                vector<Mouth> mouths;
                vector<Cut> cuts;
                bool room = true;
                for (const Node& node : members)
                {
                    Road& road = roads[node.road];
                    size_t lo = node.frame;
                    size_t hi = node.end;
                    for (int direction : {-1, 1})
                    {
                        const size_t anchor = direction < 0 ? node.frame : node.end;
                        if ((direction < 0 && anchor == 0) || (direction > 0 && anchor + 1 == road.frames.size())) continue;
                        size_t limit = direction < 0 ? 0 : road.frames.size() - 1;
                        for (size_t other : road.nodes)
                        {
                            if (direction < 0 && other < node.frame) limit = max(limit, other);
                            if (direction > 0 && other > node.end) limit = min(limit, other);
                        }
                        const bool next_junction = find(road.nodes.begin(), road.nodes.end(), limit) != road.nodes.end();
                        const float available = fabsf(road.distance[limit] - road.distance[anchor]) * (next_junction ? 0.49f : 0.95f);
                        // Short approaches need a smaller mouth, not a disconnected crossing.
                        // Keep each cut within its share of the run to the next junction.
                        const float cut_distance = min(radius, available);
                        size_t index = anchor;
                        while (fabsf(road.distance[index] - road.distance[anchor]) < cut_distance && index != limit)
                            index = direction < 0 ? index - 1 : index + 1;
                        if (fabsf(road.distance[index] - road.distance[anchor]) > available)
                            index = direction < 0 ? index + 1 : index - 1;
                        if (index == anchor) { room = false; break; }
                        if (direction < 0) lo = index; else hi = index;
                        const SplineFrame& f = road.frames[index];
                        const float half = (road.spline->m_road_width + (road.spline->m_road_width_end - road.spline->m_road_width) * f.t) * 0.5f;
                        const Matrix matrix = road.spline->m_entity_ptr->GetMatrix();
                        Vector3 a = matrix * (f.position - f.right * half);
                        Vector3 b = matrix * (f.position + f.right * half);
                        a.y = b.y = center.y;
                        Vector3 inward = matrix * (f.position + f.tangent) - matrix * f.position;
                        if (direction > 0) inward = -inward;
                        inward.y = 0.0f;
                        inward.Normalize();
                        mouths.push_back({node.road, index, a, b, inward});
                    }
                    cuts.push_back({node.road, lo, hi});
                }
                if (!room || mouths.size() < 2) break;
                // Fan from the mouth centroid. At bends and asymmetric returns,
                // the original control point can lie outside the trimmed polygon.
                Vector3 polygon_center = Vector3::Zero;
                for (const Mouth& mouth : mouths) polygon_center += mouth.a + mouth.b;
                polygon_center /= static_cast<float>(mouths.size() * 2);
                struct Corner { Vector3 position; size_t mouth; };
                vector<Corner> corners;
                for (size_t i = 0; i < mouths.size(); i++)
                {
                    corners.push_back({mouths[i].a, i});
                    corners.push_back({mouths[i].b, i});
                }
                sort(corners.begin(), corners.end(), [&](const Corner& a, const Corner& b)
                {
                    return atan2f(a.position.z - polygon_center.z, a.position.x - polygon_center.x) < atan2f(b.position.z - polygon_center.z, b.position.x - polygon_center.x);
                });
                bool valid = true;
                for (size_t i = 0; i < corners.size(); i++)
                {
                    const Corner& prev = corners[(i + corners.size() - 1) % corners.size()];
                    const Corner& next = corners[(i + 1) % corners.size()];
                    Vector3 a = corners[i].position - polygon_center;
                    Vector3 b = next.position - polygon_center;
                    if (a.x * b.z - a.z * b.x <= 0.001f || (prev.mouth != corners[i].mouth && next.mouth != corners[i].mouth)) valid = false;
                }
                if (!valid) continue;
                Junction junction{name, polygon_center, {}, cuts, radius, {}};
                for (size_t i = 0; i < corners.size(); i++)
                {
                    const Corner& a = corners[i];
                    const Corner& b = corners[(i + 1) % corners.size()];
                    junction.boundary.push_back(a.position);
                    if (a.mouth == b.mouth) continue; // keep the road mouth an exact straight seam

                    junction.borders.push_back({mouths[a.mouth], mouths[b.mouth], {a.position, b.position}});
                    // Round the outside corners along the incoming road-edge tangents.
                    // Parallel edges are already a continuous straight boundary.
                    const Vector3 da = mouths[a.mouth].inward;
                    const Vector3 db = mouths[b.mouth].inward;
                    const float cross = da.x * db.z - da.z * db.x;
                    if (fabsf(cross) < 0.001f) continue;
                    const Vector3 delta = b.position - a.position;
                    const float ta = (delta.x * db.z - delta.z * db.x) / cross;
                    const float tb = (delta.x * da.z - delta.z * da.x) / cross;
                    if (ta < 0 || tb < 0 || ta > radius * 4 || tb > radius * 4) continue;
                    const Vector3 control = a.position + da * ta;
                    vector<Vector3> curve;
                    for (uint32_t step = 1; step < 12; step++)
                    {
                        const float t = static_cast<float>(step) / 12.0f;
                        curve.push_back(a.position * ((1 - t) * (1 - t)) + control * (2 * t * (1 - t)) + b.position * (t * t));
                    }
                    // The center fan must remain inside every boundary edge.
                    Vector3 previous = a.position - polygon_center;
                    bool visible = true;
                    for (size_t step = 0; step <= curve.size(); step++)
                    {
                        const Vector3 next = (step < curve.size() ? curve[step] : b.position) - polygon_center;
                        if (previous.x * next.z - previous.z * next.x <= 0.001f) visible = false;
                        previous = next;
                    }
                    if (visible)
                    {
                        junction.boundary.insert(junction.boundary.end(), curve.begin(), curve.end());
                        auto& points = junction.borders.back().points;
                        points.insert(points.begin() + 1, curve.begin(), curve.end());
                    }
                }
                junctions.push_back(move(junction));
                accepted = true;
            }
            if (!accepted) SP_LOG_WARNING("road junction %s: approaches too close or acute for a simple junction, leaving them intact", name.c_str());
        }
    }

    void Spline::JunctionSolve::SolveHeights()
    {
        // Solve shared elevations against the available run BETWEEN the flat junction decks.
        struct Constraint { size_t a; size_t b; float rise; };
        vector<Constraint> constraints;
        vector<vector<pair<size_t, Cut>>> cuts_by_road(roads.size());
        auto curve_parameters = [](Spline* spline, float run, bool between_decks)
        {
            const float slope = tanf(clamp(spline->m_max_grade_degrees, 0.5f, 80.0f) * deg_to_rad);
            float radius = max(spline->m_smoothing_length, static_cast<float>(2.0 * slope / road_vertical_profile::max_curvature));
            if (between_decks) radius = min(radius, run * 0.25f);
            radius = max(radius, 1.0f);
            return pair<float, float>{radius, min(slope, static_cast<float>(road_vertical_profile::max_curvature * radius * 0.5))};
        };
        for (size_t j = 0; j < junctions.size(); j++)
            for (const Cut& cut : junctions[j].cuts) cuts_by_road[cut.road].push_back({j, cut});
        for (size_t r = 0; r < roads.size(); r++)
        {
            auto& cuts = cuts_by_road[r];
            sort(cuts.begin(), cuts.end(), [](const auto& a, const auto& b) { return a.second.lo < b.second.lo; });
            const Road& road = roads[r];
            float largest_span = 0.001f;
            for (size_t i = 1; i < road.distance.size(); ++i)
                largest_span = max(largest_span, road.distance[i] - road.distance[i - 1]);
            auto gap_between = [&](size_t previous, size_t next)
            {
                float gap = road.distance[cuts[next].second.lo] - road.distance[cuts[previous].second.hi];
                if (next == 0) gap += road.distance.back();
                return max(gap, 0.0f);
            };
            auto constrain = [&](size_t previous, size_t next)
            {
                const float gap = gap_between(previous, next);
                const auto [radius, slope] = curve_parameters(road.spline, gap, true);
                const float run = max(0.0f, gap - 2.0f * (radius + largest_span));
                constraints.push_back({cuts[previous].first, cuts[next].first, slope * run});
            };
            for (size_t i = 1; i < cuts.size(); ++i) constrain(i - 1, i);
            if (road.spline->m_closed_loop && cuts.size() > 1) constrain(cuts.size() - 1, 0);

        }
        for (uint32_t pass = 0; pass < 512; pass++)
        {
            float error = 0.0f;
            for (const Constraint& c : constraints)
            {
                float& a = junctions[c.a].center.y;
                float& b = junctions[c.b].center.y;
                const float excess = max(fabsf(a - b) - c.rise, 0.0f);
                const float correction = copysignf(excess * 0.5f, a - b);
                a -= correction;
                b += correction;
                error = max(error, excess);
            }
            if (error < 0.0001f) break;
        }

        for (size_t r = 0; r < roads.size(); r++)
        {
            Road& road = roads[r];
            Spline* spline = road.spline;
            const size_t count = road.frames.size();
            vector<float> heights(count);
            vector<float> spans(count - 1);
            for (size_t i = 0; i < count; i++)
            {
                heights[i] = road.positions[i].y;
                if (i > 0) spans[i - 1] = max(road.distance[i] - road.distance[i - 1], 0.001f);
            }
            for (const auto& [j, cut] : cuts_by_road[r])
            {
                const Junction& junction = junctions[j];
                for (size_t i = cut.lo; i <= cut.hi; ++i) heights[i] = junction.center.y;
                // which sides other roads join from, so a through road keeps its paint on the closed side
                uint8_t flags = 1;
                if (cut.lo == 0 || cut.hi + 1 >= count)
                {
                    flags |= 8;
                }
                else
                {
                    const size_t mid = (cut.lo + cut.hi) / 2;
                    const Vector3 right = spline->m_entity_ptr->GetMatrix() * (road.frames[mid].position + road.frames[mid].right) - road.positions[mid];
                    for (const Cut& other : junction.cuts)
                    {
                        if (other.road == r) continue;
                        const Road& joining = roads[other.road];
                        const bool joins_at_start = other.lo == 0;
                        const bool joins_at_end = other.hi + 1 >= joining.frames.size();
                        if (!joins_at_start && !joins_at_end)
                        {
                            flags |= 6;
                            continue;
                        }
                        const Vector3 mouth = joining.positions[joins_at_start ? other.hi : other.lo];
                        const float side = (mouth - road.positions[mid]).Dot(right);
                        flags |= side > 1.0f ? 4 : side < -1.0f ? 2 : 6;
                    }
                }
                for (size_t i = cut.lo; i < cut.hi; i++) spline->m_junction_segments[i] |= flags;
                const float blend = max(spline->m_smoothing_length * 0.5f, junction.radius * 2.0f);
                for (size_t i = 0; i < count; i++)
                {
                    const float outside = max(max(road.distance[cut.lo] - road.distance[i], road.distance[i] - road.distance[cut.hi]), 0.0f);
                    float weight = clamp(1.0f - outside / blend, 0.0f, 1.0f);
                    weight = weight * weight * (3.0f - 2.0f * weight);
                    heights[i] += (junction.center.y - heights[i]) * weight;
                }
            }
            // Design each approach separately: a short urban block must not
            // reduce the allowable grade along every kilometre of the same spline.
            auto round_approach = [&](size_t first, size_t last, bool pin_first, bool pin_last, bool wrap)
            {
                const size_t period = count - 1;
                if (wrap) last += period;
                if (last <= first) return;
                vector<size_t> indices;
                vector<float> profile, run;
                for (size_t i = first; i <= last; ++i)
                {
                    const size_t index = wrap && i >= period ? i - period : i;
                    indices.push_back(index);
                    profile.push_back(heights[index]);
                    if (i > first)
                    {
                        const size_t previous = indices[indices.size() - 2];
                        float span = road.distance[index] - road.distance[previous];
                        if (span < 0.0f) span += road.distance.back();
                        run.push_back(max(span, 0.001f));
                    }
                }
                const auto distance = road_vertical_profile::Distances(run);
                const auto [radius, slope] = curve_parameters(spline, static_cast<float>(distance.back()), pin_first && pin_last);
                const double padding = radius + *max_element(run.begin(), run.end());
                vector<float> lower(profile.size(), -numeric_limits<float>::max());
                vector<float> upper(profile.size(), numeric_limits<float>::max());
                for (size_t i = 0; i < profile.size(); ++i)
                {
                    if (pin_first && distance[i] <= padding) lower[i] = upper[i] = profile.front();
                    if (pin_last && distance.back() - distance[i] <= padding) lower[i] = upper[i] = profile.back();
                }
                grade_limit_from_below(lower, run, slope, false);
                grade_limit_from_above(upper, run, slope, false);
                for (size_t i = 0; i < profile.size(); ++i) profile[i] = max(lower[i], min(upper[i], profile[i]));
                grade_limit_from_below(profile, run, slope, false);
                road_vertical_profile::Round(profile, run, radius, false);
                for (size_t i = 0; i < profile.size(); ++i) heights[indices[i]] = profile[i];
            };
            const auto& cuts = cuts_by_road[r];
            if (!cuts.empty())
            {
                // Restore the exact shared decks after all overlapping blend regions.
                for (const auto& [j, cut] : cuts)
                    for (size_t i = cut.lo; i <= cut.hi; ++i) heights[i] = junctions[j].center.y;
                for (size_t i = 1; i < cuts.size(); ++i)
                    round_approach(cuts[i - 1].second.hi, cuts[i].second.lo, true, true, false);
                if (spline->m_closed_loop)
                {
                    round_approach(cuts.back().second.hi, cuts.front().second.lo, true, true, true);
                    heights.back() = heights.front();
                }
                else
                {
                    round_approach(0, cuts.front().second.lo, false, true, false);
                    round_approach(cuts.back().second.hi, count - 1, true, false, false);
                }
            }
            const Matrix inverse = spline->m_entity_ptr->GetMatrix().Inverted();
            float distance = 0.0f;
            for (size_t i = 0; i < count; i++)
            {
                const float dy = heights[i] - road.positions[i].y;
                road.positions[i].y = heights[i];
                road.frames[i].position = inverse * road.positions[i];
                road.frames[i].fill_left = max(0.0f, road.frames[i].fill_left + dy);
                road.frames[i].fill_right = max(0.0f, road.frames[i].fill_right + dy);
                if (i > 0) distance += road.frames[i].position.Distance(road.frames[i - 1].position);
                road.frames[i].distance = distance;
            }
            for (size_t i = 0; i < count; i++)
            {
                SplineFrame& frame = road.frames[i];
                const size_t previous = i == 0 ? (spline->m_closed_loop ? count - 2 : 0) : i - 1;
                const size_t next = i + 1 == count ? (spline->m_closed_loop ? 1 : i) : i + 1;
                frame.tangent = (road.frames[next].position - road.frames[previous].position).Normalized();
                frame.up = frame.right.Cross(frame.tangent).Normalized();
            }
            spline->FitEmbankments(road.frames);
            spline->CacheCarveSamples(road.frames);
            if (!spline->m_conform_to_terrain)
            {
                // Fixed decks already overlap. At a T, the through road supports the
                // junction. Limit the round end of the joining fill to that deck so
                // a wide sidewalk cannot push soil through a quay or retaining wall.
                auto& samples = spline->m_carve_samples;
                if (samples.empty() || spline->m_closed_loop) continue;
                for (const auto& [j, cut] : cuts)
                {
                    if (cut.lo != 0 && cut.hi + 1 != count) continue;
                    for (const Cut& other : junctions[j].cuts)
                    {
                        const Road& through = roads[other.road];
                        if (other.road == r || other.lo == 0 || other.hi + 1 == through.frames.size() ||
                            !through.spline->CarvesTerrain()) continue;
                        const float t = through.frames[(other.lo + other.hi) / 2].t;
                        const float radius = 0.5f * lerp(through.spline->m_road_width, through.spline->m_road_width_end, t);
                        const size_t end = cut.lo == 0 ? 0 : count - 1;
                        for (size_t i = cut.lo; i <= cut.hi; ++i)
                            samples[i].half_width = min(samples[i].half_width, radius + fabsf(road.distance[i] - road.distance[end]));
                    }
                }
                continue;
            }
            for (const auto& [j, cut] : cuts_by_road[r])
            {
                // Cover the central polygon, not only the narrow incoming strips.
                for (size_t i = cut.lo; i <= cut.hi && i < spline->m_carve_samples.size(); i++)
                    spline->m_carve_samples[i].half_width = max(spline->m_carve_samples[i].half_width, junctions[j].radius);
            }
        }
    }

    // Fade the gravel shelf onto the straight bank at the end of each approach.
    static vector<float> shelf_blends(const vector<SplineFrame>& frames, const vector<uint8_t>& junctions)
    {
        vector<float> blend(frames.size());
        for (size_t i = 1; i < frames.size(); ++i)
            if (i - 1 >= junctions.size() || !junctions[i - 1])
                blend[i] = blend[i - 1] + (frames[i].distance - frames[i - 1].distance);
        blend.back() = 0.0f;
        for (size_t i = frames.size() - 1; i > 0; --i)
            blend[i - 1] = i - 1 < junctions.size() && junctions[i - 1] ? 0.0f :
                min(blend[i - 1], blend[i] + (frames[i].distance - frames[i - 1].distance));
        for (float& value : blend)
        {
            const float t = clamp(value / 8.0f, 0.0f, 1.0f);
            value = t * t * (3.0f - 2.0f * t);
        }
        return blend;
    }

    static constexpr float shelf_mean = 1.35f, shelf_wave = .13f, shelf_hollow = .09f, shelf_ripple = .045f;

    static float shelf_width(float d, float blend, const Vector3& right, float side, float& hollow)
    {
        const float end_width = .85f + .08f * sinf(d * .047f) + .035f * sinf(d * .119f);
        const float phase = side * 1.8f + right.x * 4.3f + right.z * 2.7f;
        hollow = sinf(d * .19f + phase);
        const float width = shelf_mean + shelf_wave * sinf(d * .063f + phase) + shelf_hollow * hollow + shelf_ripple * sinf(d * .63f - phase);
        return end_width + (width - end_width) * blend;
    }

    float Spline::GetCarveFillMargin() const
    {
        if (!UsesEmbankment()) return 0.0f;
        // The terrain is graded after the banks have been fitted to the seed.
        // Support the widest gravel shelf and overlap the sloping bank enough
        // for the terrain triangles to meet even a shallow fill.
        constexpr float shelf_max = shelf_mean + shelf_wave + shelf_hollow + shelf_ripple;
        return 0.25f + (road_surface::Enabled(m_entity_ptr) ? shelf_max : 0.0f);
    }

    // Measure at the actual toe, beyond both the sidewalk and the gravel shelf.
    // The sculpted seed stays stable across rebuilds. Leave an overlap for the
    // fine terrain triangles, and allow for the road bed cutting into the seed.
    static float bank_gap(const Terrain* terrain, const Vector3& toe, float bed_y)
    {
        float ground;
        if (!terrain || !terrain->SampleHeightBase(toe.x, toe.z, ground)) return 0.0f;
        ground = terrain->LowerToRiver(toe.x, toe.z, ground);
        return max(0.0f, toe.y - min(ground, bed_y) + 0.18f);
    }

    // next to a river bridge the bank has the whole valley to come down to, only the fit may go past the authored limit
    static constexpr float river_bank_depth = 24.0f;

    void Spline::FitEmbankments(vector<SplineFrame>& frames) const
    {
        if (!UsesEmbankment() || frames.size() < 2) return;
        const Terrain* terrain = Terrain::FindActive();
        if (!terrain) return;

        const Matrix matrix = m_entity_ptr->GetMatrix();
        const bool gravel = road_surface::Enabled(m_entity_ptr);
        const auto blends = gravel ? shelf_blends(frames, m_junction_segments) : vector<float>();
        const TerrainGridMapping grid = terrain->GetGridMapping();
        const float plateau = max(grid.scale_x, grid.scale_z) / terrain->GetDetailSubdivisions();
        const float minimum = applied_terrain_offset(m_terrain_offset);
        const float maximum = max(minimum, m_embankment_max_height);
        const float run = 1.0f / tanf(clamp(m_embankment_slope_degrees, 5.0f, 89.0f) * deg_to_rad);
        struct Bank { Vector3 start, direction; float depth, bed, gap; };
        vector<Bank> banks(frames.size());
        vector<Vector3> centre(frames.size());
        vector<float> centre_distance(frames.size(), 0.0f);
        for (size_t i = 0; i < frames.size(); ++i)
        {
            centre[i] = matrix * frames[i].position;
            if (i) centre_distance[i] = centre_distance[i - 1] + Vector2::Distance(Vector2(centre[i].x, centre[i].z), Vector2(centre[i - 1].x, centre[i - 1].z));
        }
        const vector<Vector2> bridges = terrain->FindRiverBridges(centre);
        vector<float> deepest(frames.size(), maximum);
        for (size_t i = 0; i < frames.size(); ++i)
        {
            for (const Vector2& bridge : bridges)
            {
                if (centre_distance[i] > bridge.x - 50.0f && centre_distance[i] < bridge.y + 50.0f) deepest[i] = max(maximum, river_bank_depth);
            }
        }
        for (float side : {-1.0f, 1.0f})
        {
            for (size_t i = 0; i < frames.size(); ++i)
            {
                const SplineFrame& f = frames[i];
                const float width = m_road_width + (m_road_width_end - m_road_width) * f.t;
                float hollow;
                const float shelf = gravel ? shelf_width(f.distance, blends[i], frames.front().right, side, hollow) : 0.0f;
                const float half = width * 0.5f + GetSidewalkWidthAt(f.t);
                const float offset = half + shelf;
                Bank& bank = banks[i];
                bank.start = matrix * (f.position + f.right * (offset * side));
                bank.direction = matrix * (f.right * (run * side) - f.up) - matrix * Vector3::Zero;
                bank.depth = clamp(side < 0 ? f.fill_left : f.fill_right, minimum, maximum);
                bank.bed = CarvesTerrain() ? (matrix * f.position).y - m_carve_bed_drop : numeric_limits<float>::max();
                // Each lower sample cuts a disc one detail cell beyond the deck.
                // Its chord along the road gives the downhill reach at this bank.
                const float radius = half + plateau;
                if (CarvesTerrain() && radius > offset)
                {
                    const Vector3 tangent = matrix * f.tangent - matrix * Vector3::Zero;
                    const float grade = fabsf(tangent.y) / max(0.1f, sqrtf(tangent.x * tangent.x + tangent.z * tangent.z));
                    bank.bed -= grade * sqrtf(radius * radius - offset * offset);
                }
            }

            // Deepening a bank moves its toe farther downhill. Recheck the new
            // footprint and both ends of any chord that spans a depression.
            for (int pass = 0; pass < 8; ++pass)
            {
                Vector3 previous;
                for (size_t i = 0; i < banks.size(); ++i)
                {
                    Bank& b = banks[i];
                    const Vector3 toe = b.start + b.direction * b.depth;
                    b.gap = bank_gap(terrain, toe, b.bed);
                    if (i && !IsJunctionSegment(i - 1))
                    {
                        Bank& a = banks[i - 1];
                        const uint32_t steps = max(1u, static_cast<uint32_t>(ceilf(previous.Distance(toe))));
                        for (uint32_t k = 1; k < steps; ++k)
                        {
                            const float t = static_cast<float>(k) / steps;
                            const float gap = bank_gap(terrain, previous + (toe - previous) * t, a.bed + (b.bed - a.bed) * t);
                            a.gap = max(a.gap, gap);
                            b.gap = max(b.gap, gap);
                        }
                    }
                    previous = toe;
                }
                bool changed = false;
                for (size_t i = 0; i < banks.size(); ++i)
                {
                    Bank& b = banks[i];
                    if (b.gap < 0.005f || b.depth >= deepest[i]) continue;
                    b.depth = min(deepest[i], b.depth + b.gap / max(-b.direction.y, 0.1f));
                    changed = true;
                }
                if (!changed) break;
            }
            // a bridge carries the road over an authored river, no bank may hang into its arches
            for (size_t i = 0; i < banks.size() && !bridges.empty(); ++i)
            {
                for (const Vector2& bridge : bridges)
                {
                    if (centre_distance[i] > bridge.x + 0.8f && centre_distance[i] < bridge.y - 0.8f) banks[i].depth = minimum;
                }
            }
            for (size_t i = 0; i < frames.size(); ++i)
                (side < 0 ? frames[i].fill_left : frames[i].fill_right) = banks[i].depth;
        }
    }

    void Spline::JunctionSolve::BuildPatches()
    {
        for (Junction& junction : junctions)
        {
            Road& owner = roads[junction.cuts.front().road];
            const Matrix inverse = owner.spline->m_entity_ptr->GetMatrix().Inverted();
            JunctionPatch patch;
            patch.center = inverse * junction.center;
            for (Vector3 p : junction.boundary)
            {
                p.y = junction.center.y;
                patch.boundary.push_back(inverse * p);
            }
            const GroundQuery ground = make_ground_query(owner.spline->m_entity_ptr);
            for (const Border& border : junction.borders)
            {
                // Copy the actual approach cross-sections so the first and last rows meet exactly.
                auto end_section = [&](const Mouth& mouth, const Vector3& corner)
                {
                    const Road& road = roads[mouth.road];
                    Spline* spline = road.spline;
                    const SplineFrame& frame = road.frames[mouth.frame];
                    const float width = spline->m_road_width + (spline->m_road_width_end - spline->m_road_width) * frame.t;
                    const bool left = corner == mouth.a;
                    const float sign = left ? -1.0f : 1.0f;
                    const float sidewalk = spline->GetSidewalkWidthAt(frame.t);
                    const float height = spline->m_curb_height * sidewalk / max(spline->m_sidewalk_width, 0.001f);
                    float run = 0.0f, depth = 0.0f;
                    if (spline->UsesEmbankment())
                    {
                        const float minimum = applied_terrain_offset(spline->m_terrain_offset);
                        depth = clamp(left ? frame.fill_left : frame.fill_right, minimum, max({ minimum, spline->m_embankment_max_height, river_bank_depth }));
                        run = depth / tanf(clamp(spline->m_embankment_slope_degrees, 5.0f, 89.0f) * deg_to_rad);
                        if (road_surface::Enabled(spline->m_entity_ptr))
                        {
                            float hollow;
                            run += shelf_width(frame.distance, 0.0f, frame.right, sign, hollow);
                        }
                    }
                    const Matrix matrix = spline->m_entity_ptr->GetMatrix();
                    const Vector3 edge = frame.position + frame.right * (sign * width * .5f);
                    return array<Vector3, 4>{matrix * edge,
                        matrix * (edge + frame.up * height),
                        matrix * (edge + frame.right * (sign * sidewalk) + frame.up * height),
                        matrix * (edge + frame.right * (sign * (sidewalk + run)) - frame.up * depth)};
                };
                const auto first = end_section(border.a, border.points.front());
                const auto last = end_section(border.b, border.points.back());
                vector<Vector3> path;
                // Straight edges also need samples to follow uneven ground.
                for (size_t i = 1; i < border.points.size(); i++)
                {
                    const Vector3 a = border.points[i - 1], b = border.points[i];
                    const uint32_t steps = max(1u, static_cast<uint32_t>(ceilf((a - b).Length() / 2.0f)));
                    for (uint32_t k = 0; k < steps; k++) path.push_back(a + (b - a) * (static_cast<float>(k) / steps));
                }
                path.push_back(border.points.back());
                float total = 0.0f;
                for (size_t i = 1; i < path.size(); i++) total += path[i].Distance(path[i - 1]);
                float distance = 0.0f;
                auto previous = first;
                for (size_t i = 1; i < path.size(); i++)
                {
                    distance += path[i].Distance(path[i - 1]);
                    const float t = distance / max(total, 0.001f);
                    auto section = last;
                    if (i + 1 < path.size())
                    {
                        const Vector3 tangent = (path[i + 1] - path[i - 1]).Normalized();
                        const Vector3 outward = Vector3(tangent.z, 0.0f, -tangent.x).Normalized();
                        const float width = (first[2] - first[1]).Length() * (1 - t) + (last[2] - last[1]).Length() * t;
                        const float height = (first[1].y - first[0].y) * (1 - t) + (last[1].y - last[0].y) * t;
                        const float depth_a = max(0.0f, first[0].y - first[3].y);
                        const float depth_b = max(0.0f, last[0].y - last[3].y);
                        float depth = depth_a * (1 - t) + depth_b * t;
                        const Vector3 edge(path[i].x, junction.center.y, path[i].z);
                        float ground_y;
                        if (depth > 0.0f && sample_ground_height(edge.x + outward.x * width, edge.z + outward.z * width, ground, ground_y))
                        {
                            Spline* a = roads[border.a.road].spline;
                            Spline* b = roads[border.b.road].spline;
                            const float minimum = applied_terrain_offset(a->m_terrain_offset) * (1 - t) + applied_terrain_offset(b->m_terrain_offset) * t;
                            const float maximum = max(minimum, a->m_embankment_max_height * (1 - t) + b->m_embankment_max_height * t);
                            depth = clamp(edge.y - ground_y, minimum, maximum);
                        }
                        auto run = [](const array<Vector3, 4>& row)
                        {
                            Vector3 offset = row[3] - row[2]; offset.y = 0.0f; return offset.Length();
                        };
                        const float original_depth = depth_a * (1 - t) + depth_b * t;
                        const float reach = (run(first) * (1 - t) + run(last) * t) * (original_depth > 0.001f ? depth / original_depth : 1.0f);
                        section = {edge, edge + Vector3::Up * height,
                            edge + outward * width + Vector3::Up * height,
                            edge + outward * (width + reach) - Vector3::Up * depth};
                        if (depth > 0.0f)
                        {
                            const Spline* a = roads[border.a.road].spline;
                            const Spline* b = roads[border.b.road].spline;
                            const float maximum = a->m_embankment_max_height * (1 - t) + b->m_embankment_max_height * t;
                            const float bed = edge.y - (a->m_carve_bed_drop * (1 - t) + b->m_carve_bed_drop * t);
                            section[3].y -= min(max(0.0f, maximum - depth), bank_gap(ground.terrain, section[3], bed));
                        }
                    }
                    for (size_t side = 0; side < 3; side++)
                    {
                        if (previous[side] == previous[side + 1] && section[side] == section[side + 1]) continue;
                        auto& quads = side == 2 ? patch.skirt_quads : patch.sidewalk_quads;
                        for (const Vector3& p : {previous[side], previous[side + 1], section[side], section[side + 1]})
                            quads.push_back(inverse * p);
                    }
                    previous = section;
                }
            }
            owner.spline->m_junction_patches.push_back(move(patch));
        }
    }

    uint32_t Spline::JunctionSolve::Commit()
    {
        uint32_t rebuilt = 0;
        for (Road& road : roads)
        {
            // Solving junction grades can propagate to a neighbour, but an unchanged result must
            // not recook its collision, upload its mesh, or dirty its terrain footprint.
            Spline* spline = road.spline;
            const bool same_frames = road.frames.size() == spline->m_junction_frames.size() &&
                equal(road.frames.begin(), road.frames.end(), spline->m_junction_frames.begin(), [](const SplineFrame& a, const SplineFrame& b)
                {
                    return a.position == b.position && a.tangent == b.tangent && a.right == b.right &&
                        a.up == b.up && a.t == b.t && a.distance == b.distance &&
                        a.fill_left == b.fill_left && a.fill_right == b.fill_right;
                });
            const bool same_patches = road.previous_patches.size() == spline->m_junction_patches.size() &&
                equal(road.previous_patches.begin(), road.previous_patches.end(), spline->m_junction_patches.begin(), [](const JunctionPatch& a, const JunctionPatch& b)
                {
                    return a.center == b.center && a.boundary == b.boundary &&
                        a.sidewalk_quads == b.sidewalk_quads && a.skirt_quads == b.skirt_quads;
                });
            if (same_frames && same_patches && road.previous_segments == spline->m_junction_segments) continue;
            spline->m_junction_frames = road.frames;
            pending_road_uploads.insert(spline);
            rebuilt++;
            if (Terrain* terrain = Terrain::FindActive())
            {
                const uint64_t id = road.spline->m_entity_ptr->GetObjectId();
                terrain->MarkSplineHeightCarvesDirty(id);
            }
        }

        return rebuilt;
    }

    void Spline::JunctionSolve::SaveCache()
    {
        for (size_t i = 0; i < roads.size(); i++)
        {
            Spline* spline = roads[i].spline;
            vector<uint8_t> segments(spline->m_junction_segments.begin(), spline->m_junction_segments.end());
            vector<uint64_t> counts;
            vector<Vector3> points;
            for (const JunctionPatch& patch : spline->m_junction_patches)
            {
                points.push_back(patch.center);
                for (const auto* part : {&patch.boundary, &patch.sidewalk_quads, &patch.skirt_quads})
                {
                    counts.push_back(part->size());
                    points.insert(points.end(), part->begin(), part->end());
                }
            }
            generated_cache::Save(CachePath(i), network_hash.value,
                spline->m_junction_frames, segments, counts, points, spline->m_carve_samples);
        }
    }

    void Spline::SolveRoadJunctions(const vector<Spline*>& members)
    {
        JunctionSolve solve;
        solve.CollectRoads(members);
        solve.HashNetwork();
        if (solve.cache_network && solve.RestoreCached())
        {
            return;
        }

        solve.BuildJunctions();
        solve.SolveHeights();
        solve.BuildPatches();
        const uint32_t rebuilt = solve.Commit();
        if (solve.cache_network)
        {
            solve.SaveCache();
        }
        SP_LOG_INFO("solved %u road junctions in %.2f ms, queued %u of %u spline meshes",
            static_cast<uint32_t>(solve.junctions.size()), solve.timer.GetElapsedTimeMs(), rebuilt, static_cast<uint32_t>(solve.roads.size()));
    }

    void Spline::QueueRoadRegeneration(uint64_t surface_hash)
    {
        if (m_mesh_enabled)
        {
            pending_road_uploads.erase(this);
            m_pending_surface_hash = surface_hash;
            pending_road_regeneration.insert(this);
        }
    }

    bool Spline::HasPendingRoadWork()
    {
        return road_junctions_dirty || !pending_road_regeneration.empty() || !pending_road_uploads.empty();
    }

    uint64_t Spline::ComputeFrameCacheHash() const
    {
        generated_cache::Hash frame_hash;
        frame_hash.Add(uint32_t(5)); // sampling/grade solver version
        frame_hash.Add(m_pending_surface_hash);
        frame_hash.Add(GetControlPointsLocal());
        frame_hash.Add(m_entity_ptr->GetMatrix());
        frame_hash.Add(m_resolution);
        frame_hash.Add(m_closed_loop);
        frame_hash.Add(m_profile);
        frame_hash.Add(m_sidewalk_enabled);
        frame_hash.Add(m_grade_limit_enabled);
        for (float value : {m_road_width, m_road_width_end, m_curve_alpha, m_sidewalk_width,
            m_terrain_offset, m_max_grade_degrees, m_max_cut, m_grade_smoothing, m_smoothing_length}) frame_hash.Add(value);
        if (Water* water = find_active_water()) frame_hash.Add(water->GetSeaLevel());
        else if (Terrain* terrain = Terrain::FindActive()) frame_hash.Add(terrain->GetSeaLevel());
        frame_hash.Add(m_conform_to_terrain);
        return frame_hash.value;
    }

    void Spline::ProcessPendingRoadMeshes()
    {
        if (ProgressTracker::IsLoading() && !World::IsPreparing()) return;
        const Stopwatch timer;
        const float budget_ms = World::IsPreparing() ? 20.0f : 3.0f;
        // Keep the parallel cache readers busy without joining an entire
        // island's network on the window thread in a single frame.
        const auto take_batch = [](set<Spline*>& pending)
        {
            const size_t count = min<size_t>(pending.size(), 256);
            auto end = next(pending.begin(), count);
            vector<Spline*> batch(pending.begin(), end);
            pending.erase(pending.begin(), end);
            return batch;
        };

        if (World::IsPreparing() && pending_road_regeneration.size() > 1)
        {
            const Stopwatch batch_timer;
            vector<Spline*> batch = take_batch(pending_road_regeneration);
            const string resources = World::GetResourceDirectory();
            struct FrameJob
            {
                uint64_t key = 0;
                filesystem::path path;
                bool cacheable = false;
                vector<SplineFrame> frames;
                bool hit = false;
            };
            vector<FrameJob> jobs(batch.size());
            for (size_t i = 0; i < batch.size(); ++i)
            {
                Spline* s = batch[i];
                if (!s->m_mesh_enabled) continue;
                jobs[i].cacheable = !s->IsAttached() && (!s->m_conform_to_terrain || s->m_pending_surface_hash != 0);
                if (jobs[i].cacheable)
                {
                    jobs[i].key = s->ComputeFrameCacheHash();
                    jobs[i].path = generated_cache::Path(resources, "road_frames", jobs[i].key);
                }
            }
            ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
            {
                for (uint32_t i = begin; i < end; ++i)
                {
                    if (!jobs[i].cacheable) continue;
                    jobs[i].hit = generated_cache::Load(jobs[i].path, jobs[i].key, jobs[i].frames) && jobs[i].frames.size() >= 2;
                }
            }, static_cast<uint32_t>(jobs.size()));
            for (size_t i = 0; i < batch.size(); ++i)
            {
                if (!batch[i]->m_mesh_enabled) continue;
                batch[i]->GenerateRoadMeshWithFrames(jobs[i].hit ? &jobs[i].frames : nullptr);
                batch[i]->SnapshotState();
            }
            SP_LOG_INFO("Road frames batch (%zu roads): %.2f ms", batch.size(), batch_timer.GetElapsedTimeMs());
            return;
        }

        // Complete one road at a time, then yield the main thread back to rendering/input.
        while (!pending_road_regeneration.empty())
        {
            Spline* spline = *pending_road_regeneration.begin();
            pending_road_regeneration.erase(spline);
            if (spline->m_mesh_enabled)
            {
                spline->GenerateRoadMesh();
                spline->SnapshotState();
            }
            if (timer.GetElapsedTimeMs() >= budget_ms) return;
        }
        // The entire network must have its final shared grades before any junction mesh is uploaded.
        if (road_junctions_dirty) return;

        if (World::IsPreparing() && pending_road_uploads.size() > 1)
        {
            const Stopwatch batch_timer;
            vector<Spline*> batch = take_batch(pending_road_uploads);
            const string resources = World::GetResourceDirectory();
            struct UploadJob
            {
                vector<Vector2> profile_points;
                uint64_t prepared_key = 0;
                filesystem::path prepared_path;
                bool valid_input = false;
                PreloadedRoadMeshes preloaded;
            };
            vector<UploadJob> jobs(batch.size());
            for (size_t i = 0; i < batch.size(); ++i)
            {
                Spline* s = batch[i];
                if (!s->m_mesh_enabled || s->m_junction_frames.size() < 2) continue;
                jobs[i].profile_points = s->GetProfilePoints();
                if (jobs[i].profile_points.size() < 2) continue;
                const bool embankment = s->UsesEmbankment();
                const bool layered_finish = s->m_profile == SplineProfile::Road && road_surface::Enabled(s->m_entity_ptr);
                float v_period = 1.0f;
                Material* uv_material = nullptr;
                if (Render* render = s->m_entity_ptr->GetComponent<Render>())
                    uv_material = render->GetMaterial();
                if (!uv_material && !s->m_saved_material_name.empty())
                    uv_material = ResourceCache::GetByName<Material>(s->m_saved_material_name).get();
                if (uv_material)
                {
                    const float tiling = fabsf(uv_material->GetProperty(MaterialProperty::TextureTilingY));
                    v_period = tiling > 0.0001f ? 1.0f / tiling : 0.0f;
                }
                uint64_t geom_key = 0;
                s->ComputeMeshCacheHashes(s->m_junction_frames, jobs[i].profile_points, false, layered_finish, embankment, v_period, geom_key, jobs[i].prepared_key);
                jobs[i].prepared_path = generated_cache::Path(resources, "spline_meshes", jobs[i].prepared_key);
                jobs[i].valid_input = true;
            }
            atomic<uint32_t> recooked_count{0};
            ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
            {
                for (uint32_t i = begin; i < end; ++i)
                {
                    auto& job = jobs[i];
                    if (!job.valid_input) continue;
                    vector<uint8_t> deck, sidewalk, shoulder, paint;
                    if (!generated_cache::Load(job.prepared_path, job.prepared_key, deck, sidewalk, shoulder, paint) || deck.empty())
                        continue;
                    bool any_recooked = false;
                    auto restore = [&](const vector<uint8_t>& bytes, shared_ptr<Mesh>& mesh)
                    {
                        if (bytes.empty()) return true;
                        mesh = make_shared<Mesh>();
                        bool recooked = false;
                        const bool ok = mesh->LoadPrepared(bytes, &recooked);
                        if (ok && mesh->WeldPreparedVertices()) recooked = true;
                        any_recooked |= recooked;
                        return ok;
                    };
                    if (restore(deck, job.preloaded.deck) && restore(sidewalk, job.preloaded.sidewalk) &&
                        restore(shoulder, job.preloaded.shoulder) && restore(paint, job.preloaded.paint))
                    {
                        job.preloaded.valid = true;
                        if (any_recooked)
                        {
                            recooked_count.fetch_add(1, memory_order_relaxed);
                            auto encode = [](const shared_ptr<Mesh>& mesh) { return mesh ? mesh->SerializePrepared() : vector<uint8_t>{}; };
                            const auto d = encode(job.preloaded.deck), sw = encode(job.preloaded.sidewalk),
                                sh = encode(job.preloaded.shoulder), p = encode(job.preloaded.paint);
                            if (!d.empty() && (!job.preloaded.sidewalk || !sw.empty()) &&
                                (!job.preloaded.shoulder || !sh.empty()) && (!job.preloaded.paint || !p.empty()))
                                generated_cache::Save(job.prepared_path, job.prepared_key, d, sw, sh, p);
                        }
                        if (job.preloaded.deck) { job.preloaded.deck->SetObjectName("spline_mesh"); job.preloaded.deck->CreateGpuBuffers(); }
                        if (job.preloaded.sidewalk) job.preloaded.sidewalk->CreateGpuBuffers();
                        if (job.preloaded.shoulder) job.preloaded.shoulder->CreateGpuBuffers();
                        if (job.preloaded.paint) job.preloaded.paint->CreateGpuBuffers();
                    }
                    else
                    {
                        job.preloaded = {};
                    }
                }
            }, static_cast<uint32_t>(jobs.size()));
            const float decode_ms = batch_timer.GetElapsedTimeMs();
            bool need_layered_materials = false;
            for (Spline* s : batch)
            {
                if (s->m_mesh_enabled && s->m_profile == SplineProfile::Road && road_surface::Enabled(s->m_entity_ptr))
                {
                    need_layered_materials = true;
                    break;
                }
            }
            if (need_layered_materials)
            {
                ThreadPool::ParallelLoop([](uint32_t begin, uint32_t end)
                {
                    for (uint32_t layer = begin; layer < end; ++layer)
                    {
                        if (auto mat = road_surface::MaterialFor(static_cast<int>(layer)))
                        {
                            mat->PrepareForGpu();
                        }
                    }
                }, 3u);
            }
            for (size_t i = 0; i < batch.size(); ++i)
            {
                Spline* s = batch[i];
                if (!s->m_mesh_enabled) continue;
                s->GenerateMesh(s->m_junction_frames, jobs[i].valid_input ? jobs[i].profile_points : s->GetProfilePoints(), false,
                    jobs[i].preloaded.valid ? &jobs[i].preloaded : nullptr);
                s->SnapshotState();
            }
            SP_LOG_INFO("Road meshes batch (%zu roads, %u upgraded): decode %.2f ms, attach %.2f ms",
                batch.size(), recooked_count.load(), decode_ms, batch_timer.GetElapsedTimeMs() - decode_ms);
            return;
        }

        while (!pending_road_uploads.empty())
        {
            Spline* spline = *pending_road_uploads.begin();
            pending_road_uploads.erase(spline);
            if (spline->m_mesh_enabled)
            {
                spline->GenerateMesh(spline->m_junction_frames, spline->GetProfilePoints(), false);
                spline->SnapshotState();
            }
            if (timer.GetElapsedTimeMs() >= budget_ms) return;
        }
    }

    void Spline::GenerateRoadMesh()
    {
        GenerateRoadMeshWithFrames(nullptr);
    }

    void Spline::GenerateRoadMeshWithFrames(const vector<SplineFrame>* preloaded_frames)
    {
        m_needs_road_regeneration = false;
        // Cache standalone terrain roads against their authored inputs and the actual terrain surface.
        // Attached paths still evaluate their source live, since their source can be edited independently.
        const bool cache_frames = !IsAttached() && (!m_conform_to_terrain || m_pending_surface_hash != 0);
        const uint64_t frame_key = ComputeFrameCacheHash();
        const auto frame_path = generated_cache::Path(World::GetResourceDirectory(), "road_frames", frame_key);
        vector<SplineFrame> frames;
        if (preloaded_frames && preloaded_frames->size() >= 2)
        {
            frames = *preloaded_frames;
        }
        else if (!cache_frames || !generated_cache::Load(frame_path, frame_key, frames) || frames.size() < 2)
        {
            frames = SampleFrames(m_resolution);
            if (cache_frames && frames.size() >= 2) generated_cache::Save(frame_path, frame_key, frames);
        }
        m_sampled_surface_hash = cache_frames ? frame_key : 0;
        m_pending_surface_hash = 0;
        m_sidewalk_ramp_t = frames.empty() ? 0.001f : 5.0f / max(frames.back().distance, 1.0f);
        if (frames.size() < 2)
        {
            SP_LOG_WARNING("need at least 2 sampled frames to generate a mesh");
            return;
        }

        // preserve the user-assigned material before clearing the old mesh
        if (m_saved_material_name.empty() && m_entity_ptr)
        {
            if (Render* render = m_entity_ptr->GetComponent<Render>())
            {
                if (Material* material = render->GetMaterial())
                {
                    m_saved_material_name = material->GetObjectName();
                }
            }
        }

        // clean up any previous mesh
        ClearRoadMesh();

        // Raw, independently graded frames are immutable inputs to the shared junction pass.
        if (m_profile == SplineProfile::Road && !IsAttached() && GetRoadNodeSignature() != 0)
        {
            m_base_road_frames = frames;
            road_network_members.insert(this);
            road_junctions_dirty = true;
            ++road_network_revision;
            m_carve_entity_id = m_entity_ptr->GetObjectId();
            if (Terrain* terrain = Terrain::FindActive())
                terrain->MarkSplinePropCarvesDirty(m_carve_entity_id);
            // Publish only the final junction-adjusted deck to terrain and collision.
            // Loading also waits for the shared solve. Uploading a provisional
            // island deck duplicates hundreds of kilometres of geometry in the
            // append-only buffers, including all four-lane paint ribbons.
            return;
        }

        // resolve the profile and extrude it along the spline
        vector<Vector2> profile_points = GetProfilePoints();
        bool close_profile             = IsProfileClosed();
        FitEmbankments(frames);
        GenerateMesh(frames, profile_points, close_profile);

        CacheCarveSamples(frames);

        const uint64_t id = m_entity_ptr ? m_entity_ptr->GetObjectId() : 0;
        if (id != 0)
        {
            m_carve_entity_id = id;
        }

        if (Terrain* terrain = Terrain::FindActive())
        {
            terrain->MarkSplinePropCarvesDirty(id);
            terrain->MarkSplineHeightCarvesDirty(id);
        }
    }

    bool Spline::CarvesTerrain() const
    {
        return m_mesh_enabled && m_profile == SplineProfile::Road
            && GetCarveTerrain() && (m_conform_to_terrain || !IsAttached());
    }

    void Spline::CacheCarveSamples(const vector<SplineFrame>& frames)
    {
        m_carve_samples.clear();

        if (!CarvesTerrain() || frames.size() < 2 || !m_entity_ptr)
        {
            return;
        }

        const Matrix world_matrix = m_entity_ptr->GetMatrix();
        const bool width_varies   = (m_road_width_end != m_road_width);

        m_carve_samples.reserve(frames.size());
        for (const SplineFrame& frame : frames)
        {
            const float width = width_varies
                                ? (m_road_width + (m_road_width_end - m_road_width) * frame.t)
                                : m_road_width;

            SplineCarveSample sample;
            sample.position   = world_matrix * frame.position;
            sample.half_width = width * 0.5f + GetSidewalkWidthAt(frame.t);
            m_carve_samples.push_back(sample);
        }
    }

    void Spline::KeepRenderSettings()
    {
        Render* render = m_entity_ptr ? m_entity_ptr->GetComponent<Render>() : nullptr;
        if (render) m_saved_render = {true, render->GetFlags(), render->GetMaxRenderDistance(), render->GetMaxShadowDistance()};
    }

    void Spline::ClearRoadMesh(bool clear_sidewalk)
    {
        if (clear_sidewalk && m_entity_ptr)
        {
            for (const char* name:{"spline_sidewalk","spline_road_paint","spline_road_shoulder"})
            if (Entity* sidewalk = m_entity_ptr->GetChildByName(name))
            {
                sidewalk->RemoveComponent<Physics>();
                sidewalk->RemoveComponent<Render>();
            }
        }
        if (!m_base_road_frames.empty()) road_junctions_dirty = true;
        road_network_members.erase(this);
        m_base_road_frames.clear();
        m_generated_road_frames.clear();
        ++m_road_frames_revision;
        ++road_network_revision;
        m_racing_lines.clear();
        m_junction_frames.clear();
        m_junction_segments.clear();
        m_junction_patches.clear();
        if (m_mesh)
        {
            // preserve the current material so it can be restored on next regeneration
            if (m_saved_material_name.empty() && m_entity_ptr)
            {
                if (Render* render = m_entity_ptr->GetComponent<Render>())
                {
                    if (Material* material = render->GetMaterial())
                    {
                        m_saved_material_name = material->GetObjectName();
                    }
                }
            }

            // remove the render and physics components to avoid dangling mesh pointers
            if (m_entity_ptr)
            {
                KeepRenderSettings();
                m_entity_ptr->RemoveComponent<Physics>();
                m_entity_ptr->RemoveComponent<Render>();
            }

            m_mesh.reset();
        }

        if (!m_mesh_enabled)
        {
            m_carve_samples.clear();

            if (Terrain* terrain = Terrain::FindActive())
            {
                const uint64_t id = m_entity_ptr ? m_entity_ptr->GetObjectId() : 0;
                terrain->MarkSplinePropCarvesDirty(id);
                terrain->MarkSplineHeightCarvesDirty(id);
            }
        }
    }

    void Spline::SpawnInstances()
    {
        if (!m_entity_ptr)
        {
            return;
        }

        // clear any existing instances first
        ClearInstances();

        // sample dense frames in this entity local space (works for standalone and attached splines)
        vector<SplineFrame> frames = SampleFrames(m_resolution * 4);
        if (frames.size() < 2)
        {
            SP_LOG_WARNING("need at least 2 sampled frames to spawn instances");
            return;
        }

        float spline_length = frames.back().distance;
        if (spline_length < m_instance_spacing)
        {
            SP_LOG_WARNING("spline is shorter than instance spacing");
            return;
        }

        // resolve template entity (optional)
        Entity* template_entity = nullptr;
        if (m_instance_template_id != 0)
        {
            template_entity = World::GetEntityById(m_instance_template_id);
            if (template_entity == m_entity_ptr)
            {
                SP_LOG_WARNING("instance template cannot be the spline entity itself");
                template_entity = nullptr;
            }
        }

        // sides: -1 = left, +1 = right (along the spline's right vector)
        // lateral_offset = 0 + mirror = false keeps the legacy behavior of one centerline instance
        vector<int> sides;
        if (m_instance_mirror)
        {
            sides.push_back(+1);
            sides.push_back(-1);
        }
        else
        {
            sides.push_back(+1);
        }

        const Matrix instance_world_matrix   = m_entity_ptr->GetMatrix();
        const Matrix instance_inverse_matrix = instance_world_matrix.Inverted();
        GroundQuery instance_ground          = make_ground_query(m_entity_ptr);

        float next_spawn_distance = 0.0f;
        uint32_t spawned          = 0;

        for (uint32_t i = 0; i < frames.size(); i++)
        {
            const SplineFrame& frame = frames[i];

            if (frame.distance < next_spawn_distance)
            {
                continue;
            }

            Vector3 position = frame.position;
            Vector3 tangent  = frame.tangent;

            // horizontal-only right vector keeps instances upright on tilted segments
            Vector3 horiz_tangent = Vector3(tangent.x, 0.0f, tangent.z);
            if (horiz_tangent.LengthSquared() < 1e-6f)
            {
                horiz_tangent = tangent;
            }
            horiz_tangent.Normalize();
            Vector3 right = horiz_tangent.Cross(Vector3::Up);
            right.Normalize();

            for (int side : sides)
            {
                Entity* instance = nullptr;
                if (template_entity)
                {
                    instance = template_entity->Clone();
                }
                else
                {
                    instance = World::CreateEntity();
                    Render* render = instance->AddComponent<Render>();
                    render->SetMesh(MeshType::Cylinder);
                    render->SetDefaultMaterial();
                }

                instance->SetObjectName(prefix_instance + to_string(spawned));
                instance->SetParent(m_entity_ptr);
                instance->SetTransient(true);

                // base position + lateral offset + optional random jitter
                Vector3 final_position = position + right * (m_instance_lateral_offset * static_cast<float>(side));
                if (m_instance_random_offset > 0.0f)
                {
                    float jitter   = math::random<float>(-m_instance_random_offset, m_instance_random_offset);
                    final_position = final_position + right * jitter;
                }

                instance->SetPositionLocal(final_position);

                // rotation: face inward overrides align-to-spline; optional random yaw on top
                Quaternion rotation = Quaternion::Identity;
                if (m_instance_face_inward)
                {
                    // for attached fences face the source centerline, otherwise mirror around own tangent
                    Vector3 face_dir = right * static_cast<float>(-side);
                    if (IsAttached())
                    {
                        if (m_attach_mode == SplineAttachMode::LeftEdge || m_attach_mode == SplineAttachMode::LeftOuter)
                        {
                            face_dir = right;
                        }
                        else if (m_attach_mode == SplineAttachMode::RightEdge || m_attach_mode == SplineAttachMode::RightOuter)
                        {
                            face_dir = right * -1.0f;
                        }
                    }
                    if (face_dir.LengthSquared() > 0.0f)
                    {
                        rotation = Quaternion::FromLookRotation(face_dir, Vector3::Up);
                    }
                }
                else if (m_align_instances_to_spline)
                {
                    rotation = Quaternion::FromLookRotation(tangent, Vector3::Up);
                }
                if (m_instance_random_yaw > 0.0f)
                {
                    float yaw = math::random<float>(-m_instance_random_yaw, m_instance_random_yaw);
                    rotation  = rotation * Quaternion::FromAxisAngle(Vector3::Up, yaw * math::deg_to_rad);
                }
                instance->SetRotationLocal(rotation);

                // random scale
                if (m_instance_random_scale_min != 1.0f || m_instance_random_scale_max != 1.0f)
                {
                    float scale = math::random<float>(m_instance_random_scale_min, m_instance_random_scale_max);
                    instance->SetScaleLocal(Vector3(scale, scale, scale));
                }

                // the lateral offset moves the instance off the centerline, so it needs its own ground
                // sample, and it has to rest on its base rather than on whatever the pivot happens to be
                if (m_conform_to_terrain)
                {
                    Vector3 world_position = instance_world_matrix * final_position;
                    float ground_height    = 0.0f;
                    if (sample_ground_height(
                        world_position.x,
                        world_position.z,
                        instance_ground,
                        ground_height
                    ))
                    {
                        world_position.y = ground_height + applied_terrain_offset(m_terrain_offset) + pivot_to_bottom(instance);
                        final_position   = instance_inverse_matrix * world_position;
                        instance->SetPositionLocal(final_position);
                    }
                }

                spawned++;
            }

            next_spawn_distance += m_instance_spacing;
        }

        SP_LOG_INFO("spawned %u instances along spline (%.1f m, spacing %.1f m)", spawned, spline_length, m_instance_spacing);
    }

    bool Spline::HasSpawnedInstances() const
    {
        if (!m_entity_ptr)
        {
            return false;
        }

        const uint32_t child_count = m_entity_ptr->GetChildrenCount();
        for (uint32_t i = 0; i < child_count; i++)
        {
            if (Entity* child = m_entity_ptr->GetChildByIndex(i))
            {
                if (child->GetObjectName().find(prefix_instance) == 0)
                {
                    return true;
                }
            }
        }

        return false;
    }

    void Spline::ClearInstances()
    {
        if (!m_entity_ptr)
        {
            return;
        }

        // collect instance children (iterate in reverse to safely remove)
        vector<Entity*> instances_to_remove;
        uint32_t child_count = m_entity_ptr->GetChildrenCount();
        for (uint32_t i = 0; i < child_count; i++)
        {
            if (Entity* child = m_entity_ptr->GetChildByIndex(i))
            {
                if (child->GetObjectName().find(prefix_instance) == 0)
                {
                    instances_to_remove.push_back(child);
                }
            }
        }

        for (Entity* instance : instances_to_remove)
        {
            World::RemoveEntity(instance);
        }
    }

    vector<Vector3> Spline::GetControlPoints() const
    {
        vector<Vector3> points;

        if (!m_entity_ptr)
        {
            return points;
        }

        const vector<Entity*> children = m_entity_ptr->GetChildren();
        points.reserve(children.size());

        for (Entity* child : children)
        {
            if (child)
            {
                // only include control point children, not instances
                if (child->GetObjectName().find(prefix_control_point) == 0)
                {
                    points.push_back(child->GetPosition());
                }
            }
        }

        return points;
    }

    Vector3 Spline::GetEditorHandlePosition(Entity* entity)
    {
        if (!entity)
        {
            return Vector3::Zero;
        }

        Entity* parent = entity->GetParent();
        Spline* spline = parent ? parent->GetComponent<Spline>() : nullptr;
        if (!spline || !spline->GetConformToTerrain() || spline->IsAttached())
        {
            return entity->GetPosition();
        }

        if (entity->GetObjectName().find(prefix_control_point) != 0)
        {
            return entity->GetPosition();
        }

        vector<Entity*> points;
        const uint32_t child_count = parent->GetChildrenCount();
        points.reserve(child_count);
        size_t index = 0;
        bool found = false;
        for (uint32_t i = 0; i < child_count; i++)
        {
            Entity* child = parent->GetChildByIndex(i);
            if (!child || child->GetObjectName().find(prefix_control_point) != 0)
            {
                continue;
            }

            if (child == entity)
            {
                index = points.size();
                found = true;
            }
            points.push_back(child);
        }

        if (!found || points.empty())
        {
            return entity->GetPosition();
        }

        Vector3 world = entity->GetPosition();
        Vector3 right = Vector3::Right;
        const Vector3 prev = (index > 0) ? points[index - 1]->GetPosition() : world;
        const Vector3 next = (index + 1 < points.size()) ? points[index + 1]->GetPosition() : world;
        Vector3 tangent(next.x - prev.x, 0.0f, next.z - prev.z);
        if (tangent.LengthSquared() > 1e-8f)
        {
            tangent.Normalize();
            right = Vector3(-tangent.z, 0.0f, tangent.x);
        }

        world.y = snapped_control_point_y(
            world,
            right,
            spline_half_extent(spline),
            spline->GetTerrainOffset(),
            make_ground_query(parent)
        );

        return world;
    }

    void Spline::RefreshHandlePositions()
    {
        m_handle_positions.clear();
        if (!m_entity_ptr)
        {
            return;
        }

        vector<Entity*> points;
        const uint32_t child_count = m_entity_ptr->GetChildrenCount();
        points.reserve(child_count);
        for (uint32_t i = 0; i < child_count; i++)
        {
            Entity* child = m_entity_ptr->GetChildByIndex(i);
            if (child && child->GetObjectName().find(prefix_control_point) == 0)
            {
                points.push_back(child);
            }
        }

        m_handle_positions.reserve(points.size());
        const bool snap = m_conform_to_terrain && !IsAttached();
        if (!snap)
        {
            for (Entity* point : points)
            {
                m_handle_positions.push_back(point->GetPosition());
            }
            return;
        }

        const GroundQuery query = make_ground_query(m_entity_ptr);
        const float half_extent = spline_half_extent(this);
        for (size_t index = 0; index < points.size(); index++)
        {
            Vector3 world      = points[index]->GetPosition();
            const Vector3 prev = (index > 0) ? points[index - 1]->GetPosition() : world;
            const Vector3 next = (index + 1 < points.size()) ? points[index + 1]->GetPosition() : world;

            Vector3 right = Vector3::Right;
            Vector3 tangent(next.x - prev.x, 0.0f, next.z - prev.z);
            if (tangent.LengthSquared() > 1e-8f)
            {
                tangent.Normalize();
                right = Vector3(-tangent.z, 0.0f, tangent.x);
            }

            world.y = snapped_control_point_y(world, right, half_extent, m_terrain_offset, query);
            m_handle_positions.push_back(world);
        }
    }

    vector<Vector3> Spline::GetControlPointsLocal(uint64_t* road_nodes) const
    {
        vector<Vector3> points;
        generated_cache::Hash node_hash;
        if (road_nodes) *road_nodes = 0;

        if (!m_entity_ptr)
        {
            return points;
        }

        const lock_guard cache_lock(m_control_cache_mutex);
        const uint64_t child_revision = m_entity_ptr->GetChildDataRevision();
        const uint64_t identity_revision = SpartanObject::GetIdentityRevision();
        if (m_control_child_revision == child_revision && m_control_identity_revision == identity_revision)
        {
            if (road_nodes) *road_nodes = m_control_road_nodes;
            return m_control_points_cache;
        }
        uint64_t node_signature = 0;
        const vector<Entity*> children = m_entity_ptr->GetChildren();
        points.reserve(children.size());

        for (Entity* child : children)
        {
            if (child)
            {
                // only include control point children, not instances
                if (child->GetObjectName().find(prefix_control_point) == 0)
                {
                    points.push_back(child->GetPositionLocal());
                    {
                        for (const string& tag : child->GetTags())
                            if (tag.find("road_node_") == 0)
                            {
                                // Detect the same ID/tag edits without formatting and
                                // allocating a decimal string for every node each frame.
                                node_hash.Add(child->GetObjectId());
                                node_hash.Add(tag);
                                node_signature = node_hash.value;
                            }
                    }
                }
            }
        }

        m_control_child_revision = child_revision;
        m_control_identity_revision = identity_revision;
        m_control_road_nodes = node_signature;
        m_control_points_cache = points;
        if (road_nodes) *road_nodes = node_signature;
        return points;
    }

    vector<Vector2> Spline::GetProfilePoints() const
    {
        return GetProfilePointsForWidth(m_road_width);
    }

    float Spline::GetSidewalkWidthAt(float t) const
    {
        if (!m_sidewalk_enabled || m_profile != SplineProfile::Road) return 0.0f;
        if (m_sidewalk_ranges.empty()) return max(0.0f, m_sidewalk_width);
        float coverage = 0.0f;
        const float ramp = max(m_sidewalk_ramp_t, 0.000001f);
        for (const Vector2& range : m_sidewalk_ranges)
        {
            if (t < range.x || t > range.y) continue;
            const float enter = range.x == 0.0f ? 1.0f : (t - range.x) / ramp;
            const float leave = range.y == 1.0f ? 1.0f : (range.y - t) / ramp;
            coverage = max(coverage, clamp(min(enter, leave), 0.0f, 1.0f));
        }
        return max(0.0f, m_sidewalk_width) * coverage;
    }

    vector<Vector2> Spline::GetProfilePointsForWidth(float width) const
    {
        vector<Vector2> profile;
        float half_width     = width * 0.5f;
        float half_thickness = m_thickness * 0.5f;

        switch (m_profile)
        {
        case SplineProfile::Road:
            if (m_sidewalk_enabled)
            {
                // left sidewalk outer -> curb drop -> road -> curb rise -> right sidewalk outer
                float outer_left  = -(half_width + m_sidewalk_width);
                float outer_right =  (half_width + m_sidewalk_width);
                profile.emplace_back(outer_left,   m_curb_height);
                profile.emplace_back(-half_width,  m_curb_height);
                profile.emplace_back(-half_width,  0.0f);
                profile.emplace_back( half_width,  0.0f);
                profile.emplace_back( half_width,  m_curb_height);
                profile.emplace_back(outer_right,  m_curb_height);
            }
            else
            {
                // Wide graded surfaces can exceed PhysX's triangle size limit. Keep
                // the same strip count at both ends of a tapered road.
                const float max_width = max(m_road_width, m_road_width_end);
                const uint32_t strips = static_cast<uint32_t>(ceilf(clamp(max_width / 64.0f, 1.0f, 256.0f)));
                profile.emplace_back(-half_width, 0.0f);
                for (uint32_t i = 1; i < strips; ++i)
                {
                    profile.emplace_back(-half_width + width * (static_cast<float>(i) / strips), 0.0f);
                }
                profile.emplace_back( half_width, 0.0f);
            }
            break;

        case SplineProfile::Wall:
            profile.emplace_back(-half_thickness, 0.0f);
            profile.emplace_back(-half_thickness, m_height);
            profile.emplace_back( half_thickness, m_height);
            profile.emplace_back( half_thickness, 0.0f);
            break;

        case SplineProfile::Tube:
        {
            uint32_t sides = max(3u, m_tube_sides);
            for (uint32_t i = 0; i < sides; i++)
            {
                float angle = (static_cast<float>(i) / static_cast<float>(sides)) * 2.0f * pi;
                float x     = cosf(angle) * half_width;
                float y     = sinf(angle) * half_width;
                profile.emplace_back(x, y);
            }
            break;
        }

        case SplineProfile::Fence:
            profile.emplace_back(-half_thickness, 0.0f);
            profile.emplace_back(-half_thickness, m_height);
            profile.emplace_back( half_thickness, m_height);
            profile.emplace_back( half_thickness, 0.0f);
            break;

        case SplineProfile::Channel:
            profile.emplace_back(-half_width, m_height);
            profile.emplace_back(-half_width, 0.0f);
            profile.emplace_back( half_width, 0.0f);
            profile.emplace_back( half_width, m_height);
            break;

        default:
            profile.emplace_back(-half_width, 0.0f);
            profile.emplace_back( half_width, 0.0f);
            break;
        }

        return profile;
    }

    bool Spline::UsesEmbankment() const
    {
        return m_embankment_enabled
            && m_conform_to_terrain
            && !IsAttached()
            && m_profile == SplineProfile::Road
            && m_embankment_max_height > 0.0f;
    }

    vector<Vector2> Spline::GetProfileForFrame(float width, float fill_left, float fill_right) const
    {
        vector<Vector2> profile = GetProfilePointsForWidth(width);
        if (!UsesEmbankment() || profile.size() < 2)
        {
            return profile;
        }

        // never let the skirt collapse onto the deck edge, that would emit degenerate triangles
        const float min_depth = applied_terrain_offset(m_terrain_offset);
        const float max_depth = max({ m_embankment_max_height, min_depth, river_bank_depth });

        // past a certain height an earth bank stops being believable, the deck becomes a viaduct edge
        const float depth_left  = clamp(fill_left,  min_depth, max_depth);
        const float depth_right = clamp(fill_right, min_depth, max_depth);

        const float angle    = clamp(m_embankment_slope_degrees, 5.0f, 89.0f) * deg_to_rad;
        const float run_rate = 1.0f / tanf(angle);

        const Vector2 outer_left  = profile.front();
        const Vector2 outer_right = profile.back();

        profile.insert(profile.begin(), Vector2(outer_left.x - depth_left * run_rate, -depth_left));
        profile.emplace_back(outer_right.x + depth_right * run_rate, -depth_right);

        return profile;
    }

    bool Spline::IsProfileClosed() const
    {
        return m_profile == SplineProfile::Tube;
    }

    // keep splitting sample intervals whose midpoint drifts from the ground until every chord fits
    template<typename GroundAt>
    static void refine_conform_samples(vector<float>& sample_ts, const GroundAt& ground_at_t)
    {
        const float tolerance      = conform_sag;
        const uint32_t pass_count  = 6;
        const size_t sample_budget = 8192;

        for (uint32_t pass = 0; pass < pass_count && sample_ts.size() < sample_budget; pass++)
        {
            vector<float> refined;
            refined.reserve(sample_ts.size() * 2);

            bool inserted = false;
            for (size_t i = 0; i + 1 < sample_ts.size(); i++)
            {
                refined.push_back(sample_ts[i]);

                const float t_mid = (sample_ts[i] + sample_ts[i + 1]) * 0.5f;

                float height_a   = 0.0f;
                float height_b   = 0.0f;
                float height_mid = 0.0f;
                if (!ground_at_t(sample_ts[i], height_a) ||
                    !ground_at_t(sample_ts[i + 1], height_b) ||
                    !ground_at_t(t_mid, height_mid))
                {
                    continue;
                }

                if (fabsf(height_mid - (height_a + height_b) * 0.5f) > tolerance)
                {
                    refined.push_back(t_mid);
                    inserted = true;
                }
            }

            refined.push_back(sample_ts.back());
            sample_ts = move(refined);

            if (!inserted)
            {
                break;
            }
        }
    }

    vector<SplineFrame> Spline::SampleFrames(uint32_t samples_per_span) const
    {
        vector<SplineFrame> frames;

        // attached path: sample the source spline and offset by the chosen edge
        if (IsAttached() && m_source_spline_entity)
        {
            return SampleAttachedFrames(samples_per_span);
        }

        // standalone path: walk own control points
        vector<Vector3> spline_points = GetControlPointsLocal();
        if (spline_points.size() < 2)
        {
            return frames;
        }

        uint32_t span_count    = m_closed_loop ? static_cast<uint32_t>(spline_points.size()) : static_cast<uint32_t>(spline_points.size()) - 1;
        uint32_t total_samples = span_count * samples_per_span;
        if (total_samples < 1)
        {
            total_samples = 1;
        }

        Matrix world_matrix   = m_entity_ptr ? m_entity_ptr->GetMatrix() : Matrix::Identity;
        Matrix inverse_matrix = world_matrix.Inverted();

        // direction transforms, the matrices carry translation so the origin has to be subtracted
        const Vector3 world_origin   = world_matrix * Vector3::Zero;
        const Vector3 inverse_origin = inverse_matrix * Vector3::Zero;
        GroundQuery ground_query     = make_ground_query(m_entity_ptr);

        // parametric positions to sample, uniform to start with
        vector<float> sample_ts;
        sample_ts.reserve(total_samples + 1);
        for (uint32_t i = 0; i <= total_samples; i++)
        {
            sample_ts.push_back(static_cast<float>(i) / static_cast<float>(total_samples));
        }

        // how far a chord between two samples is allowed to drift from the ground, the surface
        // is lifted by the same amount later so the remaining sag cannot break through
        // the surface is linear between samples, so a straight chord over a ridge ends up buried,
        // keep splitting segments whose midpoint drifts from the ground until they all fit
        if (m_conform_to_terrain)
        {
            refine_conform_samples(sample_ts, [this, &spline_points, &world_matrix, &ground_query](float t, float& height_out)
            {
                const Vector3 world_pos = world_matrix * EvaluatePoint(spline_points, t);
                return sample_ground_height(world_pos.x, world_pos.z, ground_query, height_out);
            });
        }

        if (m_conform_to_terrain && m_grade_limit_enabled)
        {
            // Include quarter points: a curve can double back with a short endpoint chord.
            for (uint32_t pass = 0; pass < 16; ++pass)
            {
                vector<float> refined;
                bool inserted = false;
                for (size_t i = 0; i + 1 < sample_ts.size(); ++i)
                {
                    const float a = sample_ts[i], b = sample_ts[i + 1];
                    refined.push_back(a);
                    Vector3 previous = world_matrix * EvaluatePoint(spline_points, a);
                    float length = 0.0f;
                    for (uint32_t j = 1; j <= 4; ++j)
                    {
                        const Vector3 current = world_matrix * EvaluatePoint(spline_points, a + (b - a) * j * 0.25f);
                        const Vector3 delta = current - previous;
                        length += sqrtf(delta.x * delta.x + delta.z * delta.z);
                        previous = current;
                    }
                    if (length > road_vertical_profile::max_sample_spacing)
                    {
                        refined.push_back((a + b) * 0.5f);
                        inserted = true;
                    }
                }
                refined.push_back(sample_ts.back());
                sample_ts = move(refined);
                if (!inserted) break;
            }
        }

        // half of the widest part of the cross section, the edges have to clear the ground too
        const float half_extent = spline_half_extent(this);

        const size_t sample_count = sample_ts.size();
        vector<Vector3> positions(sample_count);
        vector<Vector3> rights(sample_count);

        // world space bookkeeping used by the grade limiter and the embankment skirt
        vector<Vector3> world_positions(sample_count);
        vector<float> ground_heights(sample_count, 0.0f);
        vector<float> edge_ground_left(sample_count, 0.0f);
        vector<float> edge_ground_right(sample_count, 0.0f);
        bool ground_valid = m_conform_to_terrain;

        // first pass, place every sample, keep the deck level and lift it off the ground
        for (size_t i = 0; i < sample_count; i++)
        {
            const float t = sample_ts[i];

            Vector3 position = EvaluatePoint(spline_points, t);
            Vector3 tangent  = EvaluateTangent(spline_points, t);
            if (tangent.LengthSquared() < 1e-12f)
            {
                tangent = Vector3::Forward;
            }
            tangent.Normalize();

            Vector3 up = Vector3::Up;
            if (abs(tangent.Dot(Vector3::Up)) > 0.99f)
            {
                up = Vector3::Forward;
            }

            Vector3 right = tangent.Cross(up);
            right.Normalize();

            if (m_conform_to_terrain)
            {
                Vector3 world_pos   = world_matrix * position;
                Vector3 world_right = (world_matrix * right) - world_origin;
                world_right.y       = 0.0f;
                if (world_right.LengthSquared() < 1e-6f)
                {
                    world_right = Vector3::Right;
                }
                world_right.Normalize();

                // the edges get their own ground so the skirt lands on the real surface rather than
                // on the highest point across the cross-section that the deck was lifted to
                edge_ground_left[i]  = world_pos.y;
                edge_ground_right[i] = world_pos.y;

                float base = 0.0f;
                if (sample_deck_height(
                    world_pos,
                    world_right,
                    half_extent,
                    ground_query,
                    base,
                    &edge_ground_left[i],
                    &edge_ground_right[i]
                ))
                {
                    // the chord between two samples may sag by up to the refinement tolerance
                    world_pos.y = base + applied_terrain_offset(m_terrain_offset) + conform_sag;

                    position = inverse_matrix * world_pos;
                    right    = (inverse_matrix * world_right) - inverse_origin;
                    if (right.LengthSquared() < 1e-6f)
                    {
                        right = tangent.Cross(Vector3::Up);
                    }
                    right.Normalize();

                    ground_heights[i] = base;
                }
                else
                {
                    ground_valid = false;
                }

                world_positions[i] = world_pos;
            }

            positions[i] = position;
            rights[i]    = right;
        }

        // rebuild the elevation profile so a car can actually drive it
        if (ground_valid && m_grade_limit_enabled && sample_count >= 3)
        {
            // grade is rise over horizontal run, so the spans ignore height
            vector<float> spans(sample_count - 1);
            for (size_t i = 0; i + 1 < sample_count; i++)
            {
                const Vector3 delta = world_positions[i + 1] - world_positions[i];
                spans[i]            = max(sqrtf(delta.x * delta.x + delta.z * delta.z), 1e-3f);
            }

            vector<float> deck_heights(sample_count);
            for (size_t i = 0; i < sample_count; i++)
            {
                deck_heights[i] = world_positions[i].y;
            }

            const float slope = tanf(clamp(m_max_grade_degrees, 0.5f, 80.0f) * deg_to_rad);
            apply_grade_limit(
                deck_heights,
                ground_heights,
                spans,
                slope,
                max(m_max_cut, 0.0f),
                m_grade_smoothing,
                max(m_smoothing_length, 0.0f),
                m_closed_loop
            );

            for (size_t i = 0; i < sample_count; i++)
            {
                world_positions[i].y = deck_heights[i];
                positions[i]         = inverse_matrix * world_positions[i];
            }
        }

        // second pass, tangents come from the conformed positions so the frames follow the real slope
        frames.reserve(sample_count);

        float accumulated_distance = 0.0f;

        for (size_t i = 0; i < sample_count; i++)
        {
            const size_t i_prev = (i == 0) ? (m_closed_loop ? sample_count - 2 : 0) : i - 1;
            const size_t i_next = (i + 1 < sample_count) ? i + 1 : (m_closed_loop ? 1 : i);

            Vector3 tangent = positions[i_next] - positions[i_prev];
            if (tangent.LengthSquared() < 1e-12f)
            {
                tangent = EvaluateTangent(spline_points, sample_ts[i]);
            }
            if (tangent.LengthSquared() < 1e-12f)
            {
                tangent = Vector3::Forward;
            }
            tangent.Normalize();

            // keep the deck level, only pitch along the path
            Vector3 world_right = (world_matrix * rights[i]) - world_origin;
            world_right.y = 0.0f;
            if (world_right.LengthSquared() < 1e-6f)
            {
                Vector3 world_tan = (world_matrix * tangent) - world_origin;
                world_right = Vector3(world_tan.z, 0.0f, -world_tan.x);
            }
            if (world_right.LengthSquared() < 1e-6f)
            {
                world_right = Vector3::Right;
            }
            world_right.Normalize();

            Vector3 right = (inverse_matrix * world_right) - inverse_origin;
            right.Normalize();

            Vector3 up = right.Cross(tangent);
            if (up.LengthSquared() < 1e-6f)
            {
                up = Vector3::Up;
            }
            up.Normalize();

            if (i > 0)
            {
                accumulated_distance += positions[i].Distance(positions[i - 1]);
            }

            SplineFrame frame;
            frame.position = positions[i];
            frame.tangent  = tangent;
            frame.right    = right;
            frame.up       = up;
            frame.t        = sample_ts[i];
            frame.distance = accumulated_distance;

            // Initial depth at the pavement. Fit the outer bank after junction grading.
            if (m_conform_to_terrain)
            {
                frame.fill_left  = max(world_positions[i].y - edge_ground_left[i], 0.0f);
                frame.fill_right = max(world_positions[i].y - edge_ground_right[i], 0.0f);
            }

            frames.push_back(frame);
        }

        return frames;
    }

    vector<SplineFrame> Spline::SampleAttachedFrames(uint32_t samples_per_span) const
    {
        vector<SplineFrame> frames;

        Spline* source = m_source_spline_entity->GetComponent<Spline>();
        if (!source) return frames;
        const auto& deck = source->GetRoadFrames();
        const bool use_deck = !m_conform_to_terrain && source->GetProfile() == SplineProfile::Road && deck.size() >= 2;
        const auto controls = use_deck ? vector<Vector3>() : source->GetControlPoints();
        if (!use_deck && controls.size() < 2)
        {
            return frames;
        }

        // determine the side sign for the lateral offset
        float side = 0.0f;
        switch (m_attach_mode)
        {
            case SplineAttachMode::LeftEdge:
            case SplineAttachMode::LeftOuter:  side = -1.0f; break;
            case SplineAttachMode::RightEdge:
            case SplineAttachMode::RightOuter: side = +1.0f; break;
            default:                           side =  0.0f; break;
        }

        // use source resolution unless the user pinned a sample count
        const bool follow_samples = use_deck && !m_attach_sample_count;
        const uint32_t span_count = use_deck ? 0 : static_cast<uint32_t>(controls.size()) - (source->GetClosedLoop() ? 0u : 1u);
        uint32_t total_samples = follow_samples ? static_cast<uint32_t>(deck.size() - 1) :
            (m_attach_sample_count ? m_attach_sample_count : span_count * samples_per_span);
        if (total_samples < 1)
        {
            total_samples = 1;
        }

        Matrix world_inv = m_entity_ptr ? m_entity_ptr->GetMatrix().Inverted() : Matrix::Identity;
        GroundQuery attach_ground = make_ground_query(m_entity_ptr);

        float accumulated_distance = 0.0f;
        Vector3 prev_local_position;

        frames.reserve(total_samples + 1);

        for (uint32_t i = 0; i <= total_samples; i++)
        {
            const float t = follow_samples ? deck[i].t : static_cast<float>(i) / static_cast<float>(total_samples);
            SplineFrame basis;
            if (!use_deck || !sample_attached_deck(source, t, basis, follow_samples ? &deck[i] : nullptr))
            {
                basis.position = source->EvaluatePoint(controls, t);
                basis.tangent = source->EvaluateTangent(controls, t);
                if (basis.tangent.LengthSquared() < 1e-6f) basis.tangent = Vector3::Forward;
                basis.right = basis.tangent.Cross(abs(basis.tangent.Dot(Vector3::Up)) > 0.99f ? Vector3::Forward : Vector3::Up).Normalized();
            }
            const Vector3 world_up = basis.right.Cross(basis.tangent).Normalized();

            // edge offset based on the source road width (interpolated start to end)
            float source_half_width = (source->GetRoadWidth() + (source->GetRoadWidthEnd() - source->GetRoadWidth()) * t) * 0.5f;
            float edge_offset       = 0.0f;
            if (m_attach_mode == SplineAttachMode::LeftEdge || m_attach_mode == SplineAttachMode::RightEdge)
            {
                edge_offset = source_half_width;
            }
            else if (m_attach_mode == SplineAttachMode::LeftOuter || m_attach_mode == SplineAttachMode::RightOuter)
            {
                edge_offset = source_half_width + source->GetSidewalkWidthAt(t);
            }

            // outward push for non centerline modes, plain right shift for centerline
            float lateral = (m_attach_mode == SplineAttachMode::Centerline)
                            ? m_attach_lateral_offset
                            : side * (edge_offset + m_attach_lateral_offset);

            Vector3 offset_world = basis.position + basis.right * lateral + Vector3::Up * m_attach_vertical_offset;

            // the source path is a curve through its control points, it does not know about the ground
            if (m_conform_to_terrain)
            {
                float ground_height = 0.0f;
                if (sample_ground_height(
                    offset_world.x,
                    offset_world.z,
                    attach_ground,
                    ground_height
                ))
                {
                    offset_world.y = ground_height + applied_terrain_offset(m_terrain_offset) + m_attach_vertical_offset;
                }
            }

            // transform position and direction vectors into this entity local space
            Vector3 local_pos = world_inv * offset_world;
            Vector3 local_origin = world_inv * Vector3::Zero;
            Vector3 local_tan   = (world_inv * basis.tangent) - local_origin;
            Vector3 local_right = (world_inv * basis.right) - local_origin;
            Vector3 local_up    = (world_inv * world_up)    - local_origin;

            if (local_tan.LengthSquared() < 1e-6f)
            {
                local_tan   = Vector3::Forward;
            }
            if (local_right.LengthSquared() < 1e-6f)
            {
                local_right = Vector3::Right;
            }
            if (local_up.LengthSquared() < 1e-6f)
            {
                local_up    = Vector3::Up;
            }
            local_tan.Normalize();
            local_right.Normalize();
            local_up.Normalize();

            if (i > 0)
            {
                accumulated_distance += local_pos.Distance(prev_local_position);
            }
            prev_local_position = local_pos;

            SplineFrame frame;
            frame.position = local_pos;
            frame.tangent  = local_tan;
            frame.right    = local_right;
            frame.up       = local_up;
            frame.t        = t;
            frame.distance = accumulated_distance;
            frames.push_back(frame);
        }

        return frames;
    }

    void Spline::SetSourceSplineEntityId(uint64_t id)
    {
        if (m_source_spline_entity_id == id)
        {
            return;
        }

        m_source_spline_entity_id = id;
        m_source_spline_entity    = nullptr;
        ResolveSourceSplineEntity();
    }

    void Spline::ResolveSourceSplineEntity()
    {
        m_source_spline_entity = nullptr;
        if (m_source_spline_entity_id == 0)
        {
            return;
        }

        Entity* candidate = World::GetEntityById(m_source_spline_entity_id);
        if (candidate == m_entity_ptr)
        {
            return;
        }
        m_source_spline_entity = candidate;
    }

    uint64_t Spline::ComputeSourceHash() const
    {
        if (!m_source_spline_entity)
        {
            return 0;
        }

        Spline* source = m_source_spline_entity->GetComponent<Spline>();
        if (!source)
        {
            return 0;
        }

        // fnv-1a style hash mixing the source state that affects derived frames
        uint64_t hash = 1469598103934665603ULL;
        auto mix = [&](uint64_t v)
        {
            hash ^= v;
            hash *= 1099511628211ULL;
        };
        auto mix_f = [&](float f)
        {
            uint32_t bits;
            std::memcpy(&bits, &f, sizeof(bits));
            mix(static_cast<uint64_t>(bits));
        };

        if (!m_conform_to_terrain && source->GetProfile() == SplineProfile::Road)
            mix(source->GetRoadFramesRevision());
        vector<Vector3> points = source->GetControlPoints();
        mix(static_cast<uint64_t>(points.size()));
        for (const Vector3& p : points)
        {
            mix_f(p.x);
            mix_f(p.y);
            mix_f(p.z);
        }

        mix_f(source->GetRoadWidth());
        mix_f(source->GetRoadWidthEnd());
        mix_f(source->GetSidewalkWidth());
        for (const Vector2& range : source->GetSidewalkRanges()) { mix_f(range.x); mix_f(range.y); }
        mix(source->GetSidewalkEnabled() ? 1ULL : 0ULL);
        mix(source->GetClosedLoop()      ? 1ULL : 0ULL);
        mix(static_cast<uint64_t>(source->GetProfile()));
        mix(static_cast<uint64_t>(source->GetResolution()));

        return hash;
    }

    struct Spline::RoadGeometry
    {
        vector<RHI_Vertex_PosTexNorTan> vertices;
        vector<uint32_t> indices;
        vector<RHI_Vertex_PosTexNorTan> sidewalk_vertices;
        vector<uint32_t> sidewalk_indices;
        vector<RHI_Vertex_PosTexNorTan> shoulder_vertices;
        vector<uint32_t> shoulder_indices;
        vector<RHI_Vertex_PosTexNorTan> paint_vertices;
        vector<uint32_t> paint_indices;
    };

    void Spline::ComputeMeshCacheHashes(const vector<SplineFrame>& frames, const vector<Vector2>& profile_points, bool close_profile,
        bool layered_finish, bool embankment, float v_period, uint64_t& geometry_hash, uint64_t& prepared_hash_out) const
    {
        generated_cache::Hash cache_hash;
        cache_hash.Add(uint32_t(3)); // road extrusion, junction skirts and paint generator version
        cache_hash.Add(JunctionUvSnap());
        cache_hash.Add(sizeof(RHI_Vertex_PosTexNorTan));
        if (layered_finish)
        {
            cache_hash.Add(uint32_t(5)); // gravel U starts at the pavement on both sides
            cache_hash.Add(road_surface::asphalt_width);
            cache_hash.Add(road_surface::asphalt_length);
            cache_hash.Add(road_surface::paint_width_metres);
            cache_hash.Add(road_surface::paint_length);
        }
        else cache_hash.Add(1.5f); // preserve existing non-layered geometry cache keys
        cache_hash.Add(frames);
        cache_hash.Add(profile_points);
        cache_hash.Add(close_profile);
        cache_hash.Add(layered_finish);
        cache_hash.Add(embankment);
        cache_hash.Add(m_profile);
        for (float value : {m_road_width, m_road_width_end, m_uv_tiling_u, m_uv_tiling_v,
            m_sidewalk_width, m_curb_height, m_sidewalk_ramp_t, m_terrain_offset,
            m_embankment_max_height, m_embankment_slope_degrees, v_period}) cache_hash.Add(value);
        cache_hash.Add(m_sidewalk_enabled);
        cache_hash.Add(m_sidewalk_ranges);
        cache_hash.Add(static_cast<uint64_t>(m_junction_segments.size()));
        for (uint8_t segment : m_junction_segments) cache_hash.Add(segment);
        cache_hash.Add(static_cast<uint64_t>(m_junction_patches.size()));
        for (const JunctionPatch& patch : m_junction_patches)
        {
            cache_hash.Add(patch.center);
            cache_hash.Add(patch.boundary);
            cache_hash.Add(patch.sidewalk_quads);
            cache_hash.Add(patch.skirt_quads);
        }
        geometry_hash = cache_hash.value;
        auto prepared_hash = cache_hash;
        prepared_hash.Add(uint32_t(2)); // prepared spline format / mesh processing version
        prepared_hash.Add(sizeof(GeometryRange));
        prepared_hash.Add(sizeof(Sb_MeshletBounds));
        prepared_hash_out = prepared_hash.value;
    }

    void Spline::GenerateMesh(const vector<SplineFrame>& frames, const vector<Vector2>& profile_points, bool close_profile,
        const PreloadedRoadMeshes* preloaded)
    {
        if (m_profile == SplineProfile::Road)
        {
            m_generated_road_frames = frames;
            ++m_road_frames_revision;
            ++road_network_revision;
            m_racing_lines.clear();
        }
        if (frames.size() < 2 || profile_points.size() < 2)
        {
            return;
        }

        const bool embankment = UsesEmbankment();
        const bool layered_finish = m_profile==SplineProfile::Road && road_surface::Enabled(m_entity_ptr);


        RoadGeometry geometry;

        // Material tiling happens after vertex decoding. Rebase by a full material repeat.
        float v_period = 1.0f;
        Material* uv_material = nullptr;
        if (Render* render = m_entity_ptr->GetComponent<Render>())
            uv_material = render->GetMaterial();
        if (!uv_material && !m_saved_material_name.empty())
            uv_material = ResourceCache::GetByName<Material>(m_saved_material_name).get();
        if (uv_material)
        {
            Material* material = uv_material;
            {
                const float tiling = fabsf(material->GetProperty(MaterialProperty::TextureTilingY));
                v_period = tiling > 0.0001f ? 1.0f / tiling : 0.0f;
            }
        }

        shared_ptr<Mesh> deck_mesh, sidewalk_mesh, shoulder_mesh, paint_mesh;
        bool prepared_hit = false;
        uint64_t cache_key = 0;
        uint64_t prepared_key = 0;
        filesystem::path cache_path;
        filesystem::path prepared_path;
        if (preloaded && preloaded->valid)
        {
            deck_mesh     = preloaded->deck;
            sidewalk_mesh = preloaded->sidewalk;
            shoulder_mesh = preloaded->shoulder;
            paint_mesh    = preloaded->paint;
            prepared_hit  = deck_mesh != nullptr;
        }
        else
        {
            ComputeMeshCacheHashes(frames, profile_points, close_profile, layered_finish, embankment, v_period, cache_key, prepared_key);
            cache_path = generated_cache::Path(World::GetResourceDirectory(), "roads", cache_key);
            // Cache the completed meshes together, before GPU publication. A hit skips
            // extrusion, welding, meshlet construction and bounds calculation for every layer.
            prepared_path = generated_cache::Path(World::GetResourceDirectory(), "spline_meshes", prepared_key);
            vector<uint8_t> deck, sidewalk, shoulder, paint;
            bool any_recooked = false;
            auto restore = [&](const vector<uint8_t>& bytes, shared_ptr<Mesh>& mesh)
            {
                if (bytes.empty()) return true; // absent optional layer
                mesh = make_shared<Mesh>();
                bool recooked = false;
                const bool ok = mesh->LoadPrepared(bytes, &recooked);
                if (ok && mesh->WeldPreparedVertices()) recooked = true;
                any_recooked |= recooked;
                return ok;
            };
            prepared_hit = generated_cache::Load(prepared_path, prepared_key, deck, sidewalk, shoulder, paint) &&
                !deck.empty() && restore(deck, deck_mesh) && restore(sidewalk, sidewalk_mesh) &&
                restore(shoulder, shoulder_mesh) && restore(paint, paint_mesh);
            if (prepared_hit && any_recooked)
            {
                auto encode = [](const shared_ptr<Mesh>& mesh) { return mesh ? mesh->SerializePrepared() : vector<uint8_t>{}; };
                const auto d = encode(deck_mesh), sw = encode(sidewalk_mesh),
                    sh = encode(shoulder_mesh), p = encode(paint_mesh);
                if (!d.empty() && (!sidewalk_mesh || !sw.empty()) &&
                    (!shoulder_mesh || !sh.empty()) && (!paint_mesh || !p.empty()))
                    generated_cache::Save(prepared_path, prepared_key, d, sw, sh, p);
            }
        }
        if (!prepared_hit && !generated_cache::Load(cache_path, cache_key, geometry.vertices, geometry.indices,
            geometry.sidewalk_vertices, geometry.sidewalk_indices, geometry.shoulder_vertices, geometry.shoulder_indices, geometry.paint_vertices, geometry.paint_indices))
        {
            ExtrudeRoadGeometry(frames, profile_points, close_profile, v_period, geometry);
            AppendJunctionGeometry(geometry);
        }

        if (!prepared_hit)
        {
            auto prepare = [](vector<RHI_Vertex_PosTexNorTan>& points, vector<uint32_t>& triangles)
            {
                shared_ptr<Mesh> mesh;
                if (!triangles.empty())
                {
                    mesh = make_shared<Mesh>();
                    mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessOptimize), false);
                    mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessNormalizeScale), false);
                    mesh->SetFlag(static_cast<uint32_t>(MeshFlags::PostProcessSkipCache), true);
                    mesh->AddGeometry(points, triangles);
                    mesh->WeldPreparedVertices();
                }
                return mesh;
            };
            deck_mesh = prepare(geometry.vertices, geometry.indices);
            sidewalk_mesh = prepare(geometry.sidewalk_vertices, geometry.sidewalk_indices);
            shoulder_mesh = prepare(geometry.shoulder_vertices, geometry.shoulder_indices);
            paint_mesh = prepare(geometry.paint_vertices, geometry.paint_indices);
            auto encode = [](const shared_ptr<Mesh>& mesh) { return mesh ? mesh->SerializePrepared() : vector<uint8_t>{}; };
            const auto deck = encode(deck_mesh), sidewalk = encode(sidewalk_mesh),
                shoulder = encode(shoulder_mesh), paint = encode(paint_mesh);
            // Never record a partially serialized result as an intentionally absent layer.
            if (!deck.empty() && (!sidewalk_mesh || !sidewalk.empty()) &&
                (!shoulder_mesh || !shoulder.empty()) && (!paint_mesh || !paint.empty()))
                generated_cache::Save(prepared_path, prepared_key, deck, sidewalk, shoulder, paint);
        }
        if (!deck_mesh) return;

        float total_length = frames.back().distance;

        if (layered_finish)
        {
            road_surface::SetLayer(m_entity_ptr,"spline_road_paint",paint_mesh,1);
            road_surface::SetLayer(m_entity_ptr,"spline_road_shoulder",shoulder_mesh,2);
        }
        else
        {
            for (const char* name:{"spline_road_paint","spline_road_shoulder"})
                if (Entity* child=m_entity_ptr->GetChildByName(name)) World::RemoveEntity(child);
        }

        AttachSidewalk(sidewalk_mesh);

        // create the mesh
        m_mesh = deck_mesh;
        m_mesh->SetObjectName("spline_mesh");
        m_mesh->CreateGpuBuffers();

        // attach to a render component on this entity
        Render* render = m_entity_ptr->GetComponent<Render>();
        if (!render)
        {
            render = m_entity_ptr->AddComponent<Render>();
            if (m_saved_render.valid)
            {
                for (uint32_t flag = 1; flag; flag <<= 1)
                    render->SetFlag(static_cast<RenderFlags>(flag), (m_saved_render.flags & flag) != 0);
                render->SetMaxRenderDistance(m_saved_render.distance);
                render->SetMaxShadowDistance(m_saved_render.shadow_distance);
                m_saved_render.valid = false;
            }
        }
        render->SetMesh(m_mesh.get(), 0);

        // restore saved material if one was preserved from a previous load, otherwise use default
        if (!m_saved_material_name.empty())
        {
            shared_ptr<Material> material = ResourceCache::GetByName<Material>(m_saved_material_name);
            if (material)
            {
                render->SetMaterial(material);
            }
            else
            {
                render->SetDefaultMaterial();
            }
            m_saved_material_name.clear();
        }
        else if (!render->GetMaterial())
        {
            render->SetDefaultMaterial();
        }

        if (layered_finish) render->SetMaterial(road_surface::MaterialFor(0));

        // Asphalt and junctions sit on top of terrain; do not coat them in ground material.
        render->SetFlag(RenderFlags::ExcludeFromTerrainBlend, m_profile == SplineProfile::Road);

        // disable face culling for profiles that are visible from both sides
        if (m_profile == SplineProfile::Wall || m_profile == SplineProfile::Fence || m_profile == SplineProfile::Tube)
        {
            if (Material* material = render->GetMaterial())
            {
                material->SetProperty(MaterialProperty::CullMode, static_cast<float>(RHI_CullMode::None));
            }
        }

        // attach a physics component so the mesh is collidable
        if (m_entity_ptr->GetComponent<Physics>())
        {
            m_entity_ptr->RemoveComponent<Physics>();
        }
        Physics* physics = m_entity_ptr->AddComponent<Physics>();
        physics->SetBodyType(BodyType::Mesh);

        SP_LOG_INFO("%s spline mesh: %u vertices, %u indices, %.1f m long",
            prepared_hit ? "cached" : "prepared", m_mesh->GetVertexCount(), m_mesh->GetIndexCount(),
            total_length);
    }

    void Spline::ExtrudeRoadGeometry(const vector<SplineFrame>& frames, const vector<Vector2>& profile_points, bool close_profile, float v_period, RoadGeometry& geometry) const
    {
        const bool width_varies      = m_road_width_end != m_road_width;
        const bool embankment        = UsesEmbankment();
        const bool layered_finish     = m_profile == SplineProfile::Road && road_surface::Enabled(m_entity_ptr);
        const uint32_t total_samples = static_cast<uint32_t>(frames.size()) - 1;
        const uint32_t profile_count = static_cast<uint32_t>(profile_points.size()) + (embankment ? 2u : 0u);

        geometry.vertices.reserve(total_samples * profile_count * 4);
        vector<Vector2> previous_profile;
        vector<float> previous_u;

        const bool gravel_shelf = layered_finish && embankment;
        const auto blends = gravel_shelf ? shelf_blends(frames, m_junction_segments) : vector<float>();

        for (uint32_t i = 0; i < frames.size(); i++)
        {
            const SplineFrame& frame = frames[i];

            // interpolate width if it varies along the spline, the skirt depth varies per frame
            float current_width = width_varies ? (m_road_width + (m_road_width_end - m_road_width) * frame.t) : m_road_width;
            vector<Vector2> cur_profile;
            if (embankment)
            {
                cur_profile = GetProfileForFrame(current_width, frame.fill_left, frame.fill_right);
            }
            else
            {
                cur_profile = width_varies ? GetProfilePointsForWidth(current_width) : profile_points;
            }
            uint32_t cur_profile_count = static_cast<uint32_t>(cur_profile.size());

            if (m_profile == SplineProfile::Road && m_sidewalk_enabled)
            {
                const uint32_t first = embankment ? 1u : 0u;
                const float width = GetSidewalkWidthAt(frame.t);
                const float height = m_curb_height * width / max(m_sidewalk_width, 0.001f);
                cur_profile[first].x = -current_width * 0.5f - width;
                cur_profile[first + 5].x = current_width * 0.5f + width;
                for (uint32_t k : {0u, 1u, 4u, 5u}) cur_profile[first + k].y = height;
                if (embankment)
                {
                    cur_profile.front().x += m_sidewalk_width - width;
                    cur_profile.back().x -= m_sidewalk_width - width;
                }
            }

            if (gravel_shelf)
            {
                // Carry gravel under the posts at 0.8 m before dropping to the
                // bank. At a trimmed end split the original skirt on its line
                // so the adjoining junction border still shares both endpoints.
                const float blend = blends[i];
                const float d = frame.distance;
                // Match the skirt built by JunctionSolve at a cut. Farther out,
                // each side follows its own eroded margin. The paved cross
                // section, line positions and the room under posts stay fixed.
                auto shelf = [&](Vector2& toe, const Vector2& edge, float side)
                {
                    float hollow;
                    const float verge = shelf_width(d, blend, frames.front().right, side, hollow);
                    toe.x += side * verge;
                    // A 4 to 7 percent crossfall sheds water onto the bank.
                    // Limit the fall on shallow fills so the skirt never folds.
                    const float drop = min((.055f + .015f * hollow) * verge, -toe.y * .5f);
                    const Vector2 gravel(edge.x + side * verge, -drop);
                    return (edge + toe) * (.5f * (1.0f - blend)) + gravel * blend;
                };
                const Vector2 left = shelf(cur_profile.front(), cur_profile[1], -1.0f);
                const Vector2 right = shelf(cur_profile.back(), cur_profile[cur_profile_count-2], 1.0f);
                cur_profile.insert(cur_profile.begin()+1, left);
                cur_profile.insert(cur_profile.end()-1, right);
                cur_profile_count += 2;
            }

            vector<float> u = spline_geometry::profile_u(cur_profile, m_profile == SplineProfile::Road, close_profile, current_width);
            if (i == 0)
            {
                previous_profile = move(cur_profile);
                previous_u = move(u);
                continue;
            }
            const float v0 = frames[i - 1].distance / max(fabsf(m_road_width), 0.001f) * m_uv_tiling_v;
            const float v1 = frame.distance / max(fabsf(m_road_width), 0.001f) * m_uv_tiling_v;
            const float origin = spline_geometry::uv_origin(min(v0, v1), v_period);
            const uint32_t edge_count = close_profile ? cur_profile_count : cur_profile_count - 1;
            if (i - 1 < m_junction_segments.size() && m_junction_segments[i - 1])
            {
                // a through road keeps its lines across, minus the edge line where a road joins
                const uint8_t flags = m_junction_segments[i - 1];
                if (layered_finish && !(flags & 8) && (flags & 6) != 6)
                    road_surface::Markings(frames[i-1],frame,m_road_width+(m_road_width_end-m_road_width)*frames[i-1].t,current_width,
                        geometry.paint_vertices,geometry.paint_indices,(flags & 2) != 0,(flags & 4) != 0);
                previous_profile = move(cur_profile);
                previous_u = move(u);
                continue;
            }
            for (uint32_t j = 0; j < edge_count; j++)
            {
                const uint32_t next = (j + 1) % cur_profile_count;
                const uint32_t first = gravel_shelf ? 2u : (embankment ? 1u : 0u);
                const bool sidewalk = m_profile == SplineProfile::Road && m_sidewalk_enabled &&
                    j >= first && j < first + 5 && j != first + 2;
                if (sidewalk && GetSidewalkWidthAt(frames[i - 1].t) == 0.0f && GetSidewalkWidthAt(frame.t) == 0.0f) continue;
                const bool shoulder = gravel_shelf && (j < first || next >= cur_profile_count - first);
                auto& target_vertices = sidewalk ? geometry.sidewalk_vertices : shoulder ? geometry.shoulder_vertices : geometry.vertices;
                auto& target_indices = sidewalk ? geometry.sidewalk_indices : shoulder ? geometry.shoulder_indices : geometry.indices;
                const uint32_t base = static_cast<uint32_t>(target_vertices.size());
                for (uint32_t row = 0; row < 2; row++)
                {
                    const auto& section = row == 0 ? previous_profile : cur_profile;
                    const auto& section_u = row == 0 ? previous_u : u;
                    const SplineFrame& f = frames[i - 1 + row];
                    const Vector2 edge = section[next] - section[j];
                    Vector3 normal = f.right * -edge.y + f.up * edge.x;
                    if (close_profile) normal = -normal;
                    normal.Normalize();
                    Vector3 tangent = f.right * edge.x + f.up * edge.y;
                    tangent.Normalize();
                    for (uint32_t side = 0; side < 2; side++)
                    {
                        const uint32_t k = side == 0 ? j : next;
                        Vector3 n = normal;
                        Vector3 t = tangent;
                        if (close_profile)
                        {
                            n = f.right * section[k].x + f.up * section[k].y;
                            n.Normalize();
                            t = f.right * -section[k].y + f.up * section[k].x;
                            t.Normalize();
                        }
                        const float tex_u = (close_profile && side == 1 && next == 0) ? 1.0f : section_u[k];
                        const float paving_v = f.distance * 0.5f;
                        const float paving_origin = floorf(frames[i - 1].distance * 0.5f);
                        // Twelve gravel tiles per deck repeat. The same mapping
                        // runs a short way onto the pavement in common_road.hlsl.
                        constexpr float gravel_repeat = road_surface::asphalt_length / 12.0f;
                        const float repeat=shoulder ? gravel_repeat : road_surface::asphalt_length;
                        const float previous_width = m_road_width + (m_road_width_end - m_road_width) * frames[i-1].t;
                        // Signed distance from the paved edge also drives the surface blend and scatter.
                        const float u = shoulder ? (section[k].x - section[j < first ? first : cur_profile_count - first - 1].x) / gravel_repeat : road_surface::DeckU(section[k].x,
                            row == 0 ? previous_width : current_width, min(previous_width, current_width));
                        const Vector2 finish_uv(u,f.distance/repeat-floorf(frames[i-1].distance/repeat));
                        target_vertices.emplace_back(f.position + f.right * section[k].x + f.up * section[k].y,
                            sidewalk ? Vector2((section[k].x + section[k].y) * 0.5f, paving_v - paving_origin) :
                            layered_finish ? finish_uv : Vector2(tex_u * m_uv_tiling_u, (row == 0 ? v0 : v1) - origin), n, t);
                    }
                }
                target_indices.insert(target_indices.end(), {base, base + 1, base + 2, base + 1, base + 3, base + 2});
            }
            previous_profile = move(cur_profile);
            previous_u = move(u);
        }
    }

    Vector2 Spline::JunctionUvSnap() const
    {
        const Vector3 position=m_entity_ptr->GetMatrix().GetTranslation();
        const float x=road_surface::Enabled(m_entity_ptr) ? road_surface::asphalt_width : 1.5f;
        const float z=road_surface::Enabled(m_entity_ptr) ? road_surface::asphalt_length : 1.5f;
        return Vector2(position.x-floorf(position.x/x)*x,position.z-floorf(position.z/z)*z);
    }

    void Spline::AppendJunctionGeometry(RoadGeometry& geometry) const
    {
        const bool layered_finish = m_profile == SplineProfile::Road && road_surface::Enabled(m_entity_ptr);

        // Continue the approach paving and skirts around the exposed junction perimeter.
        auto append_border = [](const vector<Vector3>& quads, vector<RHI_Vertex_PosTexNorTan>& output, vector<uint32_t>& triangles)
        {
            for (size_t i = 0; i + 3 < quads.size(); i += 4)
            {
                const Vector3 across = quads[i + 1] - quads[i];
                const Vector3 along = quads[i + 2] - quads[i];
                Vector3 normal = along.Cross(across);
                if (normal.LengthSquared() < 1e-10f) normal = along.Cross(quads[i + 3] - quads[i]);
                if (normal.LengthSquared() < 1e-10f) continue;
                normal.Normalize();
                const Vector3 tangent = along.Normalized();
                const uint32_t base = static_cast<uint32_t>(output.size());
                output.emplace_back(quads[i], Vector2(0, 0), normal, tangent);
                output.emplace_back(quads[i + 1], Vector2(across.Length() * .5f, 0.0f), normal, tangent);
                output.emplace_back(quads[i + 2], Vector2(0.0f, along.Length() * .5f), normal, tangent);
                output.emplace_back(quads[i + 3], Vector2((quads[i + 3] - quads[i + 2]).Length() * .5f, along.Length() * .5f), normal, tangent);
                triangles.insert(triangles.end(), {base, base + 2, base + 1, base + 1, base + 2, base + 3});
            }
        };
        for (const JunctionPatch& patch : m_junction_patches)
        {
            append_border(patch.sidewalk_quads, geometry.sidewalk_vertices, geometry.sidewalk_indices);
            append_border(patch.skirt_quads, layered_finish ? geometry.shoulder_vertices : geometry.vertices, layered_finish ? geometry.shoulder_indices : geometry.indices);
        }

        // A junction is part of one participating road's render AND collision mesh.
        for (const JunctionPatch& patch : m_junction_patches)
        {
            // Tile a paint-free band at the same texel density as the approach deck.
            // Clip at mirrored U repeats so interpolation never crosses lane markings.
            const float width = max(fabsf(m_road_width), 0.001f);
            const float strip_width = layered_finish ? 8.0f : width * 0.24f;
            auto clip_x = [](const vector<Vector3>& polygon, float x, bool keep_right)
            {
                vector<Vector3> result;
                if (polygon.empty()) return result;
                Vector3 previous = polygon.back();
                bool previous_inside = keep_right ? previous.x >= x : previous.x <= x;
                for (const Vector3& current : polygon)
                {
                    const bool inside = keep_right ? current.x >= x : current.x <= x;
                    if (inside != previous_inside)
                        result.push_back(previous + (current - previous) * ((x - previous.x) / (current.x - previous.x)));
                    if (inside) result.push_back(current);
                    previous = current;
                    previous_inside = inside;
                }
                return result;
            };
            // Share shading normals across the fan, including vertices cut by
            // atlas strips. Keep the original collision triangles and grades.
            const size_t count = patch.boundary.size();
            vector<Vector3> rim(count, Vector3::Zero);
            Vector3 hub = Vector3::Zero;
            for (size_t i = 0; i < count; ++i)
            {
                const size_t next = (i + 1) % count;
                const Vector3 area = (patch.boundary[next] - patch.center).Cross(patch.boundary[i] - patch.center);
                hub += area;
                rim[i] += area;
                rim[next] += area;
            }
            hub.Normalize();
            for (Vector3& n : rim) n.Normalize();
            for (size_t i = 0; i < count; i++)
            {
                const Vector3 a = patch.boundary[i];
                const Vector3 b = patch.boundary[(i + 1) % patch.boundary.size()];
                const Vector3 normal = (b - patch.center).Cross(a - patch.center).Normalized();
                const vector<Vector3> triangle = {patch.center, b, a};
                const float min_x = min(patch.center.x, min(a.x, b.x));
                const float max_x = max(patch.center.x, max(a.x, b.x));
                const int first = static_cast<int>(floorf((min_x - patch.center.x) / strip_width));
                const int last = static_cast<int>(floorf((max_x - patch.center.x) / strip_width));
                for (int strip = first; strip <= last; strip++)
                {
                    const float x = patch.center.x + strip * strip_width;
                    const vector<Vector3> polygon = clip_x(clip_x(triangle, x, true), x + strip_width, false);
                    if (polygon.size() < 3) continue;
                    const uint32_t base = static_cast<uint32_t>(geometry.vertices.size());
                    const bool mirror = strip % 2 != 0;
                    for (const Vector3& p : polygon)
                    {
                        float u = clamp((p.x - x) / strip_width, 0.0f, 1.0f);
                        if (mirror) u = 1.0f - u;
                        Vector3 shading = normal;
                        if (layered_finish)
                        {
                            // Avoid filtering across the edge of the unmarked panel.
                            u = .01f + .98f * u;
                            const Vector3 da = a - patch.center, db = b - patch.center, dp = p - patch.center;
                            const float area = db.Cross(da).Dot(normal);
                            if (area > 1e-6f)
                            {
                                const float wa = db.Cross(dp).Dot(normal) / area;
                                const float wb = dp.Cross(da).Dot(normal) / area;
                                shading = (hub * (1-wa-wb) + rim[i] * wa + rim[(i+1)%count] * wb).Normalized();
                            }
                        }
                        const Vector2 uv = layered_finish ? Vector2(u * strip_width / road_surface::asphalt_width,
                            (p.z - patch.center.z) / road_surface::asphalt_length) :
                            Vector2(0.15f + u * 0.24f, (p.z - patch.center.z) / width * m_uv_tiling_v);
                        geometry.vertices.emplace_back(p, uv,
                            shading, mirror ? -Vector3::Right : Vector3::Right);
                    }
                    for (uint32_t k = 1; k + 1 < polygon.size(); k++)
                        geometry.indices.insert(geometry.indices.end(), {base, base + k, base + k + 1});
                }
            }
        }
    }

    void Spline::AttachSidewalk(const shared_ptr<Mesh>& sidewalk_mesh)
    {
        Entity* sidewalk = m_entity_ptr->GetChildByName("spline_sidewalk");
        if (sidewalk)
        {
            sidewalk->RemoveComponent<Physics>();
            sidewalk->RemoveComponent<Render>();
        }
        if (sidewalk_mesh)
        {
            if (!sidewalk)
            {
                sidewalk = World::CreateEntity();
                sidewalk->SetObjectName("spline_sidewalk");
                sidewalk->SetParent(m_entity_ptr);
                sidewalk->SetPositionLocal(Vector3::Zero);
                sidewalk->SetRotationLocal(Quaternion::Identity);
                sidewalk->SetScaleLocal(Vector3::One);
                sidewalk->SetTransient(true);
            }
            auto mesh = sidewalk_mesh;
            mesh->SetObjectName("sidewalk_" + to_string(m_entity_ptr->GetObjectId()));
            mesh->CreateGpuBuffers();
            auto material = ResourceCache::GetByName<Material>("spline_concrete_pavers");
            if (!material)
            {
                // The same paving runs through main roads, village streets and their junctions.
                const string path = World::ResolveResourcePath("materials/spline_concrete_pavers.xml", "");
                if (!path.empty())
                    material = ResourceCache::Load<Material>(path);
            }
            if (!material)
            {
                material = make_shared<Material>();
                material->SetObjectName("spline_concrete_pavers");
                material->SetProperty(MaterialProperty::Roughness, 0.92f);
                material->SetProperty(MaterialProperty::Metalness, 0.0f);
                material->SetTexture(MaterialTextureType::Color, World::ResolveResourcePath("textures/sidewalk/concrete_pavers.png", "surfaces/sidewalk/concrete_pavers.png"));
            }
            Render* paving = sidewalk->AddComponent<Render>();
            paving->SetOwnedMesh(mesh);
            paving->SetMaterial(material);
            paving->SetFlag(RenderFlags::ExcludeFromTerrainBlend, true);
            paving->SetFlag(RenderFlags::PreserveCollisionGeometry, true);
            sidewalk->AddComponent<Physics>()->SetBodyType(BodyType::Mesh);
        }
    }

    // knot intervals for the non uniform form, degenerate spans borrow from the middle one
    static void catmull_rom_knots(
        const Vector3& p0, const Vector3& p1, const Vector3& p2, const Vector3& p3,
        float alpha,
        float& dt0, float& dt1, float& dt2
    )
    {
        const float epsilon = 1e-4f;
        alpha               = clamp(alpha, 0.0f, 1.0f);

        dt0 = powf(Vector3::Distance(p0, p1), alpha);
        dt1 = powf(Vector3::Distance(p1, p2), alpha);
        dt2 = powf(Vector3::Distance(p2, p3), alpha);

        if (dt1 < epsilon)
        {
            dt1 = 1.0f;
        }
        if (dt0 < epsilon)
        {
            dt0 = dt1;
        }
        if (dt2 < epsilon)
        {
            dt2 = dt1;
        }
    }

    // hermite tangents at p1 and p2 scaled to the span, with equal knots this is the classic matrix form
    static void catmull_rom_hermite(
        const Vector3& p0, const Vector3& p1, const Vector3& p2, const Vector3& p3,
        float alpha,
        Vector3& m1, Vector3& m2
    )
    {
        float dt0 = 1.0f;
        float dt1 = 1.0f;
        float dt2 = 1.0f;
        catmull_rom_knots(p0, p1, p2, p3, alpha, dt0, dt1, dt2);

        m1 = ((p1 - p0) / dt0 - (p2 - p0) / (dt0 + dt1) + (p2 - p1) / dt1) * dt1;
        m2 = ((p2 - p1) / dt1 - (p3 - p1) / (dt1 + dt2) + (p3 - p2) / dt2) * dt1;
    }

    Vector3 Spline::CatmullRom(const Vector3& p0, const Vector3& p1, const Vector3& p2, const Vector3& p3, float t, float alpha)
    {
        Vector3 m1;
        Vector3 m2;
        catmull_rom_hermite(p0, p1, p2, p3, alpha, m1, m2);

        const float t2 = t * t;
        const float t3 = t2 * t;

        const Vector3 c2 = (p2 - p1) * 3.0f - m1 * 2.0f - m2;
        const Vector3 c3 = (p1 - p2) * 2.0f + m1 + m2;

        return p1 + m1 * t + c2 * t2 + c3 * t3;
    }

    Vector3 Spline::CatmullRomTangent(const Vector3& p0, const Vector3& p1, const Vector3& p2, const Vector3& p3, float t, float alpha)
    {
        Vector3 m1;
        Vector3 m2;
        catmull_rom_hermite(p0, p1, p2, p3, alpha, m1, m2);

        const Vector3 c2 = (p2 - p1) * 3.0f - m1 * 2.0f - m2;
        const Vector3 c3 = (p1 - p2) * 2.0f + m1 + m2;

        return m1 + c2 * (2.0f * t) + c3 * (3.0f * t * t);
    }

    void Spline::GetSpanIndices(uint32_t span_index, size_t point_count_in, int32_t& i0, int32_t& i1, int32_t& i2, int32_t& i3) const
    {
        const int32_t point_count = static_cast<int32_t>(point_count_in);
        i1 = static_cast<int32_t>(span_index);
        i2 = m_closed_loop ? (i1 + 1) % point_count : min(i1 + 1, point_count - 1);
        i0 = m_closed_loop ? (i1 - 1 + point_count) % point_count : max(i1 - 1, 0);
        i3 = m_closed_loop ? (i2 + 1) % point_count : min(i2 + 1, point_count - 1);
    }

    Vector3 Spline::EvaluatePoint(const vector<Vector3>& points, float t) const
    {
        if (points.empty())
        {
            return Vector3::Zero;
        }
        if (points.size() == 1)
        {
            return points[0];
        }

        uint32_t span_index = 0;
        float local_t       = 0.0f;
        MapToSpan(t, points, span_index, local_t);

        int32_t i0 = 0;
        int32_t i1 = 0;
        int32_t i2 = 0;
        int32_t i3 = 0;
        GetSpanIndices(span_index, points.size(), i0, i1, i2, i3);

        return CatmullRom(points[i0], points[i1], points[i2], points[i3], local_t, m_curve_alpha);
    }

    Vector3 Spline::EvaluateTangent(const vector<Vector3>& points, float t) const
    {
        if (points.size() < 2)
        {
            return Vector3::Forward;
        }

        uint32_t span_index = 0;
        float local_t       = 0.0f;
        MapToSpan(t, points, span_index, local_t);

        int32_t i0 = 0;
        int32_t i1 = 0;
        int32_t i2 = 0;
        int32_t i3 = 0;
        GetSpanIndices(span_index, points.size(), i0, i1, i2, i3);

        Vector3 tangent = CatmullRomTangent(points[i0], points[i1], points[i2], points[i3], local_t, m_curve_alpha);
        if (tangent.LengthSquared() < 1e-12f)
        {
            tangent = points[i2] - points[i1];
        }
        tangent.Normalize();
        return tangent;
    }

    void Spline::MapToSpan(float t, const vector<Vector3>& points, uint32_t& span_index, float& local_t) const
    {
        uint32_t span_count = m_closed_loop ? static_cast<uint32_t>(points.size()) : static_cast<uint32_t>(points.size()) - 1;

        // clamp t to [0, 1]
        t = max(0.0f, min(1.0f, t));

        // scale t to span range
        float scaled_t = t * static_cast<float>(span_count);
        span_index     = static_cast<uint32_t>(scaled_t);
        local_t        = scaled_t - static_cast<float>(span_index);

        // handle the edge case where t = 1.0
        if (span_index >= span_count)
        {
            span_index = span_count - 1;
            local_t    = 1.0f;
        }
    }
}
