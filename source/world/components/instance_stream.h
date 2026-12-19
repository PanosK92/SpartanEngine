/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include "../../rendering/resources/instance.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace spartan
{
    // A square of persistent draw slots follows the camera. Each cell maps to
    // exactly one slot modulo the grid width, so crossing an edge replaces only
    // the departing row/column. Parts of the same mesh share the disk index.
    class InstanceStream
    {
        struct Header
        {
            uint32_t magic, version, columns, rows;
            float cell_size, origin_x, origin_z;
            uint32_t stride;
        };
        static_assert(sizeof(Header) == 32);

        struct File
        {
            Header header = {};
            std::vector<uint32_t> offsets;
            std::ifstream input;
            std::mutex read_mutex;

            bool Open(const std::string& path)
            {
                input.open(std::filesystem::path(path), std::ios::binary | std::ios::ate);
                if (!input) return false;
                const auto bytes = input.tellg();
                input.seekg(0);
                if (!input.read(reinterpret_cast<char*>(&header), sizeof(Header))) return false;
                const uint64_t cells = static_cast<uint64_t>(header.columns) * header.rows;
                // SINS v1, little endian. Cell offsets count native Instance
                // records from the start of the payload, with a final sentinel.
                if (header.magic != 0x534e4953 || header.version != 1 || header.stride != sizeof(Instance) ||
                    !cells || cells > 4u * 1024u * 1024u || !std::isfinite(header.cell_size) ||
                    header.cell_size <= 0 || !std::isfinite(header.origin_x) || !std::isfinite(header.origin_z))
                    return false;
                offsets.resize(static_cast<size_t>(cells + 1));
                if (!input.read(reinterpret_cast<char*>(offsets.data()), offsets.size() * sizeof(uint32_t)) ||
                    offsets.front() != 0 || !std::is_sorted(offsets.begin(), offsets.end()))
                    return false;
                return bytes == PayloadOffset(offsets.back());
            }

            std::streamoff PayloadOffset(uint32_t first) const
            {
                return static_cast<std::streamoff>(sizeof(Header) + offsets.size() * sizeof(uint32_t)) +
                       static_cast<std::streamoff>(first) * sizeof(Instance);
            }
        };

        static std::shared_ptr<File> OpenShared(const std::string& path)
        {
            static std::mutex lock;
            static std::unordered_map<std::string, std::weak_ptr<File>> files;
            std::lock_guard guard(lock);
            const auto key = std::filesystem::absolute(path).lexically_normal().string();
            if (auto file = files[key].lock()) return file;
            std::erase_if(files, [](const auto& pair) { return pair.second.expired(); });
            auto file = std::make_shared<File>();
            if (!file->Open(key)) return {};
            files[key] = file;
            return file;
        }

        std::shared_ptr<File> m_file;
        uint32_t m_cell = UINT32_MAX;
        uint32_t m_capacity = 0;
        std::vector<uint32_t> m_selected;

        bool Read(uint32_t first, uint32_t count, std::vector<Instance>& values) const
        {
            values.resize(count);
            if (!count) return true;
            std::lock_guard guard(m_file->read_mutex);
            auto& input = m_file->input;
            input.clear();
            input.seekg(m_file->PayloadOffset(first));
            if (input.read(reinterpret_cast<char*>(values.data()), count * sizeof(Instance))) return true;
            values.clear();
            SP_LOG_ERROR("Unable to read instances at %u from %s", first, path.c_str());
            return false;
        }

    public:
        // A detail group shares a fixed number of nearby roots across multiple assets.
        // The file offset identifies the same root in every material and every draw slot.
        struct Root
        {
            uint32_t id;
            Instance transform;
        };
        struct Detail
        {
            uint32_t group, limit, cost, budget;
            float radius, height;
            std::vector<Instance> parts;
        };
        struct Selection
        {
            InstanceStream* source = nullptr;
            std::vector<Root> roots;
            bool complete = true;
        };
        struct Candidate
        {
            Selection* selection;
            const Root* root;
            float distance;
        };

    private:
        std::shared_ptr<const Detail> m_detail;
        std::vector<Root> m_nearby;
        uint32_t m_first_cell = UINT32_MAX, m_last_cell = UINT32_MAX;

    public:
        inline static std::atomic<uint32_t> live_slots{0};
        const std::string path;
        const uint32_t grid, slot;
        // Both sides test the same placement origin in the instance cull. Negative
        // selects the distant side. A one-slot distant draw reads the whole
        // source, wider grids stream cells exactly like the near draw.
        const float lod_distance;

        InstanceStream(const std::string& source, uint32_t width, uint32_t index, std::shared_ptr<const Detail> detail = {}, float distance = 0)
            : m_detail(std::move(detail)), path(source), grid(width), slot(index), lod_distance(distance)
        {
            if (!path.empty() && grid && grid <= 127 && grid % 2 && slot < grid * grid)
                m_file = OpenShared(path);
            if (!std::isfinite(distance) || (m_detail && distance != 0)) m_file.reset();
            if (m_file && lod_distance < 0 && grid == 1)
            {
                m_capacity = m_file->offsets.back();
                if (m_capacity > 1024u * 1024u) m_file.reset();
            }
            else if (m_file && m_detail)
            {
                const auto& d = *m_detail;
                const size_t stride = std::max<size_t>(1, d.parts.size());
                if (grid != 1 || !d.limit || d.limit > 256 || !d.cost || d.cost > d.budget || stride > 1024u * 1024u / d.limit ||
                    !std::isfinite(d.radius) || d.radius <= 0 || d.radius > m_file->header.cell_size ||
                    !std::isfinite(d.height) || d.height < 0)
                    m_file.reset();
                else
                    m_capacity = static_cast<uint32_t>(stride * d.limit);
            }
            else if (m_file)
            {
                const Header& h = m_file->header;
                for (uint32_t z = slot / grid; z < h.rows; z += grid)
                for (uint32_t x = slot % grid; x < h.columns; x += grid)
                {
                    const uint32_t i = z * h.columns + x;
                    m_capacity = std::max(m_capacity, m_file->offsets[i + 1] - m_file->offsets[i]);
                }
                if (m_capacity > 1024u * 1024u) m_file.reset();
            }
            live_slots.fetch_add(1, std::memory_order_relaxed);
        }
        ~InstanceStream() { live_slots.fetch_sub(1, std::memory_order_relaxed); }
        InstanceStream(const InstanceStream&) = delete;
        bool Valid() const { return m_file != nullptr; }
        uint32_t Capacity() const { return m_capacity; }
        const std::shared_ptr<const Detail>& GetDetail() const { return m_detail; }
        const void* SourceKey() const { return m_file.get(); }

        // Only the first detail part of an asset queries the placement file. Keep the
        // small neighbourhood warm and rank the roots against a vertical segment so
        // flying next to the crown works as well as standing beside the trunk.
        void Gather(const math::Vector3& eye, Selection& selection, std::vector<Candidate>& candidates)
        {
            if (!m_file || !m_detail) return;
            const Header& h = m_file->header;
            const float radius = m_detail->radius;
            auto cell = [&](float coordinate, float origin, uint32_t extent)
            {
                const float v = std::floor((coordinate - origin) / h.cell_size);
                return static_cast<uint32_t>(std::clamp(v, 0.0f, static_cast<float>(extent - 1)));
            };
            if (!std::isfinite(eye.x) || !std::isfinite(eye.y) || !std::isfinite(eye.z)) return;
            const uint32_t left = cell(eye.x - radius, h.origin_x, h.columns);
            const uint32_t right = cell(eye.x + radius, h.origin_x, h.columns);
            const uint32_t top = cell(eye.z - radius, h.origin_z, h.rows);
            const uint32_t bottom = cell(eye.z + radius, h.origin_z, h.rows);
            const uint32_t first = top * h.columns + left, last = bottom * h.columns + right;
            if (first != m_first_cell || last != m_last_cell)
            {
                m_nearby.clear();
                m_first_cell = UINT32_MAX;
                std::vector<Instance> row;
                for (uint32_t z = top; z <= bottom; ++z)
                {
                    const uint32_t begin = m_file->offsets[z * h.columns + left];
                    const uint32_t end = m_file->offsets[z * h.columns + right + 1];
                    if (end - begin > 1024u * 1024u - m_nearby.size() || !Read(begin, end - begin, row)) return;
                    for (uint32_t i = 0; i < row.size(); ++i)
                        m_nearby.push_back({begin + i, row[i]});
                }
                m_first_cell = first;
                m_last_cell = last;
            }

            // Retain a selected root through small camera motions near a tie or the outer range.
            const float margin = std::min(2.0f, radius * 0.15f);
            for (const Root& root : m_nearby)
            {
                const Instance& v = root.transform;
                const float x = v.position_x - eye.x, z = v.position_z - eye.z;
                const float y = std::max({0.0f, v.position_y - eye.y, eye.y - v.position_y - m_detail->height * std::abs(v.scale_y)});
                const float d2 = x * x + y * y + z * z;
                if (!(d2 <= radius * radius)) continue;
                const bool retain = std::binary_search(m_selected.begin(), m_selected.end(), root.id);
                const float distance = std::sqrt(d2) - (retain ? margin : 0.0f);
                if (distance <= radius - margin)
                    candidates.push_back({&selection, &root, distance});
            }
        }

        static void Choose(std::vector<Candidate>& candidates)
        {
            std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b)
            {
                const auto& x = *a.selection->source;
                const auto& y = *b.selection->source;
                if (x.m_detail->group != y.m_detail->group) return x.m_detail->group < y.m_detail->group;
                if (a.distance != b.distance) return a.distance < b.distance;
                if (x.path != y.path) return x.path < y.path;
                return a.root->id < b.root->id;
            });
            uint32_t group = 0, used = 0;
            uint64_t cost = 0;
            for (const auto& c : candidates)
            {
                const Detail& d = *c.selection->source->m_detail;
                if (d.group != group) { group = d.group; used = 0; cost = 0; }
                if (used >= d.limit || cost + d.cost > d.budget) continue;
                c.selection->roots.push_back(*c.root);
                ++used;
                cost += d.cost;
            }
        }

        // Return true only when the caller must replace its resident transforms.
        bool Fetch(const math::Vector3& eye, std::vector<Instance>& values, const Selection* selection)
        {
            if (!m_file) return false;
            if (lod_distance < 0 && grid == 1)
            {
                if (m_cell == 0 || !Read(0, m_capacity, values)) return false;
                m_cell = 0;
                return true;
            }
            if (m_detail)
            {
                const size_t count = selection ? selection->roots.size() : 0;
                if (m_selected.size() == count && (!count || std::equal(m_selected.begin(), m_selected.end(), selection->roots.begin(),
                    [](uint32_t id, const Root& root) { return id == root.id; }))) return false;
                m_selected.clear();
                values.clear();
                if (!count) return true;
                for (const auto& root : selection->roots)
                {
                    m_selected.push_back(root.id);
                    if (m_detail->parts.empty())
                        values.push_back(root.transform);
                    else
                    {
                        const math::Matrix world = root.transform.GetMatrix();
                        for (const auto& part : m_detail->parts)
                            values.emplace_back().SetMatrix(part.GetMatrix() * world);
                    }
                }
                return true;
            }
            const Header& h = m_file->header;
            const int width = static_cast<int>(grid);
            auto cell = [width, &h](float p, float origin, int remainder, int extent)
            {
                const float center = std::floor((p - origin) / h.cell_size);
                if (!(center >= -width && center <= extent + width)) return -1;
                const int lower = static_cast<int>(center) - width / 2;
                return lower + ((remainder - lower) % width + width) % width;
            };
            const int x = cell(eye.x, h.origin_x, slot % grid, h.columns);
            const int z = cell(eye.z, h.origin_z, slot / grid, h.rows);
            const uint32_t id = x < 0 || z < 0 || static_cast<uint32_t>(x) >= h.columns || static_cast<uint32_t>(z) >= h.rows
                              ? UINT32_MAX : z * h.columns + x;
            if (id == UINT32_MAX)
            {
                if (m_cell == id) return false;
                m_cell = id;
                values.clear();
                m_selected.clear();
                return true;
            }
            const uint32_t first = m_file->offsets[id];
            const uint32_t end = m_file->offsets[id + 1];
            std::vector<uint32_t> hidden;
            if (selection)
                for (const auto& root : selection->roots)
                    if (root.id >= first && root.id < end) hidden.push_back(root.id);
            if (id == m_cell && hidden == m_selected) return false;
            if (!Read(first, end - first, values)) return false;
            m_cell = id;
            m_selected = std::move(hidden);
            // Descending erasure keeps the file indices valid until all replacements are removed.
            for (auto it = m_selected.rbegin(); it != m_selected.rend(); ++it)
                values.erase(values.begin() + (*it - first));
            return true;
        }
    };
}
