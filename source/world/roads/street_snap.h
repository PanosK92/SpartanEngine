// Copyright(c) 2015-2027 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
#pragma once
#include "street_fit.h"
#include "../prefab.h"
#include "../components/camera.h"
#include "../components/light.h"
#include "../../commands/console/console_commands.h"
#include "../../core/timer.h"
#include "../../input/input.h"
#include "../../rendering/renderer.h"

// Keeps every building at its street while the world is edited, nobody has to ask for it.
// A building that was placed, copied or moved is fitted once it is let go, a road that changes takes its buildings along,
// and a world that loads with buildings off their street gets them fitted. Plants and props on a plot go where the plot goes.
// The tag "street_free" leaves a building alone.
namespace spartan::street_snap
{
    using namespace math;
    using namespace street_fit;

    inline TConsoleVar<float> cvar_snap("world.street_snap", 1.0f, "buildings fit themselves to the sidewalk when placed, moved or when a road changes, 0 turns it off");

    inline constexpr float scan_interval = 0.2f;
    inline constexpr float full_interval = 5.0f;    // a parent can hide a building without a trace, looked for while the camera rests
    inline constexpr double settle_ms    = 400.0;
    inline constexpr float plot_margin   = 0.5f;    // lamps and awnings hang outside the walls

    struct Seen
    {
        Pose settled;         // where its plants and props belong to
        Pose last;
        View view;
        double changed = 0.0;
        bool pending   = false;
        bool placed    = false;  // by hand, against a road that changed under it
        bool copied    = false;  // it stands where the original stands, whose plants are not its own
    };

    struct Move
    {
        Box box;
        Pose from;
        Pose to;
        Box landed;
        uint32_t lot = 0;
        bool carries = true;  // a copy has no plants of its own yet
        bool clears  = true;  // it stands somewhere new, what grew there has to go

        Vector3 Point(const Vector3& p) const      { return to.position + Turn() * (p - from.position); }
        Quaternion Turn() const                    { return to.rotation * from.rotation.Inverse(); }
    };

    inline std::unordered_map<uint64_t, Seen> seen;
    inline std::unordered_map<uint64_t, Verdict> changes;  // since the world loaded, for tools that write them into a file
    inline std::unordered_set<uint64_t> planted;           // prefabs whose plants moved, saved along with the world
    inline bool ready              = false;
    inline bool waiting            = false;
    inline float wait              = 0.0f;
    inline float full_wait         = 0.0f;
    inline uint64_t seen_transform = 0;
    inline uint64_t seen_roads     = 0;
    inline uint64_t seen_authored  = 0;
    inline Vector3 seen_camera;

    inline void Clear()
    {
        seen.clear();
        changes.clear();
        planted.clear();
        ready          = false;
        waiting        = false;
        wait           = 0.0f;
        full_wait      = 0.0f;
        seen_transform = 0;
        seen_roads     = 0;
        seen_authored  = 0;
    }

    inline bool SamePose(const Pose& a, const Pose& b)
    {
        return (a.position - b.position).LengthSquared() < 0.0001f && fabsf(Quaternion::Dot(a.rotation, b.rotation)) > 0.999998f;
    }

    // boats carry a building tag too
    inline bool Afloat(const Lot& lot)
    {
        const Terrain* terrain = Terrain::FindActive();
        const Vector3 center   = lot.Point((lot.print.min_x + lot.print.max_x) * 0.5f, 0.0f, (lot.print.front + lot.print.back) * 0.5f);
        float ground = 0.0f, sea = 0.0f;
        return terrain && Renderer::GetOceanSeaLevel(sea) && terrain->SampleHeightBase(center.x, center.z, ground) && ground < sea - 0.3f;
    }

    inline bool AtStreet(const Lot& lot, const View& view)
    {
        return fabsf(view.gap - Setback(lot, lot.pose, view)) < 0.25f && fabsf(lot.pose.position.y - SeatHeight(lot, view)) < 0.1f;
    }

