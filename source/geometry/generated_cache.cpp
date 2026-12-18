// Copyright(c) 2015-2026 Panos Karabelas
// Licensed under the Spartan Engine License. See license.md in the repository root.
// https://github.com/PanosK92/SpartanEngine/blob/master/license.md
// Commercial use requires written permission and negotiated payment terms.
// SPDX-License-Identifier: MIT

#include "pch.h"
#include "generated_cache.h"
#include "../../third_party/lz4/lz4.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <SDL3/SDL_iostream.h>
#if defined(_WIN32)
#include <windows.h>
#endif
#if defined(__EMSCRIPTEN__)
// xxhash includes this inside extern "C" on wasm, emscripten's version carries templates, so it goes in first
#include <arm_neon.h>
#endif
#define XXH_INLINE_ALL
#include "../../third_party/xxhash/xxhash.h"

namespace spartan::generated_cache
{
    uint64_t HashBytes(const void* data, size_t size) { return XXH3_64bits(data, size); }

    namespace
    {
        constexpr uint64_t magic      = 0x3145484341435053ull; // SPCACHE1
        constexpr uint32_t version    = 2;
        constexpr size_t header_size  = 40;
        constexpr uint64_t pack_magic = 0x31304B4341505053ull; // SPPACK01
        constexpr uint32_t pack_ver   = 1;

        struct PackHeader
        {
            uint64_t magic        = pack_magic;
            uint32_t version      = pack_ver;
            uint32_t entry_count  = 0;
            uint64_t index_offset = 0;
        };

        struct PackEntry
        {
            uint64_t id_hash     = 0;
            uint64_t key         = 0;
            uint64_t offset      = 0;
            uint64_t stored_size = 0;
            uint64_t raw_size    = 0;
            uint64_t checksum    = 0;
            uint32_t codec       = 0;
            uint32_t reserved    = 0;
        };

        struct MappedPack
        {
            std::string root_normalized;
            std::filesystem::path pack_path;
            uint64_t file_size = 0;
#if defined(_WIN32)
            HANDLE file_handle = INVALID_HANDLE_VALUE;
            const uint8_t* view = nullptr;
#else
            std::vector<uint8_t> fallback_data;
#endif
            std::unordered_map<uint64_t, PackEntry> index;

            bool IsOpen() const
            {
#if defined(_WIN32)
                return file_handle != INVALID_HANDLE_VALUE && !index.empty();
#else
                return !fallback_data.empty() && !index.empty();
#endif
            }

            bool ReadAt(uint64_t offset, void* dst, size_t size) const
            {
                if (size == 0)
                {
                    return true;
                }
                if (offset > file_size || size > file_size - offset)
                {
                    return false;
                }
#if defined(_WIN32)
                if (view)
                {
                    memcpy(dst, view + offset, size);
                    return true;
                }
                // Fall back to overlapped reads if a view cannot be reserved.
                struct LocalEvent
                {
                    HANDLE h = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                    ~LocalEvent() { if (h) CloseHandle(h); }
                };
                thread_local LocalEvent local_event;
                if (!local_event.h)
                {
                    return false;
                }

                uint8_t* out  = static_cast<uint8_t*>(dst);
                size_t done   = 0;
                while (done < size)
                {
                    const uint64_t pos = offset + done;
                    const DWORD chunk  = static_cast<DWORD>(std::min<size_t>(size - done, 64u * 1024u * 1024u));
                    OVERLAPPED ov      = {};
                    ov.Offset          = static_cast<DWORD>(pos & 0xFFFFFFFFull);
                    ov.OffsetHigh      = static_cast<DWORD>(pos >> 32);
                    ov.hEvent          = local_event.h;

                    DWORD bytes_read = 0;
                    BOOL ok = ReadFile(file_handle, out + done, chunk, &bytes_read, &ov);
                    if (!ok)
                    {
                        if (GetLastError() != ERROR_IO_PENDING)
                        {
                            return false;
                        }
                        if (!GetOverlappedResult(file_handle, &ov, &bytes_read, TRUE))
                        {
                            return false;
                        }
                    }
                    if (bytes_read == 0)
                    {
                        return false;
                    }
                    done += bytes_read;
                }
                return true;
#else
                memcpy(dst, fallback_data.data() + offset, size);
                return true;
#endif
            }

            void Close()
            {
                index.clear();
#if defined(_WIN32)
                if (view)
                {
                    UnmapViewOfFile(view);
                    view = nullptr;
                }
                if (file_handle != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(file_handle);
                    file_handle = INVALID_HANDLE_VALUE;
                }
#else
                fallback_data.clear();
#endif
                file_size = 0;
                root_normalized.clear();
                pack_path.clear();
            }

            ~MappedPack() { Close(); }
        };

        std::array<std::shared_mutex, 64> file_mutexes;
        std::shared_mutex pack_mutex;
        MappedPack active_pack;
        std::atomic<bool> has_session_writes = false;
        std::shared_mutex written_mutex;
        std::unordered_set<uint64_t> session_written;

