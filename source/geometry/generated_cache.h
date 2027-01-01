/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>
#include <map>
#include <mutex>
#include <sstream>
#include <span>

namespace spartan::generated_cache
{
    struct Statistics { uint64_t hits = 0, missing = 0, invalid = 0; double milliseconds = 0; };
    inline std::mutex statistics_mutex;
    inline std::map<std::string, Statistics> statistics;
    inline auto session_started = std::filesystem::file_time_type::clock::now();
    void ClearTouched();
    inline void ResetStatistics()
    {
        std::lock_guard lock(statistics_mutex);
        statistics.clear();
        session_started = std::filesystem::file_time_type::clock::now();
        ClearTouched();
    }
    inline std::vector<std::string> GetStatistics()
    {
        std::lock_guard lock(statistics_mutex);
        std::vector<std::string> lines;
        for (const auto& [category, stats] : statistics)
        {
            std::ostringstream line;
            line << category << ": " << stats.hits << " hits, " << stats.missing
                 << " missing/changed keys, " << stats.invalid << " invalid files, "
                 << stats.milliseconds << " ms accumulated cache reads";
            lines.push_back(line.str());
        }
        return lines;
    }
    struct ReadMeasurement
    {
        std::string category;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        bool hit = false, missing = false;
        ~ReadMeasurement()
        {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            std::lock_guard lock(statistics_mutex);
            auto& stats = statistics[category];
            if (hit) ++stats.hits;
            else if (missing) ++stats.missing;
            else ++stats.invalid;
            stats.milliseconds += ms;
        }
    };

    // Fast bulk hashing for derived payloads. The incremental Hash below keeps
    // existing recipe keys stable, so old geometry bakes remain reusable.
    uint64_t HashBytes(const void* data, size_t size);
    void LoadChecksumIndex(const std::string& resources);
    void SaveChecksumIndex(const std::string& resources);
    void OpenPack(const std::string& resources);
    void ClosePack();
    void FinishSession(const std::string& resources);

