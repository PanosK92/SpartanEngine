/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ======
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
//=================

// finds meshes that carry more triangles than their size needs, and makes them lighter without changing how they look
//
// nothing in here touches the gpu, the world or the ui, so all of it can run on a worker thread. a treatment is
// never trusted on the simplifier's own error estimate, the distance between the two surfaces is measured afterwards
// and a result that moved further than it was allowed to is thrown away and tried again with less
namespace mesh_doctor
{
    // one vertex buffer and index buffer, a sub mesh of a .mesh file or a primitive of a gltf file
    struct Part
    {
        struct Attribute
        {
            std::string name;
            std::string type;
            uint32_t component_type = 0;
            bool normalized         = false;
            uint32_t offset         = 0;
            uint32_t size           = 0;
        };

        std::string name;
        std::vector<float> positions;    // xyz in file units
        std::vector<float> normals;      // xyz, empty when the file has none
        std::vector<float> uvs;          // uv, empty when the file has none
        std::vector<uint32_t> indices;
        std::vector<uint8_t> raw;        // every attribute of a vertex as it is stored, what gets written back
        uint32_t stride = 0;
        std::vector<Attribute> attributes;
        float metres_per_unit = 1.0f;
        float placement[12]   = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f }; // rows, where the part sits in the model, in metres
        uint32_t mesh         = 0;       // sub mesh index, or gltf mesh index
        uint32_t primitive    = 0;       // gltf primitive index
        std::string locked;              // why this part has to stay as it is, empty when it can be treated
        bool shiny            = false;   // paint, chrome or glass, a reflection shows the smallest dent so it never goes past the normal strength

        size_t VertexCount() const   { return positions.size() / 3; }
        size_t TriangleCount() const { return indices.size() / 3; }
        float Size() const;              // longest side in metres
    };

    struct Model
    {
        std::string path;                // the file the game uses
        std::string source;              // the file that was read, the kept original when this mesh was treated before
        std::vector<Part> parts;
        std::string locked;              // why the whole file has to stay as it is

        size_t VertexCount() const;
        size_t TriangleCount() const;
        float Size() const;              // longest side in metres, all parts where they belong
    };

    struct TreatedPart
    {
        std::vector<uint32_t> indices;       // into the new vertices
        std::vector<uint32_t> vertex_source; // the original vertex each new vertex is a copy of
        std::vector<float> moved;            // per original vertex, how far the surface is from it now, in metres
        float moved_max    = 0.0f;           // metres, measured both ways
        float bend_degrees = 0.0f;           // how much the shading turned, the 99th percentile
        bool changed       = false;
    };

    struct Treatment
    {
        std::vector<TreatedPart> parts;
        float tolerance      = 0.0f;         // metres
        uint64_t triangles   = 0;
        uint64_t vertices    = 0;
        float moved_max      = 0.0f;
        float bend_degrees   = 0.0f;
    };

    enum class Verdict
    {
        Unchecked, // counted, the possible saving is not known yet
        Healthy,
        Heavy,     // a quarter or more can go
        Critical,  // half or more can go, and it is a lot
        Treated,
        Locked
    };

    struct Entry
    {
        std::string path;
        std::string name;
        std::string folder;
        std::string locked;
        uint64_t bytes            = 0;
        int64_t write_time        = 0;
        uint64_t triangles        = 0;
        uint64_t vertices         = 0;
        uint32_t parts            = 0;
        float size                = 0.0f; // longest side in metres
        float area                = 0.0f; // surface in square metres
        float edge                = 0.0f; // average triangle side in metres
        float density             = 0.0f; // 1 is what the size needs, 10 is ten times more than that
        uint32_t uses             = 0;    // how often the open world draws it
        // what a treatment at the default strength gives
        bool checked              = false;
        uint64_t light_triangles  = 0;
        uint64_t light_vertices   = 0;
        float moved_max           = 0.0f;
        float bend_degrees        = 0.0f;
        float tolerance           = 0.0f;
        // set when the file on disk is one of our results
        bool treated              = false;
        uint64_t original_triangles = 0;
        uint64_t original_vertices  = 0;
        uint64_t original_bytes     = 0;

        uint64_t SavedTriangles() const { return !treated && checked && light_triangles < triangles ? triangles - light_triangles : 0; }
        float SavedShare() const        { return triangles ? static_cast<float>(SavedTriangles()) / static_cast<float>(triangles) : 0.0f; }
        Verdict GetVerdict() const;
    };

    struct TextureEntry
    {
        std::string path;
        std::string duplicate_of;
        uint32_t width  = 0;
        uint32_t height = 0;
        uint64_t bytes  = 0;
        bool oversized  = false;
    };

    struct Progress
    {
        std::atomic<uint32_t> done{0};
        std::atomic<uint32_t> total{0};
        std::atomic<bool> cancel{false};
    };

    const char* verdict_name(Verdict verdict);

    // how far a surface may move on something this big, in metres, small enough that it cannot be seen
    float default_tolerance(float size_metres);

    // every mesh and model file under the project's content folders, with counts, size and density
    std::vector<Entry> scan(Progress& progress);
    // fills in what a treatment would save, results are remembered on disk so only new or changed files are worked on
    void check(std::vector<Entry>& entries, Progress& progress);
    // textures with their size, larger than 4k ones and exact copies are marked
    std::vector<TextureEntry> scan_textures(Progress& progress);

    // from_original reads the kept original of a treated file, so treating twice never adds up
    bool load(const std::string& path, Model& model, std::string& error, bool from_original = true);
    // the tolerance is for the model as a whole, a part that is smaller than it gets a tighter one of its own
    Treatment treat(const Model& model, float tolerance, bool parallel, const std::atomic<bool>* cancel = nullptr);
    // writes the treated geometry over the file, the original is kept first
    bool save(const Model& model, const Treatment& treatment, std::string& error);
    bool has_original(const std::string& path);
    bool restore(const std::string& path, std::string& error);

    // refreshes counts and the treated state of one entry after its file changed
    void refresh(Entry& entry);
}