        std::mutex maintenance_mutex;
        std::atomic<uint32_t> loose_hits = 0;
        constexpr uint64_t max_pack_entry_bytes = 2ull * 1024 * 1024;    // Giant files are already 1 fast sequential read
        // The resident working set can exceed the maintenance budget. Mapped
        // packs only fault pages on demand. Keep the in-memory fallback bounded.
#if defined(_WIN64)
        constexpr uint64_t max_pack_total_bytes = 8ull * 1024 * 1024 * 1024;
#else
        constexpr uint64_t max_pack_total_bytes = 2ull * 1024 * 1024 * 1024;
#endif
        std::atomic<uint64_t> serial = 0;
        std::mutex checksum_mutex;
        std::map<std::pair<uint64_t, uint64_t>, uint64_t> legacy_checksums;
        struct ChecksumEntry { uint64_t original, size, fast; };

        // Sharded touched set avoids lock contention across 20 worker threads on cache hits.
        constexpr size_t touched_shards = 16;
        struct TouchedShard
        {
            std::mutex mutex;
            std::unordered_set<uint64_t> ids;
        };
        std::array<TouchedShard, touched_shards> session_touched;

        std::string NormalizeRoot(const std::filesystem::path& root)
        {
            std::error_code error;
            std::filesystem::path p = root.lexically_normal();
            std::string s           = p.generic_string();
            while (!s.empty() && s.back() == '/')
            {
                s.pop_back();
            }
#if defined(_WIN32)
            for (char& c : s)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(c + ('a' - 'A'));
                }
            }
#endif
            return s;
        }

        // Fast zero-allocation hash of "<category>/<filename>" (lowercased ASCII).
        uint64_t PathIdentityHash(const std::filesystem::path& path)
        {
            const auto& native = path.native();
            const size_t len   = native.size();
            size_t last_sep    = len;
            for (size_t i = len; i > 0; --i)
            {
                const auto ch = native[i - 1];
                if (ch == '/' || ch == '\\')
                {
                    last_sep = i - 1;
                    break;
                }
            }
            size_t prev_sep = 0;
            bool has_prev   = false;
            if (last_sep < len)
            {
                for (size_t i = last_sep; i > 0; --i)
                {
                    const auto ch = native[i - 1];
                    if (ch == '/' || ch == '\\')
                    {
                        prev_sep = i;
                        has_prev = true;
                        break;
                    }
                }
            }
            char buffer[256];
            size_t out = 0;
            if (last_sep < len)
            {
                const size_t cat_begin = has_prev ? prev_sep : 0;
                for (size_t i = cat_begin; i < last_sep && out + 1 < sizeof(buffer); ++i)
                {
                    char c = static_cast<char>(native[i]);
                    if (c >= 'A' && c <= 'Z')
                    {
                        c = static_cast<char>(c + ('a' - 'A'));
                    }
                    buffer[out++] = c;
                }
                if (out + 1 < sizeof(buffer))
                {
                    buffer[out++] = '/';
                }
                for (size_t i = last_sep + 1; i < len && out < sizeof(buffer); ++i)
                {
                    char c = static_cast<char>(native[i]);
                    if (c >= 'A' && c <= 'Z')
                    {
                        c = static_cast<char>(c + ('a' - 'A'));
                    }
                    buffer[out++] = c;
                }
            }
            else
            {
                for (size_t i = 0; i < len && out < sizeof(buffer); ++i)
                {
                    char c = static_cast<char>(native[i]);
                    if (c >= 'A' && c <= 'Z')
                    {
                        c = static_cast<char>(c + ('a' - 'A'));
                    }
                    buffer[out++] = c;
                }
            }
            return HashBytes(buffer, out);
        }

        std::shared_mutex& FileMutex(uint64_t id_hash)
        {
            return file_mutexes[id_hash % file_mutexes.size()];
        }

        void MarkTouchedId(uint64_t id)
        {
            auto& shard = session_touched[id % touched_shards];
            std::lock_guard lock(shard.mutex);
            shard.ids.insert(id);
        }

        void MarkTouched(const std::filesystem::path& path)
        {
            MarkTouchedId(PathIdentityHash(path));
        }

        bool IsSessionWritten(uint64_t id)
        {
            if (!has_session_writes.load(std::memory_order_acquire))
            {
                return false;
            }
            std::shared_lock lock(written_mutex);
            return session_written.contains(id);
        }

        void MarkSessionWritten(uint64_t id)
        {
            {
                std::unique_lock lock(written_mutex);
                session_written.insert(id);
            }
            has_session_writes.store(true, std::memory_order_release);
        }

        bool OpenPackFile(const std::filesystem::path& cache_root, MappedPack& out)
        {
            out.Close();
            const std::filesystem::path pack_path = cache_root / "world.pack";
#if defined(_WIN32)
            HANDLE file = CreateFileW(pack_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED | FILE_FLAG_RANDOM_ACCESS, nullptr);
            if (file == INVALID_HANDLE_VALUE)
            {
                return false;
            }
            LARGE_INTEGER size_li = {};
            if (!GetFileSizeEx(file, &size_li) || size_li.QuadPart < static_cast<LONGLONG>(sizeof(PackHeader)))
            {
                CloseHandle(file);
                return false;
            }
            out.file_handle = file;
            out.file_size   = static_cast<uint64_t>(size_li.QuadPart);
            if (HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr))
            {
                out.view = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
                CloseHandle(mapping);
            }