    // the same building about its middle, so that it looks along a direction
    inline Lot Facing(const Lot& lot, const Vector3& direction, const Vector3& center)
    {
        const Vector3 middle  = MakeBox(lot, lot.pose).center;
        const Vector3 outward = lot.Outward();
        const float angle     = atan2f(outward.x * direction.z - outward.z * direction.x, outward.x * direction.x + outward.z * direction.z);
        const Quaternion one  = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), angle);
        const Quaternion two  = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), -angle);
        const Quaternion turn = (one * outward).Dot(direction) > (two * outward).Dot(direction) ? one : two;
        Lot turned            = lot;
        turned.pose.rotation  = turn * lot.pose.rotation;
        turned.pose.position  = turn * (lot.pose.position - middle) + center;
        turned.pose.position.y = lot.pose.position.y;
        return turned;
    }

    // the street it looks at, or the one it stands next to when it looks at none
    inline Result FitBest(const Streets& streets, const Lots& all, uint32_t index, bool placed, float tolerance)
    {
        const Lot& lot = all.lots[index];
        Result result  = FitLot(streets, all, index, lot, placed, tolerance);
        const bool fit = result.verdict == Verdict::Fitted;

        const Box& box  = all.boxes[index];
        const float far = std::max(box.half_x, box.half_z);
        float distance = 0.0f, height = 0.0f;
        Vector3 direction;
        if (!streets.Closest(box.center, reach + far, distance, height, direction) || direction == Vector3::Zero || fabsf(height - lot.pose.position.y) > reach_height)
        {
            return result;
        }
        const float extent = fabsf(direction.Dot(box.right)) * box.half_x + fabsf(direction.Dot(box.forward)) * box.half_z;
        const float ahead  = direction.Dot(lot.Outward());
        const float gap    = distance - extent;
        if (placed)
        {
            // a front that looks across the block while a street runs right behind it was dropped the wrong way round
            if (fit && (result.before.gap < 8.0f || gap > result.before.gap * 0.5f || ahead > 0.7f))
            {
                return result;
            }
        }
        else if (fit || result.verdict == Verdict::Behind || ahead < 0.85f || gap > 12.0f)
        {
            return result;
        }

        Result best = result;
        auto attempt = [&](const Lot& turned)
        {
            if (best.verdict == Verdict::Fitted && !(fit && best.pose.position == result.pose.position))
            {
                return;
            }
            Result other = FitLot(streets, all, index, turned, placed, tolerance);
            if (other.verdict == Verdict::Fitted || (other.verdict == Verdict::Partial && best.verdict != Verdict::Fitted && best.verdict != Verdict::Partial))
            {
                const Vector3 moved = other.pose.position - lot.pose.position;
                other.moved         = sqrtf(moved.x * moved.x + moved.z * moved.z);
                other.raised        = moved.y;
                best                = other;
            }
        };
        attempt(Facing(lot, direction, box.center));
        if (placed && best.verdict != Verdict::Fitted)
        {
            // dropped on the road, it belongs on the far side of the nearest sidewalk
            attempt(Facing(lot, -direction, box.center + direction * (distance + box.half_z + 0.5f)));
        }
        return best;
    }

    // plots in a dense row overlap by a garden wall, that beats no place at all
    inline Result FitBest(const Streets& streets, const Lots& all, uint32_t index, bool placed)
    {
        Result result = FitBest(streets, all, index, placed, 0.3f);
        for (float tolerance : {1.5f, 3.0f})
        {
            if (placed && result.verdict != Verdict::Fitted && result.crowded)
            {
                Result loose = FitBest(streets, all, index, placed, tolerance);
                if (loose.verdict == Verdict::Fitted)
                {
                    return loose;
                }
            }
        }
        return result;
    }

    struct Moves
    {
        std::vector<Move> moves;
        std::unordered_map<uint64_t, std::vector<uint32_t>> cells;
        std::unordered_map<uint64_t, std::vector<uint32_t>> landed_cells;

        void Add(const Lot& lot, uint32_t lot_index, const Pose& from, const Pose& to, bool copied)
        {
            const uint32_t index = static_cast<uint32_t>(moves.size());
            const Vector3 moved  = to.position - from.position;
            moves.push_back({MakeBox(lot, from), from, to, MakeBox(lot, to), lot_index, !copied, copied || moved.x * moved.x + moved.z * moved.z > 0.25f});
            Mark(cells, moves.back().box, index);
            Mark(landed_cells, moves.back().landed, index);
        }

        static void Mark(std::unordered_map<uint64_t, std::vector<uint32_t>>& cells, const Box& box, uint32_t index)
        {
            const float r = box.half_x + box.half_z + plot_margin;
            for (int32_t z = static_cast<int32_t>(floorf((box.center.z - r) / lot_cell)); z <= static_cast<int32_t>(floorf((box.center.z + r) / lot_cell)); z++)
            {
                for (int32_t x = static_cast<int32_t>(floorf((box.center.x - r) / lot_cell)); x <= static_cast<int32_t>(floorf((box.center.x + r) / lot_cell)); x++)
                {
                    cells[cell_key((x + 0.5f) * lot_cell, (z + 0.5f) * lot_cell, lot_cell)].push_back(index);
                }
            }
        }

        // the plot a point stands on, the one it is deepest inside when two touch
        const Move* Find(const Vector3& p) const
        {
            const auto found = cells.find(cell_key(p.x, p.z, lot_cell));
            const Move* best = nullptr;
            float depth      = -plot_margin;
            if (found != cells.end())
            {
                for (uint32_t index : found->second)
                {
                    const Move& move  = moves[index];
                    const Vector3 d   = p - move.box.center;
                    const float inner = std::min(move.box.half_x - fabsf(d.x * move.box.right.x + d.z * move.box.right.z), move.box.half_z - fabsf(d.x * move.box.forward.x + d.z * move.box.forward.z));
                    if (move.carries && inner > depth && p.y > move.from.position.y - 3.0f && p.y < move.from.position.y + 30.0f)
                    {
                        depth = inner;
                        best  = &move;
                    }
                }
            }
            return best;
        }

        // something that stood free until a house landed on it goes behind that house
        bool PushOut(const Lots& all, const Vector3& p, Vector3& target) const
        {
            const auto found = landed_cells.find(cell_key(p.x, p.z, lot_cell));
            if (found == landed_cells.end())
            {
                return false;
            }
            const Terrain* terrain = Terrain::FindActive();
            for (uint32_t index : found->second)
            {
                const Move& move = moves[index];
                if (!move.clears || !move.landed.Contains(p, 0.3f) || fabsf(p.y - move.to.position.y) > 8.0f || all.Occupied(p, move.lot))
                {
                    continue;
                }
                target       = p + move.landed.forward * (move.landed.half_z * 2.0f + 0.6f);
                float before = 0.0f, after = 0.0f;
                if (!terrain || !terrain->SampleHeight(p.x, p.z, before) || !terrain->SampleHeightBase(target.x, target.z, after) || all.Occupied(target, UINT32_MAX) || terrain->IsOnRoad(target.x, target.z))
                {
                    continue;
                }
                target.y += after - before;
                return true;
            }
            return false;
        }

        // a lamp stays on the street, against the wall and clear of the door
        void InFront(const Lots& all, const Vector3& p, Vector3& target) const
        {
            const auto found = landed_cells.find(cell_key(p.x, p.z, lot_cell));
            if (found == landed_cells.end())
            {
                return;
            }
            for (uint32_t index : found->second)
            {
                const Move& move = moves[index];
                if (!move.clears || !move.landed.Contains(p, 0.3f))
                {
                    continue;
                }
                const Vector3 d     = p - move.landed.center;
                float along         = d.x * move.landed.right.x + d.z * move.landed.right.z;
                along               = fabsf(along) < 1.3f ? (along < 0.0f ? -1.6f : 1.6f) : along;
                const Vector3 front = move.landed.center + move.landed.right * along - move.landed.forward * move.landed.half_z;
                float distance = 0.0f, height = 0.0f;
                target   = front - move.landed.forward * 0.35f;
                target.y = CurrentStreets().Cast(front + move.landed.forward * 0.5f, -move.landed.forward, reach, distance, height) ? height : all.lots[move.lot].Point(0.0f, all.lots[move.lot].print.sill, 0.0f).y;
                return;
            }
        }

        bool Target(const Lots& all, const Vector3& p, Vector3& target, Quaternion& turn) const
        {
            if (const Move* move = Find(p))
            {
                target = move->Point(p);
                turn   = move->Turn();
                return true;
            }
            turn = Quaternion::Identity;
            return PushOut(all, p, target);
        }
    };

    inline bool IsProp(Entity* entity)
    {
        if (entity->HasTag("world_layer") || entity->HasTag(free_tag) || !entity->GetPrefabType().empty() || IsBuilding(entity) || Terrain::IsEditTarget(entity->GetObjectId()))
        {
            return false;
        }
        if (entity->GetComponent<Spline>() || entity->GetComponent<Terrain>() || entity->GetComponent<Camera>())
        {
            return false;
        }
        const Render* render = entity->GetComponent<Render>();
        const bool prefab    = entity->GetPrefabFilePath().find("props/") != std::string::npos;
        if (!prefab && !entity->GetComponent<Light>() && !render)
        {
            return false;
        }
        if (render && (render->HasInstancing() || render->GetBoundingBox().GetSize().Length() > 12.0f))
        {
            return false;
        }
        // a part of something larger goes with the whole
        for (Entity* parent = entity->GetParent(); parent; parent = parent->GetParent())
        {
            if (parent->HasPrefabData() || parent->GetComponent<Render>() || parent->GetComponent<Light>() || IsBuilding(parent) || Terrain::IsEditTarget(parent->GetObjectId()))
            {
                return false;
            }
        }
        return true;
    }

    inline bool IsLamp(Entity* entity)
    {
        std::vector<Entity*> parts;
        entity->GetDescendants(&parts);
        parts.push_back(entity);
        return std::any_of(parts.begin(), parts.end(), [](Entity* part) { return part->GetComponent<Light>() != nullptr; });
    }

    // plants and props keep their place on the plot
    inline void Carry(const Moves& moves, const Lots& all, uint32_t& plants, uint32_t& props)
    {
        if (moves.moves.empty())
        {
            return;
        }
        struct Carried
        {
            Entity* entity;
            Vector3 position;
            Quaternion turn;
        };
        std::vector<Carried> carried;
        Vector3 target;
        Quaternion turn;
        for (Entity* entity : World::GetEntities())
        {
            if (!entity || entity->IsTransient())
            {
                continue;
            }
            Render* render = entity->GetComponent<Render>();
            if (render && render->HasInstancing() && !render->IsInstanceStream())
            {
                // the columns and pots of a building already went with it
                bool own = false;
                for (Entity* root = entity; root && !own; root = root->GetParent())
                {
                    own = IsBuilding(root);
                }
                if (own)
                {
                    continue;
                }
                const Matrix world = entity->GetMatrix();
                std::vector<Instance> instances;
                Matrix to_local;
                for (uint32_t i = 0; i < render->GetInstanceCount(); i++)
                {
                    const Matrix instance = render->GetInstanceData(i).GetMatrix() * world;
                    const Vector3 position = instance.GetTranslation();
                    if (!moves.Target(all, position, target, turn))
                    {
                        continue;
                    }
                    if (instances.empty())
                    {
                        instances.reserve(render->GetInstanceCount());
                        for (uint32_t k = 0; k < render->GetInstanceCount(); k++)
                        {
                            instances.push_back(render->GetInstanceData(k));
                        }
                        to_local = world.Inverted();
                    }
                    const Matrix moved(target - turn * position, turn, Vector3::One);
                    instances[i].SetMatrix(instance * moved * to_local);
                    plants++;
                }
                if (!instances.empty())
                {
                    render->SetInstances(instances);
                    for (Entity* root = entity; root; root = root->GetParent())
                    {
                        if (!root->GetPrefabFilePath().empty() && root->HasTag("world_layer"))
                        {
                            planted.insert(root->GetObjectId());
                            break;
                        }
                    }
                }
                continue;
            }
            if (moves.Target(all, entity->GetPosition(), target, turn) && IsProp(entity))
            {
                if (!moves.Find(entity->GetPosition()) && IsLamp(entity))
                {
                    moves.InFront(all, entity->GetPosition(), target);
                }
                carried.push_back({entity, target, turn});
            }
        }
        for (const Carried& prop : carried)
        {
            const Quaternion rotation = prop.turn * prop.entity->GetRotation();
            prop.entity->SetPosition(prop.position);
            prop.entity->SetRotation(rotation);
            changes.emplace(prop.entity->GetObjectId(), Verdict::NoStreet);
            props++;
        }
    }

    // a world file refers to its plants, they live in their own prefab
    inline void SavePlants()
    {
        for (uint64_t id : planted)
        {
            if (Entity* root = World::GetEntityById(id))
            {
                Prefab::SaveToFile(root, root->GetPrefabFilePath());
            }
        }
        planted.clear();
    }

    inline void Update()
    {
        // read before the scan, whatever moves during it is seen next time
        const uint64_t transform = Entity::GetWatchedTransformRevision();
        const uint64_t roads     = Spline::GetRoadNetworkRevision();
        const uint64_t authored  = World::GetAuthoredRevision();
        const bool roads_changed = roads != seen_roads;
        if (!waiting && !roads_changed && transform == seen_transform && authored == seen_authored && full_wait > 0.0f)
        {
            return;
        }
        seen_transform = transform;
        seen_roads     = roads;
        seen_authored  = authored;
        full_wait      = full_interval;

        const Stopwatch timer;
        SP_PROFILE_CPU();
        Lots all;
        for (Entity* entity : BuildingCandidates())
        {
            Lot lot;
            if (IsBuilding(entity) && MakeLot(entity, lot) && !Afloat(lot))
            {
                entity->WatchTransform();
                all.Add(lot);
            }
        }

        const uint32_t lot_count = static_cast<uint32_t>(all.lots.size());
        std::vector<View> views(lot_count);

        // A world where every building already stood at its street is remembered under everything that decides it, until
        // one of those changes nobody has to look again. Raise the version when the rules in here or in street_fit.h change.
        bool settled = false;
        generated_cache::Hash key;
        std::filesystem::path saved;
        if (!ready && lot_count)
        {
            const Terrain* terrain = Terrain::FindActive();
            float sea = 0.0f;
            key.Add(uint32_t(1)); // version
            key.Add(RoadSignature());
            key.Add(LotSignature(all));
            key.Add(terrain ? terrain->GetGroundSignature() : uint64_t(0));
            key.Add(Renderer::GetOceanSeaLevel(sea));
            key.Add(sea);
            saved   = generated_cache::Path(World::GetResourceDirectory(), "street_snap", key.value);
            settled = generated_cache::Load(saved, key.value, views) && views.size() == lot_count;
            views.resize(lot_count);
        }
        const Streets* current = nullptr; // built only when somebody has to look
        if (lot_count && !settled && (!ready || roads_changed))
        {
            current = &CurrentStreets();
            const Streets& streets = *current;
            ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
            {
                for (uint32_t i = begin; i < end; i++)
                {
                    views[i] = Look(streets, all.lots[i], all.lots[i].pose);
                }
            }, lot_count);
        }

        const double now = Timer::GetTimeMs();
        const bool held  = Input::GetKey(KeyCode::Click_Left);
        const bool first = !ready;
        waiting          = false;
        std::vector<uint32_t> due;
        for (uint32_t i = 0; i < lot_count; i++)
        {
            const Lot& lot         = all.lots[i];
            auto [entry, is_new]   = seen.try_emplace(lot.entity->GetObjectId());
            Seen& state            = entry->second;
            if (is_new)
            {
                state.settled = lot.pose;
                state.last    = lot.pose;
                state.view    = views[i];
                state.changed = first ? 0.0 : now;
                state.placed  = !first;
                state.copied  = !first;
                state.pending = !first || (!settled && (!lot.entity->HasTag(lot_tag) || (views[i].hits && !AtStreet(lot, views[i]))));
            }
            else if (!SamePose(state.last, lot.pose))
            {
                state.last    = lot.pose;
                state.changed = now;
                state.pending = true;
                state.placed  = true;
            }
            else if (roads_changed)
            {
                const View& view = views[i];
                if ((view.hits == 0) != (state.view.hits == 0) || fabsf(view.gap - state.view.gap) > 0.02f || fabsf(view.height - state.view.height) > 0.02f)
                {
                    state.view    = view;
                    state.changed = now;
                    state.pending = true;
                }
            }
            if (state.pending)
            {
                if (first || (!held && now - state.changed > settle_ms))
                {
                    due.push_back(i);
                }
                else
                {
                    waiting = true;
                }
            }
        }
        ready = true;
        if (settled)
        {
            SP_LOG_INFO("Street snap: %u buildings known to stand at their street, %.2f ms", lot_count, timer.GetElapsedTimeMs());
        }
        if (due.empty())
        {
            if (first && !settled && lot_count)
            {
                generated_cache::Save(saved, key.value, views);
            }
            return;
        }
        const Streets& streets = current ? *current : CurrentStreets();
        bool tagged            = false; // a building got its street tag, the saved key no longer fits

        // most of a world that just loaded stays as it is, only what fits better somewhere goes through in order
        SP_PROFILE_CPU_START("street_snap_trial");
        std::vector<Result> trial(due.size());
        ThreadPool::ParallelLoop([&](uint32_t begin, uint32_t end)
        {
            for (uint32_t i = begin; i < end; i++)
            {
                trial[i] = FitBest(streets, all, due[i], seen.at(all.lots[due[i]].entity->GetObjectId()).placed);
            }
        }, static_cast<uint32_t>(due.size()));
        SP_PROFILE_CPU_END();

        std::vector<uint32_t> order;
        for (uint32_t i = 0; i < due.size(); i++)
        {
            order.push_back(i);
        }
        std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b)
        {
            const float gap_a = trial[a].before.hits ? trial[a].before.gap : FLT_MAX;
            const float gap_b = trial[b].before.hits ? trial[b].before.gap : FLT_MAX;
            return gap_a != gap_b ? gap_a < gap_b : a < b;
        });

        Moves moves;
        std::vector<uint64_t> grounded;
        uint32_t fitted = 0, plants = 0, props = 0;
        for (uint32_t i : order)
        {
            const uint32_t index = due[i];
            const Lot lot        = all.lots[index];
            Seen& state          = seen.at(lot.entity->GetObjectId());
            const bool placed    = state.placed;
            state.pending        = false;
            state.placed         = false;

            Result result;
            const auto better = [first](const Result& r) { return r.verdict == Verdict::Fitted || (!first && r.verdict == Verdict::Partial); };
            if (better(trial[i]))
            {
                result = FitBest(streets, all, index, placed);
            }
            Pose pose = lot.pose;
            if (better(result))
            {
                if (!SamePose(result.pose, lot.pose))
                {
                    pose = result.pose;
                    all.Move(index, pose);
                    Seat(lot, pose);
                    fitted++;
                }
                tagged = tagged || !lot.entity->HasTag(lot_tag);
                lot.entity->AddTag(lot_tag);
                changes[lot.entity->GetObjectId()] = result.verdict;
            }
            else if (placed)
            {
                changes[lot.entity->GetObjectId()] = result.verdict;
            }
            if (state.copied || !SamePose(state.settled, pose))
            {
                moves.Add(lot, index, state.settled, pose, state.copied);
            }
            if (placed)
            {
                grounded.push_back(lot.entity->GetObjectId());
            }
            state.copied  = false;
            state.settled = pose;
            state.last    = {lot.entity->GetPosition(), lot.entity->GetRotation() * lot.print.turn};
            state.view    = Look(streets, all.lots[index], pose);
            lot.entity->WatchTransform();
        }
        SP_PROFILE_CPU_START("street_snap_carry");
        Carry(moves, all, plants, props);
        SP_PROFILE_CPU_END();
        if (!grounded.empty())
        {
            Terrain::RequestConform(grounded);
        }
        if (first && !fitted && !tagged && moves.moves.empty())
        {
            generated_cache::Save(saved, key.value, views);
        }
        if (fitted || first)
        {
            SP_LOG_INFO("Street snap: %u of %zu buildings moved to their sidewalk, %u plants and %u props went along, %.2f ms", fitted, due.size(), plants, props, timer.GetElapsedTimeMs());
        }
    }

    inline void Tick(float dt)
    {
        if (cvar_snap.GetValue() == 0.0f || Engine::IsFlagSet(EngineMode::Playing) || World::IsLoadingFromFile() || World::IsPreparing())
        {
            return;
        }
        wait      -= dt;
        full_wait -= dt;
        if (wait > 0.0f || Spline::HasPendingRoadWork())
        {
            return;
        }
        wait = scan_interval;
        if (const Camera* camera = World::GetCamera())
        {
            // the scan visits every building, a flight must not pay for it
            const Vector3 position = camera->GetEntity()->GetPosition();
            if ((position - seen_camera).LengthSquared() > 0.01f)
            {
                full_wait = std::max(full_wait, 1.0f);
            }
            seen_camera = position;
        }
        Update();
    }
}