    // Version the caller's key when changing a generator or its binary layout.
    struct Hash
    {
        uint64_t value = 14695981039346656037ull;
        void Bytes(const void* data, size_t size)
        {
            const auto* bytes = static_cast<const uint8_t*>(data);
            for (size_t i = 0; i < size; i++) value = (value ^ bytes[i]) * 1099511628211ull;
        }
        template<typename T> void Add(const T& v)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            Bytes(&v, sizeof(v));
        }
        void Add(const std::string& v) { Add(static_cast<uint64_t>(v.size())); Bytes(v.data(), v.size()); }
        template<typename T> void Add(const std::vector<T>& v)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            Add(static_cast<uint64_t>(v.size())); Bytes(v.data(), v.size() * sizeof(T));
        }
    };

    // Takes the same things as Hash and reads them at bulk speed. For new keys, the values differ from those of Hash.
    struct BulkHash
    {
        std::vector<uint8_t> bytes;
        void Bytes(const void* data, size_t size)
        {
            uint64_t digest = 0;
            if (size > 256)
            {
                digest = HashBytes(data, size);
                data   = &digest;
                size   = sizeof(digest);
            }
            const auto* source = static_cast<const uint8_t*>(data);
            bytes.insert(bytes.end(), source, source + size);
        }
        template<typename T> void Add(const T& v)
        {
            static_assert(std::is_trivially_copyable_v<T>);
            Bytes(&v, sizeof(v));
        }
        void Add(const std::string& v) { Add(static_cast<uint64_t>(v.size())); Bytes(v.data(), v.size()); }
        uint64_t Value() const { return HashBytes(bytes.data(), bytes.size()); }
    };

    inline std::filesystem::path Root(const std::string& resources)
    {
        std::filesystem::path folder(resources);
        if (folder.filename().empty())
            folder = folder.parent_path();
        return std::filesystem::path("cache/generated") / (folder == "." ? "game" : folder.filename());
    }

    inline std::filesystem::path Path(const std::string& world_resources, const char* category, uint64_t key)
    {
        if (world_resources.empty()) return {};
        return Root(world_resources) / category / (std::to_string(key) + ".bin");
    }

    inline constexpr uint64_t maximum_payload_size = 512ull * 1024 * 1024 - 16;
    // The byte codec also accepts the original uncompressed cache format.
    bool ReadPayload(const std::filesystem::path& path, uint64_t key, std::vector<uint8_t>& bytes);
    void WritePayload(const std::filesystem::path& path, uint64_t key, const std::vector<uint8_t>& bytes);
    // Finds an entry without reading it, and keeps it alive like a read does.
    bool Contains(const std::filesystem::path& path, uint64_t key);
    // Keeps a file alive that is read without going through Load, like the terrain tiles.
    void Touch(const std::filesystem::path& path);
    struct MaintenanceResult { uint64_t removed = 0, bytes_removed = 0, bytes_written = 0, live_bytes = 0; double milliseconds = 0; };
    inline constexpr uint64_t default_budget = 6ull * 1024 * 1024 * 1024;
    // Drops what has not been needed for a while, then the least recently used until the rest fits.
    // This session's working set always stays, otherwise a large world would rebuild on every load.
    // Only a closing session compacts packs, a save just stores what is new.
    MaintenanceResult Maintain(const std::string& world_resources, uint64_t budget = default_budget, bool closing = false);

    template<typename... Vectors> bool Decode(std::span<const uint8_t> bytes, Vectors&... output) try
    {
        size_t cursor = 0;
        auto read = [&](auto& values)
        {
            using T = typename std::decay_t<decltype(values)>::value_type;
            static_assert(std::is_trivially_copyable_v<T>);
            if (bytes.size() - cursor < sizeof(uint64_t)) return false;
            uint64_t count;
            memcpy(&count, bytes.data() + cursor, sizeof(count)); cursor += sizeof(count);
            if (count > (bytes.size() - cursor) / sizeof(T)) return false;
            values.resize(static_cast<size_t>(count));
            if (count) memcpy(values.data(), bytes.data() + cursor, values.size() * sizeof(T));
            cursor += values.size() * sizeof(T);
            return true;
        };
        std::tuple<std::decay_t<Vectors>...> loaded;
        if (!std::apply([&](auto&... values) { return (read(values) && ...); }, loaded) || cursor != bytes.size()) return false;
        std::tie(output...) = std::move(loaded);
        return true;
    }
    catch (const std::exception&) { return false; }

    template<typename... Vectors> bool Load(const std::filesystem::path& path, uint64_t key, Vectors&... output) try
    {
        if (path.empty()) return false;
        ReadMeasurement measurement{path.parent_path().filename().string()};
        std::vector<uint8_t> bytes;
        if (!ReadPayload(path, key, bytes))
        {
            std::error_code error;
            measurement.missing = !std::filesystem::exists(path, error);
            return false;
        }
        measurement.hit = Decode(bytes, output...);
        return measurement.hit;
    }
    catch (const std::exception&) { return false; }

    // Like Load, but the lists stay where they were unpacked. For large results that are copied to their own place anyway.
    // The spans point into bytes, a list must not need a coarser alignment than the ones before it leave.
    template<typename... T> bool LoadView(const std::filesystem::path& path, uint64_t key, std::vector<uint8_t>& bytes, std::span<const T>&... output) try
    {
        if (path.empty()) return false;
        ReadMeasurement measurement{path.parent_path().filename().string()};
        if (!ReadPayload(path, key, bytes))
        {
            std::error_code error;
            measurement.missing = !std::filesystem::exists(path, error);
            return false;
        }
        size_t cursor = 0;
        auto read = [&]<typename Value>(std::span<const Value>& values)
        {
            static_assert(std::is_trivially_copyable_v<Value>);
            if (bytes.size() - cursor < sizeof(uint64_t)) return false;
            uint64_t count;
            memcpy(&count, bytes.data() + cursor, sizeof(count)); cursor += sizeof(count);
            if (count > (bytes.size() - cursor) / sizeof(Value) || cursor % alignof(Value)) return false;
            values = {reinterpret_cast<const Value*>(bytes.data() + cursor), static_cast<size_t>(count)};
            cursor += values.size_bytes();
            return true;
        };
        measurement.hit = (read(output) && ...) && cursor == bytes.size();
        return measurement.hit;
    }
    catch (const std::exception&) { return false; }

    template<typename... Vectors> std::vector<uint8_t> Encode(const Vectors&... input)
    {
        size_t total = 0;
        auto measure = [&](const auto& values)
        {
            using T = typename std::decay_t<decltype(values)>::value_type;
            static_assert(std::is_trivially_copyable_v<T>);
            if (maximum_payload_size - total < sizeof(uint64_t) ||
                values.size() > (maximum_payload_size - total - sizeof(uint64_t)) / sizeof(T))
                return false;
            total += sizeof(uint64_t) + values.size() * sizeof(T);
            return true;
        };
        if (!(measure(input) && ...)) return {};

        // Page edits encode several arrays per refinement. Allocate once so
        // appending meshlet data never recopies the vertices and indices.
        std::vector<uint8_t> bytes(total);
        size_t cursor = 0;
        auto append = [&](const auto& values)
        {
            const uint64_t count = values.size();
            const size_t size = values.size() * sizeof(typename std::decay_t<decltype(values)>::value_type);
            memcpy(bytes.data() + cursor, &count, sizeof(count));
            cursor += sizeof(count);
            if (size) memcpy(bytes.data() + cursor, values.data(), size);
            cursor += size;
        };
        (append(input), ...);
        return bytes;
    }

    template<typename... Vectors> void Save(const std::filesystem::path& path, uint64_t key, const Vectors&... input) try
    {
        if (path.empty()) return;
        auto bytes = Encode(input...);
        if (!bytes.empty()) WritePayload(path, key, bytes);
    }
    catch (const std::exception&) {} // Allocation/storage failure must not fail a world save.
}
