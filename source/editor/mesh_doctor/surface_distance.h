/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ======
#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <vector>
//=================

namespace mesh_doctor
{
    inline double triangle_area(const float* a, const float* b, const float* c)
    {
        const double u[3] = { double(b[0]) - a[0], double(b[1]) - a[1], double(b[2]) - a[2] };
        const double v[3] = { double(c[0]) - a[0], double(c[1]) - a[1], double(c[2]) - a[2] };
        const double x    = u[1] * v[2] - u[2] * v[1];
        const double y    = u[2] * v[0] - u[0] * v[2];
        const double z    = u[0] * v[1] - u[1] * v[0];
        return 0.5 * std::sqrt(x * x + y * y + z * z);
    }

    // answers how far a point is from a surface, a box tree over the triangles
    class SurfaceDistance
    {
    public:
        SurfaceDistance(const std::vector<float>& positions, const std::vector<uint32_t>& indices) : m_positions(positions), m_indices(indices)
        {
            const uint32_t count = static_cast<uint32_t>(indices.size() / 3);
            m_order.resize(count);
            m_centres.resize(count * size_t(3));
            for (uint32_t i = 0; i < count; i++)
            {
                m_order[i] = i;
                for (int axis = 0; axis < 3; axis++)
                {
                    m_centres[i * size_t(3) + axis] = (Corner(i, 0)[axis] + Corner(i, 1)[axis] + Corner(i, 2)[axis]) / 3.0f;
                }
            }
            m_nodes.reserve(count / 2 + 1);
            if (count)
            {
                Build(0, count);
            }
            std::vector<float>().swap(m_centres);
        }

        // a point further away than the horizon comes back as infinitely far, which is all a yes or no question needs
        float Distance(const float* point, const float horizon = FLT_MAX) const
        {
            float best = horizon < 1e18f ? horizon * horizon * 1.0001f : FLT_MAX;
            const float start = best;
            Search(point, best, [&](const uint32_t, const float distance, const float*) { best = std::min(best, distance); return false; });
            return best < start ? std::sqrt(best) : FLT_MAX;
        }

        // the first triangle that is close enough settles it
        bool Within(const float* point, const float limit) const
        {
            const float reach = limit * limit;
            bool found        = false;
            Search(point, reach, [&](const uint32_t, const float distance, const float*) { found = distance <= reach; return found; });
            return found;
        }

        // the number of the closest triangle, in the order they were given
        uint32_t Nearest(const float* point) const
        {
            float best       = FLT_MAX;
            uint32_t closest = 0;
            Search(point, best, [&](const uint32_t triangle, const float distance, const float*)
            {
                if (distance < best)
                {
                    best    = distance;
                    closest = triangle;
                }
                return false;
            });
            return closest;
        }

        // also how well the shading there agrees with the given normal, 1 is the same direction. on an edge or a corner
        // several triangles are equally close, the one that agrees best is the one the point belongs to
        float DistanceAndFacing(const float* point, const float* normal, const std::vector<float>& normals, const float slack, float& facing, const float horizon = FLT_MAX) const
        {
            const float nearest = Distance(point, horizon);
            facing              = -1.0f;
            if (nearest == FLT_MAX)
            {
                return nearest;
            }
            const float reach = (nearest + slack) * (nearest + slack);
            Search(point, reach, [&](const uint32_t triangle, const float distance, const float* weights)
            {
                if (distance > reach)
                {
                    return false;
                }
                float blended[3] = { 0.0f, 0.0f, 0.0f };
                for (int corner = 0; corner < 3; corner++)
                {
                    const float* value = &normals[m_indices[triangle * size_t(3) + corner] * size_t(3)];
                    for (int axis = 0; axis < 3; axis++)
                    {
                        blended[axis] += value[axis] * weights[corner];
                    }
                }
                const float length = std::sqrt(blended[0] * blended[0] + blended[1] * blended[1] + blended[2] * blended[2]);
                if (length > 1e-6f)
                {
                    facing = std::max(facing, (blended[0] * normal[0] + blended[1] * normal[1] + blended[2] * normal[2]) / length);
                }
                return facing > 0.99999f;
            });
            return nearest;
        }

    private:
        struct Node
        {
            float low[3];
            float high[3];
            uint32_t first = 0; // first triangle of a leaf, or the second child
            uint32_t count = 0; // zero for a branch, whose first child follows it
        };

        const float* Corner(const uint32_t triangle, const int corner) const
        {
            return &m_positions[m_indices[triangle * size_t(3) + corner] * size_t(3)];
        }