#else
            std::ifstream stream(pack_path, std::ios::binary | std::ios::ate);
            if (!stream)
            {
                return false;
            }
            const std::streamoff size = stream.tellg();
            if (size < static_cast<std::streamoff>(sizeof(PackHeader)))
            {
                return false;
            }
            stream.seekg(0);
            out.fallback_data.resize(static_cast<size_t>(size));
            if (!stream.read(reinterpret_cast<char*>(out.fallback_data.data()), size))
            {
                out.fallback_data.clear();
                return false;
            }
            out.file_size = static_cast<uint64_t>(size);
#endif
            PackHeader header;
            if (!out.ReadAt(0, &header, sizeof(header)))
            {
                out.Close();
                return false;
            }
            if (header.magic != pack_magic || header.version != pack_ver || header.index_offset < sizeof(PackHeader) || header.index_offset > out.file_size)
            {
                out.Close();
                return false;
            }
            const uint64_t index_bytes = static_cast<uint64_t>(header.entry_count) * sizeof(PackEntry);
            if (header.index_offset + index_bytes > out.file_size)
            {
                out.Close();
                return false;
            }
            std::vector<PackEntry> raw_index(header.entry_count);
            if (index_bytes > 0 && !out.ReadAt(header.index_offset, raw_index.data(), static_cast<size_t>(index_bytes)))
            {
                out.Close();
                return false;
            }
            out.index.reserve(header.entry_count);
            for (const PackEntry& entry : raw_index)
            {
                if (entry.offset < sizeof(PackHeader) || entry.offset > header.index_offset ||
                    entry.stored_size > header.index_offset - entry.offset || entry.stored_size > maximum_payload_size ||
                    entry.raw_size > maximum_payload_size || entry.codec > 1 || (!entry.codec && entry.raw_size != entry.stored_size))
                {
                    out.Close();
                    return false;
                }
                out.index[entry.id_hash] = entry;
            }
            out.root_normalized = NormalizeRoot(cache_root);
            out.pack_path       = pack_path;
            return true;
        }

        bool PathMatchesNormalizedRoot(const std::filesystem::path& file_path, const std::string& root_normalized)
        {
            const auto& native = file_path.native();
            const size_t len   = native.size();
            // Strip "/<category>/<filename>" (two trailing path components) without allocating
            size_t slashes = 0;
            size_t end     = len;
            for (size_t i = len; i > 0; --i)
            {
                const auto ch = native[i - 1];
                if (ch == '/' || ch == '\\')
                {
                    ++slashes;
                    if (slashes == 2)
                    {
                        end = i - 1;
                        break;
                    }
                }
            }
            if (slashes < 2)
            {
                return false;
            }
            // Fast path: direct character-by-character match ignoring slash direction and ASCII case on Windows
            if (end == root_normalized.size())
            {
                bool match = true;
                for (size_t i = 0; i < end; ++i)
                {
                    char c = static_cast<char>(native[i]);
                    if (c == '\\') c = '/';
#if defined(_WIN32)
                    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
#endif
                    if (c != root_normalized[i])
                    {
                        match = false;
                        break;
                    }
                }
                if (match)
                {
                    return true;
                }
            }
            return NormalizeRoot(file_path.parent_path().parent_path()) == root_normalized;
        }

        bool TryReadFromPack(const std::filesystem::path& path, uint64_t id_hash, uint64_t key, std::vector<uint8_t>& bytes)
        {
            if (IsSessionWritten(id_hash))
            {
                return false;
            }

            std::shared_lock lock(pack_mutex);
            if (!active_pack.IsOpen())
            {
                return false;
            }

            const auto found = active_pack.index.find(id_hash);
            if (found == active_pack.index.end())
            {
                return false;
            }
            const PackEntry& entry = found->second;
            if (entry.key != key)
            {
                return false;
            }

            if (!PathMatchesNormalizedRoot(path, active_pack.root_normalized))
            {
                return false;
            }

            std::vector<uint8_t> decoded(static_cast<size_t>(entry.raw_size));
            if (entry.codec == 1)
            {
                std::vector<uint8_t> compressed;
                const uint8_t* source = nullptr;
#if defined(_WIN32)
                if (active_pack.view) source = active_pack.view + entry.offset;
#endif
                if (!source)
                {
                    compressed.resize(static_cast<size_t>(entry.stored_size));
                    if (!active_pack.ReadAt(entry.offset, compressed.data(), compressed.size())) return false;
                    source = compressed.data();
                }
                if (LZ4_decompress_safe(reinterpret_cast<const char*>(source), reinterpret_cast<char*>(decoded.data()), static_cast<int>(entry.stored_size), static_cast<int>(entry.raw_size)) != static_cast<int>(entry.raw_size))
                {
                    return false;
                }
            }
            else if (entry.raw_size > 0)
            {
                if (!active_pack.ReadAt(entry.offset, decoded.data(), static_cast<size_t>(entry.raw_size)))
                {
                    return false;
                }
            }

            if (HashBytes(decoded.data(), decoded.size()) != entry.checksum)
            {
                return false;
            }

            bytes = std::move(decoded);
            return true;
        }

        bool ReadWholeFile(const std::filesystem::path& path, size_t max_bytes, std::vector<uint8_t>& out)
        {
#if defined(_WIN32)
            HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (file == INVALID_HANDLE_VALUE)
            {
                return false;
            }
            struct HandleGuard
            {
                HANDLE h;
                ~HandleGuard() { CloseHandle(h); }
            } guard{file};

            LARGE_INTEGER size_li = {};
            if (!GetFileSizeEx(file, &size_li) || size_li.QuadPart < 16 || static_cast<uint64_t>(size_li.QuadPart) > max_bytes)
            {
                return false;
            }

            const size_t total = static_cast<size_t>(size_li.QuadPart);
            out.resize(total);
            size_t offset = 0;
            while (offset < total)
            {
                const DWORD chunk = static_cast<DWORD>(std::min<size_t>(total - offset, 64u * 1024u * 1024u));
                DWORD bytes_read  = 0;
                if (!ReadFile(file, out.data() + offset, chunk, &bytes_read, nullptr) || bytes_read == 0)
                {
                    return false;
                }
                offset += bytes_read;
            }
            return true;
#else
            const std::u8string u8 = path.generic_u8string();
            const std::string utf8(reinterpret_cast<const char*>(u8.data()), u8.size());
            SDL_IOStream* stream = SDL_IOFromFile(utf8.c_str(), "rb");
            if (!stream)
            {
                return false;
            }
            struct IoGuard
            {
                SDL_IOStream* s;
                ~IoGuard() { SDL_CloseIO(s); }
            } guard{stream};

            const Sint64 file_size = SDL_GetIOSize(stream);
            if (file_size < 16 || static_cast<uint64_t>(file_size) > max_bytes)
            {
                return false;
            }

            const size_t total = static_cast<size_t>(file_size);
            out.resize(total);
            size_t offset = 0;
            while (offset < total)
            {
                const size_t bytes_read = SDL_ReadIO(stream, out.data() + offset, total - offset);
                if (bytes_read == 0)
                {
                    return false;
                }
                offset += bytes_read;
            }
            return true;
#endif
        }

        // Caller holds the file's lock. Never delete the previous file on a failed replacement.
        void WriteEncoded(const std::filesystem::path& path, uint64_t key, uint64_t checksum,
            uint64_t raw_size, uint32_t codec, const void* payload, size_t payload_size)
        {
            std::error_code error;
            if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path(), error);
            if (error) return;
            const auto temporary = path.string() + ".tmp." +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "." + std::to_string(serial++);
            struct TemporaryFile
            {
                std::filesystem::path path;
                ~TemporaryFile() { std::error_code ignored; std::filesystem::remove(path, ignored); }
            } cleanup{temporary};
            std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
            file.write(reinterpret_cast<const char*>(&key), sizeof(key));
            file.write(reinterpret_cast<const char*>(&checksum), sizeof(checksum));
            file.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
            file.write(reinterpret_cast<const char*>(&raw_size), sizeof(raw_size));
            file.write(reinterpret_cast<const char*>(&version), sizeof(version));
            file.write(reinterpret_cast<const char*>(&codec), sizeof(codec));
            if (payload_size) file.write(static_cast<const char*>(payload), static_cast<std::streamsize>(payload_size));
            file.close();
            if (file) std::filesystem::rename(temporary, path, error);
        }

        void Write(const std::filesystem::path& path, uint64_t key, const std::vector<uint8_t>& bytes)
        {
            if (bytes.size() > maximum_payload_size) return;
            const int size = static_cast<int>(bytes.size());
            std::vector<char> compressed(static_cast<size_t>(LZ4_compressBound(size)));
            const int packed_size = size ? LZ4_compress_default(reinterpret_cast<const char*>(bytes.data()), compressed.data(), size, static_cast<int>(compressed.size())) : 0;
            const bool packed = packed_size > 0 && static_cast<size_t>(packed_size) < bytes.size();
            WriteEncoded(path, key, HashBytes(bytes.data(), bytes.size()), bytes.size(), packed ? 1u : 0u,
                packed ? static_cast<const void*>(compressed.data()) : bytes.data(), packed ? packed_size : bytes.size());
        }

        bool IsPackableCategory(const std::string& category)
        {
            // Mutable hints must stay loose or a packed copy masks later writes on the next launch.
            return category != "checksums" && category != "imported_models" && category != "geometry_capacity" &&
                category != "terrain_preload" && category != "collision_sources";
        }

        bool DecodeLooseEntryForPack(const std::filesystem::path& path, uint64_t& out_key, uint64_t& out_checksum,
            uint64_t& out_raw_size, uint32_t& out_codec, std::vector<uint8_t>& out_stored)
        {
            std::vector<uint8_t> raw;
            if (!ReadWholeFile(path, maximum_payload_size + header_size, raw))
            {
                return false;
            }
            const size_t length = raw.size();
            if (length < 16) return false;
            uint64_t stored_key = 0, checksum = 0, marker = 0;
            memcpy(&stored_key, raw.data(), sizeof(stored_key));
            memcpy(&checksum, raw.data() + 8, sizeof(checksum));
            // Junctions share a network key but have distinct path IDs. The
            // reader verifies both the path ID and the original payload key.
            out_key = stored_key;
            if (length >= 24) memcpy(&marker, raw.data() + 16, sizeof(marker));
            const bool legacy = marker != magic;
            uint64_t raw_size = static_cast<uint64_t>(length) - 16;
            uint32_t stored_version = 0, codec = 0;
            size_t payload_offset = 16;
            if (!legacy)
            {
                if (length < header_size) return false;
                memcpy(&raw_size, raw.data() + 24, sizeof(raw_size));
                memcpy(&stored_version, raw.data() + 32, sizeof(stored_version));
                memcpy(&codec, raw.data() + 36, sizeof(codec));
                if ((stored_version != 1 && stored_version != version) || codec > 1) return false;
                payload_offset = header_size;
            }
            if (raw_size > maximum_payload_size) return false;
            const size_t stored_size = length - payload_offset;
            if ((!codec && stored_size != raw_size) || (codec && (stored_size == 0 || stored_size >= raw_size))) return false;

            // Fast path: already a v2 file with XXH3 checksum and LZ4/raw payload -> copy payload directly!
            if (!legacy && stored_version == version)
            {
                out_checksum = checksum;
                out_raw_size = raw_size;
                out_codec    = codec;
                out_stored.assign(raw.begin() + static_cast<ptrdiff_t>(payload_offset), raw.end());
                return true;
            }

            // Upgrade legacy v0/v1 entry to v2 XXH3 + LZ4 once while packing
            std::vector<uint8_t> decoded(static_cast<size_t>(raw_size));
            if (codec)
            {
                if (LZ4_decompress_safe(reinterpret_cast<const char*>(raw.data() + payload_offset), reinterpret_cast<char*>(decoded.data()), static_cast<int>(stored_size), static_cast<int>(raw_size)) != static_cast<int>(raw_size))
                {
                    return false;
                }
            }
            else if (raw_size)
            {
                memcpy(decoded.data(), raw.data() + payload_offset, static_cast<size_t>(raw_size));
            }
            Hash fnv;
            fnv.Bytes(decoded.data(), decoded.size());
            if (fnv.value != checksum)
            {
                return false;
            }
            out_checksum = HashBytes(decoded.data(), decoded.size());
            out_raw_size = raw_size;
            const int size = static_cast<int>(decoded.size());
            std::vector<uint8_t> compressed(static_cast<size_t>(LZ4_compressBound(size)));
            const int packed_size = size ? LZ4_compress_default(reinterpret_cast<const char*>(decoded.data()), reinterpret_cast<char*>(compressed.data()), size, static_cast<int>(compressed.size())) : 0;
            if (packed_size > 0 && static_cast<size_t>(packed_size) < decoded.size())
            {
                compressed.resize(static_cast<size_t>(packed_size));
                out_codec  = 1;
                out_stored = std::move(compressed);
            }
            else
            {
                out_codec  = 0;
                out_stored = std::move(decoded);
            }
            return true;
        }
    }

    void ClearTouched()
    {
        loose_hits.store(0, std::memory_order_relaxed);
        for (auto& shard : session_touched)
        {
            std::lock_guard lock(shard.mutex);
            shard.ids.clear();
        }
        {
            std::unique_lock lock(written_mutex);
            session_written.clear();
        }
        has_session_writes.store(false, std::memory_order_release);
    }

    void OpenPack(const std::string& resources)
    {
        std::unique_lock lock(pack_mutex);
        active_pack.Close();
        if (resources.empty())
        {
            return;
        }
        const std::filesystem::path cache_root = Root(resources);
        OpenPackFile(cache_root, active_pack);
    }

    void ClosePack()
    {
        std::unique_lock lock(pack_mutex);
        active_pack.Close();
    }

    bool ReadPayload(const std::filesystem::path& path, uint64_t key, std::vector<uint8_t>& bytes)
    {
        try
        {
            const uint64_t id_hash = PathIdentityHash(path);
            // Older packs may contain a stale pre-play capacity under the same key.
            const bool mutable_hint = key == 1 && path.parent_path().filename() == "geometry_capacity";
            if (!mutable_hint && TryReadFromPack(path, id_hash, key, bytes))
            {
                MarkTouchedId(id_hash);
                return true;
            }

            std::vector<uint8_t> raw;
            {
                std::shared_lock lock(FileMutex(id_hash));
                if (!ReadWholeFile(path, maximum_payload_size + header_size, raw))
                {
                    return false;
                }
            }

            const size_t length = raw.size();
            if (length < 16) return false;
            uint64_t stored_key = 0, checksum = 0, marker = 0;
            memcpy(&stored_key, raw.data(), sizeof(stored_key));
            memcpy(&checksum, raw.data() + 8, sizeof(checksum));
            if (stored_key != key) return false;
            if (length >= 24) memcpy(&marker, raw.data() + 16, sizeof(marker));
            // In a valid legacy file this slot is a vector count, bounded far below magic.
            const bool legacy = marker != magic;
            uint64_t raw_size = static_cast<uint64_t>(length) - 16;
            uint32_t stored_version = 0, codec = 0;
            size_t payload_offset = 16;
            if (!legacy)
            {
                if (length < header_size) return false;
                memcpy(&raw_size, raw.data() + 24, sizeof(raw_size));
                memcpy(&stored_version, raw.data() + 32, sizeof(stored_version));
                memcpy(&codec, raw.data() + 36, sizeof(codec));
                if ((stored_version != 1 && stored_version != version) || codec > 1) return false;
                payload_offset = header_size;
            }
            if (raw_size > maximum_payload_size) return false;
            const size_t stored_size = length - payload_offset;
            if ((!codec && stored_size != raw_size) || (codec && (stored_size == 0 || stored_size >= raw_size))) return false;
            std::vector<uint8_t> decoded(static_cast<size_t>(raw_size));
            if (codec)
            {
                const char* source = reinterpret_cast<const char*>(raw.data() + payload_offset);
                if (LZ4_decompress_safe(source, reinterpret_cast<char*>(decoded.data()), static_cast<int>(stored_size), static_cast<int>(raw_size)) != static_cast<int>(raw_size)) return false;
            }
            else if (raw_size)
            {
                memcpy(decoded.data(), raw.data() + payload_offset, static_cast<size_t>(raw_size));
            }
            raw.clear();
            raw.shrink_to_fit();

            const uint64_t fast_checksum = HashBytes(decoded.data(), decoded.size());
            if (stored_version < 2)
            {
                // Learn a fast digest only after validating the original FNV
                // checksum. The small index avoids rewriting multi-GB bake files
                // merely to change their checksum algorithm.
                const auto id = std::make_pair(checksum, raw_size);
                bool known = false;
                {
                    std::lock_guard lock(checksum_mutex);
                    const auto found = legacy_checksums.find(id);
                    if (found != legacy_checksums.end())
                    {
                        if (found->second != fast_checksum) return false;
                        known = true;
                    }
                }
                if (!known)
                {
                    Hash hash; hash.Bytes(decoded.data(), decoded.size());
                    if (hash.value != checksum) return false;
                    std::lock_guard lock(checksum_mutex);
                    legacy_checksums[id] = fast_checksum;
                }
            }
            else if (fast_checksum != checksum) return false;
            if (length <= max_pack_entry_bytes && IsPackableCategory(path.parent_path().filename().string()))
                loose_hits.fetch_add(1, std::memory_order_relaxed);
            MarkTouchedId(id_hash);
            bytes = std::move(decoded);
            return true;
        }
        catch (const std::exception&) { return false; } // A cache failure is a rebuild, never a failed world load.
    }

    void WritePayload(const std::filesystem::path& path, uint64_t key, const std::vector<uint8_t>& bytes)
    {
        try
        {
            const uint64_t id_hash = PathIdentityHash(path);
            {
                std::unique_lock lock(FileMutex(id_hash));
                Write(path, key, bytes);
            }
            MarkSessionWritten(id_hash);
            MarkTouchedId(id_hash);
        }
        catch (const std::exception&) {} // Cache storage is optional.
    }

    void LoadChecksumIndex(const std::string& resources)
    {
        std::vector<ChecksumEntry> entries;
        constexpr uint64_t key = 1;
        if (!Load(Path(resources, "checksums", key), key, entries)) return;
        std::lock_guard lock(checksum_mutex);
        for (const auto& entry : entries)
            legacy_checksums[{entry.original, entry.size}] = entry.fast;
    }

    void SaveChecksumIndex(const std::string& resources)
    {
        std::vector<ChecksumEntry> entries;
        {
            std::lock_guard lock(checksum_mutex);
            entries.reserve(legacy_checksums.size());
            for (const auto& [id, fast] : legacy_checksums)
                entries.push_back({id.first, id.second, fast});
        }
        if (entries.empty()) return;
        constexpr uint64_t key = 1;
        Save(Path(resources, "checksums", key), key, entries);
    }

    MaintenanceResult Maintain(const std::string& world_resources, uint64_t budget)
    {
        MaintenanceResult result;
        if (world_resources.empty()) return result;
        std::unique_lock maintenance_lock(maintenance_mutex, std::try_to_lock);
        if (!maintenance_lock) return result;
        std::filesystem::file_time_type protect_since;
        {
            std::lock_guard lock(statistics_mutex);
            protect_since = session_started;
        }
        try
        {
            const auto root = Root(world_resources);
            std::error_code error;
            if (!std::filesystem::is_directory(root, error) || std::filesystem::is_symlink(std::filesystem::symlink_status(root, error)) || error) return result;
            std::unordered_set<uint64_t> touched_snapshot;
            for (auto& shard : session_touched)
            {
                std::lock_guard lock(shard.mutex);
                touched_snapshot.insert(shard.ids.begin(), shard.ids.end());
            }
            const auto now = std::filesystem::file_time_type::clock::now();
            const auto touch_threshold = now - std::chrono::hours(1);
            struct Entry
            {
                std::filesystem::path path;
                std::string category;
                uint64_t id_hash = 0;
                uint64_t size    = 0;
                std::filesystem::file_time_type time;
                bool active      = false;
            };
            std::vector<Entry> entries;
            uint64_t total = 0;
            // Do not recurse through links or walk outside this disposable cache directory.
            for (const auto& category_dir : std::filesystem::directory_iterator(root))
            {
                if (category_dir.is_symlink() || !category_dir.is_directory()) continue;
                const std::string category_name = category_dir.path().filename().string();
                for (const auto& entry : std::filesystem::directory_iterator(category_dir.path()))
                {
                    if (entry.is_symlink() || !entry.is_regular_file() || entry.path().extension() != ".bin") continue;
                    const auto stem = entry.path().stem().string();
                    if (stem.empty() || stem.size() > 20 || !std::all_of(stem.begin(), stem.end(), [](char c) { return c >= '0' && c <= '9'; })) continue;
                    const auto size = entry.file_size();
                    auto mtime = entry.last_write_time();
                    const uint64_t id_hash = PathIdentityHash(entry.path());
                    const bool active = touched_snapshot.contains(id_hash);
                    if (active && mtime < touch_threshold)
                    {
                        // Refresh LRU timestamp off the load path so cross-session eviction still knows this entry is hot.
                        std::error_code touch_error;
                        std::filesystem::last_write_time(entry.path(), now, touch_error);
                        if (!touch_error) mtime = entry.last_write_time();
                    }
                    entries.push_back({entry.path(), category_name, id_hash, size, mtime, active});
                    total += size;
                }
            }

            // Account for existing pack size in eviction budget
            const std::filesystem::path pack_path = root / "world.pack";
            uint64_t existing_pack_size = 0;
            if (std::filesystem::is_regular_file(pack_path, error) && !error)
            {
                existing_pack_size = std::filesystem::file_size(pack_path, error);
                if (!error) total += existing_pack_size;
            }

            std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.time < b.time; });
            std::unordered_set<uint64_t> evicted_ids;
            for (const auto& entry : entries)
            {
                if (total <= budget) break;
                if (entry.active || entry.time >= protect_since) continue;
                std::unique_lock lock(FileMutex(entry.id_hash));
                // A load/write since the scan makes this entry recent, so leave it alone.
                error.clear();
                if (std::filesystem::last_write_time(entry.path, error) != entry.time || error) continue;
                if (std::filesystem::remove(entry.path, error))
                {
                    // Remove any companion .mesh sidecar (e.g. imported_models).
                    auto sidecar = entry.path;
                    sidecar.replace_extension(".mesh");
                    std::error_code sidecar_error;
                    std::filesystem::remove(sidecar, sidecar_error);
                    total -= entry.size;
                    ++result.removed;
                    result.bytes_removed += entry.size;
                    evicted_ids.insert(entry.id_hash);
                }
            }

            // Pack small/medium loose .bin files (<= 2 MB, smallest first) into world.pack so subsequent loads avoid
            // thousands of OS file opens while leaving giant multi-MB blobs loose. Existing pack entries are always
            // preserved unless evicted by the overall cache budget so repacking is strictly lossless.
            std::vector<Entry> to_pack;
            to_pack.reserve(entries.size());
            std::unordered_set<uint64_t> loose_overrides;
            for (const auto& entry : entries)
            {
                if (evicted_ids.contains(entry.id_hash)) continue;
                if (!IsPackableCategory(entry.category)) continue;
                if (entry.size > max_pack_entry_bytes) continue;
                to_pack.push_back(entry);
            }
            std::sort(to_pack.begin(), to_pack.end(), [](const Entry& a, const Entry& b) { return a.size < b.size; });
            for (const auto& entry : to_pack)
            {
                loose_overrides.insert(entry.id_hash);
            }

            if (!to_pack.empty())
            {
                const std::string normalized_root = NormalizeRoot(root);
                const auto tmp_pack = root / ("world.pack.tmp." + std::to_string(serial++));
                struct TempCleanup
                {
                    std::filesystem::path p;
                    ~TempCleanup() { std::error_code ignored; std::filesystem::remove(p, ignored); }
                } tmp_guard{tmp_pack};

                std::ofstream out(tmp_pack, std::ios::binary | std::ios::trunc);
                if (out)
                {
                    PackHeader header;
                    out.write(reinterpret_cast<const char*>(&header), sizeof(header));
                    uint64_t write_offset = sizeof(header);
                    std::vector<PackEntry> new_index;
                    new_index.reserve(to_pack.size() + 256);

                    // Copy all surviving entries from existing pack (lossless unless evicted by cache budget)
                    {
                        MappedPack old_pack;
                        if (OpenPackFile(root, old_pack))
                        {
                            // Preserve file order so a multi-GB repack can read
                            // sequentially instead of faulting random pages.
                            std::vector<PackEntry> surviving;
                            surviving.reserve(old_pack.index.size());
                            for (const auto& [id_hash, old_entry] : old_pack.index)
                            {
                                if (loose_overrides.contains(id_hash)) continue;
                                // If pack exceeded budget, drop untouched old entries
                                if (existing_pack_size > budget && !touched_snapshot.contains(id_hash)) continue;
                                surviving.push_back(old_entry);
                            }
                            std::sort(surviving.begin(), surviving.end(), [](const PackEntry& a, const PackEntry& b) { return a.offset < b.offset; });
                            std::vector<uint8_t> copy_buf;
                            for (const PackEntry& old_entry : surviving)
                            {
                                PackEntry copied = old_entry;
                                copied.offset    = write_offset;
                                if (copied.stored_size > 0)
                                {
                                    copy_buf.resize(static_cast<size_t>(copied.stored_size));
                                    if (!old_pack.ReadAt(old_entry.offset, copy_buf.data(), copy_buf.size())) continue;
                                    out.write(reinterpret_cast<const char*>(copy_buf.data()), static_cast<std::streamsize>(copied.stored_size));
                                    if (!out) break;
                                    write_offset += copied.stored_size;
                                }
                                new_index.push_back(copied);
                            }
                        }
                    }

                    // Append loose packable .bin files (smallest first) up to max_pack_total_bytes
                    std::vector<Entry> packed_loose;
                    packed_loose.reserve(to_pack.size());
                    for (const auto& entry : to_pack)
                    {
                        if (!out) break;
                        if (write_offset + entry.size > max_pack_total_bytes) break;
                        uint64_t payload_key = 0, checksum = 0, raw_size = 0;
                        uint32_t codec = 0;
                        std::vector<uint8_t> stored;
                        bool ok = false;
                        {
                            std::shared_lock lock(FileMutex(entry.id_hash));
                            ok = DecodeLooseEntryForPack(entry.path, payload_key, checksum, raw_size, codec, stored);
                        }
                        if (!ok) continue;
                        if (write_offset + stored.size() > max_pack_total_bytes) continue;

                        PackEntry pe;
                        pe.id_hash     = entry.id_hash;
                        pe.key         = payload_key;
                        pe.offset      = write_offset;
                        pe.stored_size = stored.size();
                        pe.raw_size    = raw_size;
                        pe.checksum    = checksum;
                        pe.codec       = codec;
                        if (!stored.empty())
                        {
                            out.write(reinterpret_cast<const char*>(stored.data()), static_cast<std::streamsize>(stored.size()));
                            if (!out) break;
                            write_offset += stored.size();
                        }
                        new_index.push_back(pe);
                        packed_loose.push_back(entry);
                    }

                    if (out && !new_index.empty())
                    {
                        header.entry_count  = static_cast<uint32_t>(new_index.size());
                        header.index_offset = write_offset;
                        out.write(reinterpret_cast<const char*>(new_index.data()), static_cast<std::streamsize>(new_index.size() * sizeof(PackEntry)));
                        out.seekp(0);
                        out.write(reinterpret_cast<const char*>(&header), sizeof(header));
                        out.close();

                        if (out)
                        {
                            bool replaced = false;
                            {
                                std::unique_lock pack_lock(pack_mutex);
                                const bool was_active = active_pack.root_normalized == normalized_root;
                                if (was_active)
                                {
                                    active_pack.Close();
                                }
#if defined(_WIN32)
                                replaced = MoveFileExW(tmp_pack.c_str(), pack_path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
                                std::error_code rename_err;
                                std::filesystem::rename(tmp_pack, pack_path, rename_err);
                                replaced = !rename_err;
#endif
                                if (was_active) OpenPackFile(root, active_pack);
                                if (was_active && replaced)
                                {
                                    std::unique_lock written_lock(written_mutex);
                                    for (const auto& entry : packed_loose)
                                    {
                                        session_written.erase(entry.id_hash);
                                    }
                                    if (session_written.empty())
                                    {
                                        has_session_writes.store(false, std::memory_order_release);
                                    }
                                }
                            }

                            // Safe to delete loose .bin files now that they are atomically persisted in world.pack
                            if (replaced)
                            {
                                for (const auto& entry : packed_loose)
                                {
                                    std::unique_lock lock(FileMutex(entry.id_hash));
                                    std::error_code rm_err;
                                    if (std::filesystem::last_write_time(entry.path, rm_err) == entry.time && !rm_err)
                                    {
                                        std::filesystem::remove(entry.path, rm_err);
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        catch (const std::exception&) {} // Incomplete enumeration is safe; try again next save/load.
        return result;
    }

    // A warm load should not scan the cache or rewrite gigabytes under a
    // running game. Batch newly baked data on save or after the window closes.
    void FinishSession(const std::string& resources)
    {
        if (resources.empty()) return;
        SaveChecksumIndex(resources);
        std::shared_lock lock(written_mutex);
        const bool needs_pack = loose_hits.load(std::memory_order_relaxed) + session_written.size() >= 128;
        lock.unlock();
        if (needs_pack) Maintain(resources);
    }
}