        uint32_t Build(const uint32_t begin, const uint32_t end)
        {
            const uint32_t index = static_cast<uint32_t>(m_nodes.size());
            m_nodes.emplace_back();
            Node node;
            float centre_low[3], centre_high[3];
            for (int axis = 0; axis < 3; axis++)
            {
                node.low[axis] = centre_low[axis] = FLT_MAX;
                node.high[axis] = centre_high[axis] = -FLT_MAX;
            }
            for (uint32_t i = begin; i < end; i++)
            {
                for (int axis = 0; axis < 3; axis++)
                {
                    for (int corner = 0; corner < 3; corner++)
                    {
                        node.low[axis]  = std::min(node.low[axis], Corner(m_order[i], corner)[axis]);
                        node.high[axis] = std::max(node.high[axis], Corner(m_order[i], corner)[axis]);
                    }
                    const float centre = m_centres[m_order[i] * size_t(3) + axis];
                    centre_low[axis]   = std::min(centre_low[axis], centre);
                    centre_high[axis]  = std::max(centre_high[axis], centre);
                }
            }
            if (end - begin <= 4)
            {
                node.first     = begin;
                node.count     = end - begin;
                m_nodes[index] = node;
                return index;
            }
            int axis = 0;
            for (int i = 1; i < 3; i++)
            {
                if (centre_high[i] - centre_low[i] > centre_high[axis] - centre_low[axis])
                {
                    axis = i;
                }
            }
            const uint32_t middle = (begin + end) / 2;
            std::nth_element(m_order.begin() + begin, m_order.begin() + middle, m_order.begin() + end, [&](const uint32_t a, const uint32_t b)
            {
                return m_centres[a * size_t(3) + axis] < m_centres[b * size_t(3) + axis];
            });
            Build(begin, middle);
            node.first     = Build(middle, end);
            node.count     = 0;
            m_nodes[index] = node;
            return index;
        }

        static float BoxDistance(const Node& node, const float* point)
        {
            float sum = 0.0f;
            for (int axis = 0; axis < 3; axis++)
            {
                const float outside = std::max({ node.low[axis] - point[axis], point[axis] - node.high[axis], 0.0f });
                sum += outside * outside;
            }
            return sum;
        }

        // the visitor returns true once it has seen enough
        template<typename Visit>
        void Search(const float* point, const float& bound, Visit&& visit) const
        {
            if (m_nodes.empty())
            {
                return;
            }
            uint32_t stack[96];
            int depth      = 0;
            stack[depth++] = 0;
            while (depth)
            {
                const uint32_t index = stack[--depth];
                const Node& node     = m_nodes[index];
                if (BoxDistance(node, point) > bound)
                {
                    continue;
                }
                if (node.count)
                {
                    for (uint32_t i = 0; i < node.count; i++)
                    {
                        float weights[3];
                        const uint32_t triangle = m_order[node.first + i];
                        const float distance    = TriangleDistance(point, Corner(triangle, 0), Corner(triangle, 1), Corner(triangle, 2), weights);
                        if (visit(triangle, distance, weights))
                        {
                            return;
                        }
                    }
                    continue;
                }
                const bool left_first = BoxDistance(m_nodes[index + 1], point) <= BoxDistance(m_nodes[node.first], point);
                stack[depth++]        = left_first ? node.first : index + 1;
                stack[depth++]        = left_first ? index + 1 : node.first;
            }
        }

        // squared, with the weights of the closest point, see real time collision detection by christer ericson
        static float TriangleDistance(const float* p, const float* a, const float* b, const float* c, float* weights)
        {
            float ab[3], ac[3], ap[3], bp[3], cp[3];
            for (int i = 0; i < 3; i++)
            {
                ab[i] = b[i] - a[i];
                ac[i] = c[i] - a[i];
                ap[i] = p[i] - a[i];
                bp[i] = p[i] - b[i];
                cp[i] = p[i] - c[i];
            }
            auto dot       = [](const float* u, const float* v) { return u[0] * v[0] + u[1] * v[1] + u[2] * v[2]; };
            const float d1 = dot(ab, ap), d2 = dot(ac, ap), d3 = dot(ab, bp), d4 = dot(ac, bp), d5 = dot(ab, cp), d6 = dot(ac, cp);
            const float va = d3 * d6 - d5 * d4, vb = d5 * d2 - d1 * d6, vc = d1 * d4 - d3 * d2;
            float v = 0.0f, w = 0.0f;
            if (d1 <= 0.0f && d2 <= 0.0f)
            {
            }
            else if (d3 >= 0.0f && d4 <= d3)
            {
                v = 1.0f;
            }
            else if (d6 >= 0.0f && d5 <= d6)
            {
                w = 1.0f;
            }
            else if (vc <= 0.0f && d1 >= 0.0f && d3 <= 0.0f)
            {
                v = d1 / std::max(d1 - d3, FLT_MIN);
            }
            else if (vb <= 0.0f && d2 >= 0.0f && d6 <= 0.0f)
            {
                w = d2 / std::max(d2 - d6, FLT_MIN);
            }
            else if (va <= 0.0f && d4 - d3 >= 0.0f && d5 - d6 >= 0.0f)
            {
                w = (d4 - d3) / std::max((d4 - d3) + (d5 - d6), FLT_MIN);
                v = 1.0f - w;
            }
            else
            {
                const float sum = va + vb + vc;
                v = vb / sum;
                w = vc / sum;
            }
            weights[0] = 1.0f - v - w;
            weights[1] = v;
            weights[2] = w;
            float sum  = 0.0f;
            for (int i = 0; i < 3; i++)
            {
                const float offset = ap[i] - ab[i] * v - ac[i] * w;
                sum += offset * offset;
            }
            return sum;
        }

        const std::vector<float>& m_positions;
        const std::vector<uint32_t>& m_indices;
        std::vector<uint32_t> m_order;
        std::vector<float> m_centres;
        std::vector<Node> m_nodes;
    };
}
