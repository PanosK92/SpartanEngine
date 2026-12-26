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
#include <memory>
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
            std::filesystem::path pack_path;
            uint64_t file_size = 0;
#if defined(_WIN32)
            HANDLE file_handle = INVALID_HANDLE_VALUE;
            const uint8_t* view = nullptr;
#else
            std::vector<uint8_t> fallback_data;
#endif
            std::vector<PackEntry> entries;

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
                entries.clear();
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
                pack_path.clear();
            }

            // One large read instead of a page fault every few kilobytes on a cold start.
            void Prefetch(uint64_t offset, uint64_t size) const
            {
#if defined(_WIN32)
                if (view && size > 32 * 1024)
                {
                    WIN32_MEMORY_RANGE_ENTRY range{const_cast<uint8_t*>(view + offset), static_cast<SIZE_T>(size)};
                    PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0);
                }
#endif
            }

            MappedPack() = default;
            MappedPack(const MappedPack&) = delete;
            MappedPack& operator=(const MappedPack&) = delete;
            ~MappedPack() { Close(); }
        };

        // Packs are written once and never edited. A newer pack overrides an older one, so
        // storing new bakes never costs more than the new bakes themselves.
        struct PackSet
        {
            struct Location
            {
                uint32_t pack = 0;
                PackEntry entry;
            };
            std::string root_normalized;
            std::vector<std::unique_ptr<MappedPack>> packs;
            std::unordered_map<uint64_t, Location> index;

            void Close()
            {
                index.clear();
                packs.clear();
                root_normalized.clear();
            }
        };

        std::array<std::shared_mutex, 64> file_mutexes;
        std::shared_mutex pack_mutex;
        PackSet active_packs;
        std::atomic<bool> has_session_writes = false;
        std::shared_mutex written_mutex;
        std::unordered_set<uint64_t> session_written;

        std::mutex maintenance_mutex;
        constexpr uint64_t max_pack_entry_bytes = 2ull * 1024 * 1024;    // Giant files are already 1 fast sequential read
        constexpr uint64_t max_pack_bytes       = 256ull * 1024 * 1024;  // Bounds the cost of replacing any one pack
        constexpr uint64_t max_compaction_bytes = 512ull * 1024 * 1024;  // Per session, the rest waits for the next one
        constexpr size_t max_packs              = 48;
        constexpr uint32_t idle_sessions        = 8;                     // An entry expires when it is idle by both measures
        constexpr uint32_t idle_days            = 3;
        constexpr uint32_t idle_world_days      = 30;
        std::atomic<uint64_t> serial = 0;
        std::mutex checksum_mutex;
        std::map<std::pair<uint64_t, uint64_t>, uint64_t> legacy_checksums;
        struct ChecksumEntry { uint64_t original, size, fast; };

        // Sharded touched set avoids lock contention across 20 worker threads on cache hits.
        constexpr size_t touched_shards = 16;
        struct TouchedShard
        {
            std::mutex mutex;
            std::unordered_map<uint64_t, uint64_t> ids; // first use order, so packs are laid out the way a load reads them
        };
        std::array<TouchedShard, touched_shards> session_touched;
        std::atomic<uint64_t> touch_order = 0;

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
            shard.ids.try_emplace(id, touch_order.fetch_add(1, std::memory_order_relaxed));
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

        bool OpenPackFile(const std::filesystem::path& pack_path, MappedPack& out)
        {
            out.Close();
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
            for (const PackEntry& entry : raw_index)
            {
                if (entry.offset < sizeof(PackHeader) || entry.offset > header.index_offset ||
                    entry.stored_size > header.index_offset - entry.offset || entry.stored_size > maximum_payload_size ||
                    entry.raw_size > maximum_payload_size || entry.codec > 1 || (!entry.codec && entry.raw_size != entry.stored_size))
                {
                    out.Close();
                    return false;
                }
            }
            out.entries   = std::move(raw_index);
            out.pack_path = pack_path;
            return true;
        }

        // Oldest first. world.pack is the single pack earlier versions kept rewriting.
        std::vector<std::pair<uint64_t, std::filesystem::path>> ListPacks(const std::filesystem::path& root)
        {
            std::vector<std::pair<uint64_t, std::filesystem::path>> packs;
            std::error_code error;
            for (std::filesystem::directory_iterator it(root, error), last; !error && it != last; it.increment(error))
            {
                if (it->path().extension() != ".pack") continue;
                const std::string stem = it->path().stem().string();
                if (stem == "world")
                {
                    packs.emplace_back(0, it->path());
                }
                else if (stem.starts_with("bake_") && stem.size() > 5 && stem.size() < 20 && std::all_of(stem.begin() + 5, stem.end(), [](char c) { return c >= '0' && c <= '9'; }))
                {
                    packs.emplace_back(std::stoull(stem.substr(5)), it->path());
                }
            }
            std::sort(packs.begin(), packs.end());
            return packs;
        }

        void OpenPacks(const std::filesystem::path& root, PackSet& out)
        {
            out.Close();
            out.root_normalized = NormalizeRoot(root);
            for (const auto& [number, path] : ListPacks(root))
            {
                auto pack = std::make_unique<MappedPack>();
                if (!OpenPackFile(path, *pack)) continue;
                const uint32_t slot = static_cast<uint32_t>(out.packs.size());
                out.index.reserve(out.index.size() + pack->entries.size());
                for (const PackEntry& entry : pack->entries)
                {
                    out.index[entry.id_hash] = {slot, entry};
                }
                out.packs.push_back(std::move(pack));
            }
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
            const auto found = active_packs.index.find(id_hash);
            if (found == active_packs.index.end() || found->second.entry.key != key || !PathMatchesNormalizedRoot(path, active_packs.root_normalized))
            {
                return false;
            }
            const PackEntry& entry = found->second.entry;
            const MappedPack& pack = *active_packs.packs[found->second.pack];
            pack.Prefetch(entry.offset, entry.stored_size);

            std::vector<uint8_t> decoded(static_cast<size_t>(entry.raw_size));
            if (entry.codec == 1)
            {
                std::vector<uint8_t> compressed;
                const uint8_t* source = nullptr;
#if defined(_WIN32)
                if (pack.view) source = pack.view + entry.offset;
#endif
                if (!source)
                {
                    compressed.resize(static_cast<size_t>(entry.stored_size));
                    if (!pack.ReadAt(entry.offset, compressed.data(), compressed.size())) return false;
                    source = compressed.data();
                }
                if (LZ4_decompress_safe(reinterpret_cast<const char*>(source), reinterpret_cast<char*>(decoded.data()), static_cast<int>(entry.stored_size), static_cast<int>(entry.raw_size)) != static_cast<int>(entry.raw_size))
                {
                    return false;
                }
            }
            else if (entry.raw_size > 0)
            {
                if (!pack.ReadAt(entry.offset, decoded.data(), static_cast<size_t>(entry.raw_size)))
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
        active_packs.Close();
        if (resources.empty())
        {
            return;
        }
        OpenPacks(Root(resources), active_packs);
    }

    void ClosePack()
    {
        std::unique_lock lock(pack_mutex);
        active_packs.Close();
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
            MarkTouchedId(id_hash);
            bytes = std::move(decoded);
            return true;
        }
        catch (const std::exception&) { return false; } // A cache failure is a rebuild, never a failed world load.
    }

    bool Contains(const std::filesystem::path& path, uint64_t key)
    {
        if (path.empty()) return false;
        const uint64_t id_hash = PathIdentityHash(path);
        bool found = false;
        if (!IsSessionWritten(id_hash))
        {
            std::shared_lock lock(pack_mutex);
            const auto entry = active_packs.index.find(id_hash);
            found = entry != active_packs.index.end() && entry->second.entry.key == key && PathMatchesNormalizedRoot(path, active_packs.root_normalized);
        }
        if (!found)
        {
            std::error_code error;
            found = std::filesystem::is_regular_file(path, error);
        }
        if (found) MarkTouchedId(id_hash);
        return found;
    }

    void Touch(const std::filesystem::path& path)
    {
        if (!path.empty()) MarkTouchedId(PathIdentityHash(path));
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

    namespace
    {
        namespace fs = std::filesystem;

        // When every entry was last needed. Kept beside the packs because a packed entry has no
        // file time, and because touching a terrain tile would invalidate what is derived from it.
        struct Usage
        {
            uint32_t session = 0;
            uint32_t day     = 0;
        };
        struct UsageRow
        {
            uint64_t id = 0;
            Usage usage;
        };
        struct UsageTable
        {
            static constexpr uint64_t file_magic = 0x3130475355505353ull;
            uint32_t session = 0;
            std::unordered_map<uint64_t, Usage> rows;

            void Load(const fs::path& path)
            {
                std::vector<uint8_t> raw;
                uint64_t marker = 0, count = 0;
                if (!ReadWholeFile(path, 256ull * 1024 * 1024, raw) || raw.size() < 24) return;
                memcpy(&marker, raw.data(), 8);
                memcpy(&session, raw.data() + 8, 4);
                memcpy(&count, raw.data() + 16, 8);
                if (marker != file_magic || count != (raw.size() - 24) / sizeof(UsageRow))
                {
                    session = 0;
                    return;
                }
                rows.reserve(static_cast<size_t>(count));
                for (size_t i = 0; i < count; i++)
                {
                    UsageRow row;
                    memcpy(&row, raw.data() + 24 + i * sizeof(UsageRow), sizeof(row));
                    rows[row.id] = row.usage;
                }
            }

            void Save(const fs::path& path) const
            {
                const fs::path temporary = path.string() + ".tmp";
                std::vector<UsageRow> list;
                list.reserve(rows.size());
                for (const auto& [id, usage] : rows) list.push_back({id, usage});
                const uint64_t count = list.size();
                const uint64_t head  = session;
                std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
                file.write(reinterpret_cast<const char*>(&file_magic), 8);
                file.write(reinterpret_cast<const char*>(&head), 8);
                file.write(reinterpret_cast<const char*>(&count), 8);
                file.write(reinterpret_cast<const char*>(list.data()), static_cast<std::streamsize>(list.size() * sizeof(UsageRow)));
                file.close();
                std::error_code error;
                if (file) fs::rename(temporary, path, error);
            }
        };

        // Two engines can share a project. Only one of them maintains its cache at a time,
        // and the system releases the lock even if that one is killed.
        struct CacheLock
        {
            bool held = true;
#if defined(_WIN32)
            HANDLE file = INVALID_HANDLE_VALUE;
            explicit CacheLock(const fs::path& root)
            {
                file = CreateFileW((root / "maintenance.lock").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
                held = file != INVALID_HANDLE_VALUE;
            }
            ~CacheLock() { if (held) CloseHandle(file); }
#else
            explicit CacheLock(const fs::path&) {}
#endif
            CacheLock(const CacheLock&) = delete;
            CacheLock& operator=(const CacheLock&) = delete;
        };

        uint32_t age_days(const fs::path& path)
        {
            std::error_code error;
            const auto time = fs::last_write_time(path, error);
            if (error) return 0;
            const auto age = fs::file_time_type::clock::now() - time;
            return age.count() <= 0 ? 0 : static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::hours>(age).count() / 24);
        }

        bool is_abandoned(const fs::path& path)
        {
            std::error_code error;
            const auto time = fs::last_write_time(path, error);
            return !error && fs::file_time_type::clock::now() - time > std::chrono::hours(1);
        }

        // A killed process leaves the file it was writing behind.
        uint64_t remove_abandoned(const fs::path& directory)
        {
            uint64_t bytes = 0;
            std::error_code error;
            for (fs::directory_iterator it(directory, error), last; !error && it != last; it.increment(error))
            {
                std::error_code file_error;
                if (it->is_symlink(file_error) || !it->is_regular_file(file_error)) continue;
                if (it->path().filename().string().find(".tmp") == std::string::npos || !is_abandoned(it->path())) continue;
                const uint64_t size = it->file_size(file_error);
                if (fs::remove(it->path(), file_error)) bytes += size;
            }
            return bytes;
        }

        // Other worlds of the project are not open, so nothing else would ever look after them.
        uint64_t maintain_siblings(const fs::path& root)
        {
            uint64_t bytes = 0;
            std::error_code error;
            for (fs::directory_iterator it(root.parent_path(), error), last; !error && it != last; it.increment(error))
            {
                std::error_code entry_error;
                const fs::path sibling = it->path();
                if (it->is_symlink(entry_error) || !it->is_directory(entry_error) || sibling.filename() == root.filename()) continue;
                bytes += remove_abandoned(sibling);

                uint32_t age = age_days(sibling);
                std::vector<fs::path> categories;
                for (fs::directory_iterator child(sibling, entry_error), child_last; !entry_error && child != child_last; child.increment(entry_error))
                {
                    std::error_code child_error;
                    if (child->is_symlink(child_error)) { age = 0; break; }
                    age = std::min(age, age_days(child->path()));
                }
                if (entry_error || age < idle_world_days) continue;
                CacheLock lock(sibling);
                if (!lock.held) continue;
                for (fs::recursive_directory_iterator file(sibling, entry_error), file_last; !entry_error && file != file_last; file.increment(entry_error))
                {
                    std::error_code file_error;
                    if (file->is_symlink(file_error) || !file->is_regular_file(file_error) || file->path().filename() == "maintenance.lock") continue;
                    const uint64_t size = file->file_size(file_error);
                    if (fs::remove(file->path(), file_error)) bytes += size;
                }
            }
            return bytes;
        }

        struct LooseEntry
        {
            fs::path path;
            uint64_t id   = 0;
            uint64_t size = 0;
            fs::file_time_type time;
            bool packable = false;
        };

        // Either a loose file or an entry of an older pack, on its way into a new pack.
        struct PackItem
        {
            const LooseEntry* loose = nullptr;
            const MappedPack* pack  = nullptr;
            PackEntry entry;
            uint64_t order = UINT64_MAX;
            uint64_t Size() const { return loose ? loose->size : entry.stored_size; }
        };

        class PackWriter
        {
        public:
            PackWriter(const fs::path& root, uint64_t next_number) : m_root(root), m_number(next_number) {}
            ~PackWriter() { Abandon(); }

            bool Add(PackEntry entry, const uint8_t* bytes)
            {
                if (m_file.is_open() && m_offset + entry.stored_size > max_pack_bytes && !Finish()) return false;
                if (!m_file.is_open())
                {
                    m_temporary = m_root / ("bake_" + std::to_string(m_number) + ".pack.tmp");
                    m_file.open(m_temporary, std::ios::binary | std::ios::trunc);
                    const PackHeader header;
                    m_file.write(reinterpret_cast<const char*>(&header), sizeof(header));
                    m_offset = sizeof(header);
                }
                entry.offset = m_offset;
                if (entry.stored_size) m_file.write(reinterpret_cast<const char*>(bytes), static_cast<std::streamsize>(entry.stored_size));
                m_offset += entry.stored_size;
                m_entries.push_back(entry);
                written += entry.stored_size;
                return m_file.good();
            }

            // A pack appears under its real name only once it is complete.
            bool Finish()
            {
                if (!m_file.is_open()) return true;
                PackHeader header;
                header.entry_count  = static_cast<uint32_t>(m_entries.size());
                header.index_offset = m_offset;
                m_file.write(reinterpret_cast<const char*>(m_entries.data()), static_cast<std::streamsize>(m_entries.size() * sizeof(PackEntry)));
                m_file.seekp(0);
                m_file.write(reinterpret_cast<const char*>(&header), sizeof(header));
                m_file.close();
                std::error_code error;
                if (m_file) fs::rename(m_temporary, m_root / ("bake_" + std::to_string(m_number) + ".pack"), error);
                if (!m_file || error)
                {
                    Abandon();
                    return false;
                }
                m_temporary.clear();
                m_entries.clear();
                m_number++;
                return true;
            }

            uint64_t written = 0;

        private:
            void Abandon()
            {
                if (m_file.is_open()) m_file.close();
                std::error_code ignored;
                if (!m_temporary.empty()) fs::remove(m_temporary, ignored);
                m_temporary.clear();
            }

            fs::path m_root;
            fs::path m_temporary;
            std::ofstream m_file;
            std::vector<PackEntry> m_entries;
            uint64_t m_number = 0;
            uint64_t m_offset = 0;
        };
    }

    MaintenanceResult Maintain(const std::string& world_resources, uint64_t budget, bool closing)
    {
        MaintenanceResult result;
        if (world_resources.empty()) return result;
        std::unique_lock maintenance_lock(maintenance_mutex, std::try_to_lock);
        if (!maintenance_lock) return result;
        const auto started = std::chrono::steady_clock::now();
        fs::file_time_type protect_since;
        {
            std::lock_guard lock(statistics_mutex);
            protect_since = session_started;
        }
        try
        {
            const auto root = Root(world_resources);
            std::error_code error;
            if (!fs::is_directory(root, error) || fs::is_symlink(fs::symlink_status(root, error)) || error) return result;
            const CacheLock cache_lock(root);
            if (!cache_lock.held) return result;

            std::unordered_map<uint64_t, uint64_t> touched;
            for (auto& shard : session_touched)
            {
                std::lock_guard lock(shard.mutex);
                touched.insert(shard.ids.begin(), shard.ids.end());
            }

            result.bytes_removed += remove_abandoned(root);

            // Do not recurse through links or walk outside this disposable cache directory.
            std::vector<LooseEntry> loose;
            for (const auto& category_dir : fs::directory_iterator(root))
            {
                if (category_dir.is_symlink() || !category_dir.is_directory()) continue;
                const std::string category = category_dir.path().filename().string();
                const char* extension      = category == "terrain_tiles" ? ".mesh" : ".bin";
                result.bytes_removed += remove_abandoned(category_dir.path());
                for (const auto& file : fs::directory_iterator(category_dir.path()))
                {
                    if (file.is_symlink() || !file.is_regular_file() || file.path().extension() != extension) continue;
                    const auto stem = file.path().stem().string();
                    if (stem.empty() || stem.size() > 20 || !std::all_of(stem.begin(), stem.end(), [](char c) { return c >= '0' && c <= '9'; })) continue;
                    LooseEntry entry{file.path(), PathIdentityHash(file.path()), file.file_size(), file.last_write_time()};
                    entry.packable = IsPackableCategory(category) && category != "terrain_tiles" && entry.size <= max_pack_entry_bytes;
                    if (category == "imported_models")
                    {
                        std::error_code sidecar_error;
                        const uint64_t sidecar = fs::file_size(fs::path(file.path()).replace_extension(".mesh"), sidecar_error);
                        if (!sidecar_error) entry.size += sidecar;
                    }
                    loose.push_back(std::move(entry));
                }
            }

            PackSet packs;
            OpenPacks(root, packs);
            const auto pack_files = ListPacks(root);
            for (const auto& [number, path] : pack_files)
            {
                const bool opened = std::any_of(packs.packs.begin(), packs.packs.end(), [&](const auto& pack) { return pack->pack_path == path; });
                std::error_code size_error;
                const uint64_t size = fs::file_size(path, size_error);
                if (!opened && is_abandoned(path) && fs::remove(path, size_error)) result.bytes_removed += size;
            }

            // Age everything the cache holds. What this session needed is current by definition.
            UsageTable previous;
            previous.Load(root / "usage.bin");
            previous.session = std::max(previous.session, idle_sessions + 1); // session 0 always reads as expired
            const uint32_t today = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::hours>(std::chrono::system_clock::now().time_since_epoch()).count() / 24);
            UsageTable usage;
            const uint32_t session = previous.session + 1;
            usage.session          = closing && !touched.empty() ? session : previous.session;
            struct Candidate
            {
                uint64_t id   = 0;
                uint64_t size = 0;
                Usage usage;
                const LooseEntry* loose = nullptr;
            };
            std::vector<Candidate> candidates;
            candidates.reserve(loose.size() + packs.index.size());
            std::unordered_set<uint64_t> loose_ids;
            uint64_t live = 0;
            auto consider = [&](uint64_t id, uint64_t size, const LooseEntry* file)
            {
                Usage last;
                if (touched.contains(id) || (file && file->time >= protect_since))
                {
                    last = {session, today};
                }
                else if (const auto known = previous.rows.find(id); known != previous.rows.end())
                {
                    last = known->second;
                }
                else if (file)
                {
                    // never seen in use, so it is as old as the file
                    last = {0, today - std::min(today, age_days(file->path))};
                }
                else
                {
                    last = {previous.session, today};
                }
                usage.rows[id] = last;
                live += size;
                candidates.push_back({id, size, last, file});
            };
            for (const LooseEntry& entry : loose)
            {
                loose_ids.insert(entry.id);
                consider(entry.id, entry.size, &entry);
            }
            for (const auto& [id, location] : packs.index)
            {
                if (!loose_ids.contains(id)) consider(id, location.entry.stored_size, nullptr);
            }

            // Expired history goes first, then the least recently used until the rest fits.
            std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b)
            {
                return a.usage.session != b.usage.session ? a.usage.session < b.usage.session : a.usage.day != b.usage.day ? a.usage.day < b.usage.day : a.size > b.size;
            });
            std::unordered_set<uint64_t> evicted;
            for (const Candidate& candidate : candidates)
            {
                if (candidate.usage.session == session) break;
                const bool expired = candidate.usage.session + idle_sessions < session && candidate.usage.day + idle_days < today;
                if (!expired && live <= budget) continue;
                if (candidate.loose)
                {
                    const LooseEntry& entry = *candidate.loose;
                    std::unique_lock lock(FileMutex(entry.id));
                    std::error_code file_error;
                    // A write since the scan makes this entry recent, so leave it alone.
                    if (fs::last_write_time(entry.path, file_error) != entry.time || file_error || !fs::remove(entry.path, file_error)) continue;
                    if (entry.path.parent_path().filename() == "imported_models")
                    {
                        fs::remove(fs::path(entry.path).replace_extension(".mesh"), file_error);
                    }
                    result.bytes_removed += entry.size;
                    ++result.removed;
                    // an older packed copy must not come back
                    if (packs.index.contains(entry.id)) usage.rows[entry.id] = {};
                    else usage.rows.erase(entry.id);
                }
                else
                {
                    // It leaves the disk when its pack is compacted, until then it stays marked as expired.
                    usage.rows[candidate.id] = {};
                }
                evicted.insert(candidate.id);
                live -= candidate.size;
            }
            result.live_bytes = live;

            std::vector<PackItem> items;
            uint64_t loose_bytes = 0;
            auto order_of = [&](uint64_t id)
            {
                const auto found = touched.find(id);
                return found == touched.end() ? UINT64_MAX : found->second;
            };
            for (const LooseEntry& entry : loose)
            {
                if (!entry.packable || evicted.contains(entry.id)) continue;
                PackItem item;
                item.loose         = &entry;
                item.entry.id_hash = entry.id;
                item.order         = order_of(entry.id);
                items.push_back(item);
                loose_bytes += entry.size;
            }
            // a handful of files is not worth a pack of its own
            if (items.size() < 64 && loose_bytes < 16ull * 1024 * 1024) items.clear();
            std::unordered_set<uint64_t> replaced;
            for (const PackItem& item : items) replaced.insert(item.entry.id_hash);

            // Rewrite packs that are mostly dead, the worst first and only a little per session.
            std::vector<bool> retired(packs.packs.size(), false);
            if (closing)
            {
                struct Fill
                {
                    uint32_t slot = 0;
                    uint64_t live = 0;
                };
                std::vector<Fill> fills(packs.packs.size());
                std::vector<std::vector<const PackEntry*>> survivors(packs.packs.size());
                for (uint32_t i = 0; i < fills.size(); i++) fills[i].slot = i;
                for (const auto& [id, location] : packs.index)
                {
                    if (evicted.contains(id) || replaced.contains(id) || loose_ids.contains(id)) continue;
                    fills[location.pack].live += location.entry.stored_size;
                    survivors[location.pack].push_back(&location.entry);
                }
                std::sort(fills.begin(), fills.end(), [&](const Fill& a, const Fill& b)
                {
                    return a.live * packs.packs[b.slot]->file_size < b.live * packs.packs[a.slot]->file_size;
                });
                uint64_t copied = 0;
                for (const Fill& fill : fills)
                {
                    const uint64_t size  = packs.packs[fill.slot]->file_size;
                    const bool oversized = size > max_pack_bytes * 2; // the old single pack, split up once
                    const bool sparse    = fill.live * 4 < size * 3;
                    const bool crowded   = packs.packs.size() > max_packs && size < max_pack_bytes / 4;
                    if (fill.live && !oversized && ((!sparse && !crowded) || copied + fill.live > max_compaction_bytes)) continue;
                    retired[fill.slot] = true;
                    if (!oversized) copied += fill.live;
                    for (const PackEntry* entry : survivors[fill.slot])
                    {
                        PackItem item;
                        item.pack  = packs.packs[fill.slot].get();
                        item.entry = *entry;
                        item.order = order_of(entry->id_hash);
                        items.push_back(item);
                    }
                }
            }

            // Lay entries out in the order the load asked for them, which turns a cold start into mostly sequential reads.
            std::sort(items.begin(), items.end(), [](const PackItem& a, const PackItem& b)
            {
                return a.order != b.order ? a.order < b.order : a.entry.offset < b.entry.offset;
            });
            PackWriter writer(root, pack_files.empty() ? 1 : pack_files.back().first + 1);
            std::vector<const LooseEntry*> packed;
            std::vector<uint8_t> stored;
            bool complete = true;
            for (const PackItem& item : items)
            {
                PackEntry entry = item.entry;
                if (item.loose)
                {
                    std::shared_lock lock(FileMutex(entry.id_hash));
                    if (!DecodeLooseEntryForPack(item.loose->path, entry.key, entry.checksum, entry.raw_size, entry.codec, stored)) continue;
                    entry.stored_size = stored.size();
                    packed.push_back(item.loose);
                }
                else
                {
                    stored.resize(static_cast<size_t>(entry.stored_size));
                    if (!item.pack->ReadAt(entry.offset, stored.data(), stored.size())) continue;
                }
                if (!writer.Add(entry, stored.data()))
                {
                    complete = false;
                    break;
                }
            }
            complete = writer.Finish() && complete;
            result.bytes_written = writer.written;
            packs.Close();

            // Nothing is deleted unless all of its replacements are safely in place.
            if (complete)
            {
                std::unique_lock pack_lock(pack_mutex);
                const bool active = active_packs.root_normalized == NormalizeRoot(root);
                if (active) active_packs.Close();
                for (size_t i = 0, slot = 0; i < pack_files.size(); i++)
                {
                    std::error_code file_error;
                    MappedPack probe;
                    if (!OpenPackFile(pack_files[i].second, probe)) continue;
                    const uint64_t size = probe.file_size;
                    probe.Close();
                    if (slot < retired.size() && retired[slot] && fs::remove(pack_files[i].second, file_error)) result.bytes_removed += size;
                    slot++;
                }
                if (active)
                {
                    OpenPacks(root, active_packs);
                    std::unique_lock written_lock(written_mutex);
                    for (const LooseEntry* entry : packed) session_written.erase(entry->id);
                    if (session_written.empty()) has_session_writes.store(false, std::memory_order_release);
                }
                pack_lock.unlock();
                for (const LooseEntry* entry : packed)
                {
                    std::unique_lock lock(FileMutex(entry->id));
                    std::error_code file_error;
                    if (fs::last_write_time(entry->path, file_error) == entry->time && !file_error) fs::remove(entry->path, file_error);
                }
            }
            usage.Save(root / "usage.bin");
            if (closing) result.bytes_removed += maintain_siblings(root);
        }
        catch (const std::exception&) {} // Incomplete enumeration is safe; try again next save/load.
        result.milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
        return result;
    }

    // After the window closes, so it never competes with a running game.
    void FinishSession(const std::string& resources)
    {
        if (resources.empty()) return;
        SaveChecksumIndex(resources);
        const MaintenanceResult result = Maintain(resources, default_budget, true);
        SP_LOG_INFO("Bake cache maintained in %.0f ms: %.2f GB live, %.1f MB reclaimed, %.1f MB written", result.milliseconds,
            result.live_bytes / 1e9, result.bytes_removed / 1e6, result.bytes_written / 1e6);
        if (result.live_bytes > default_budget)
        {
            SP_LOG_WARNING("This world alone needs %.2f GB of bake cache, the budget is %.2f GB", result.live_bytes / 1e9, default_budget / 1e9);
        }
    }
}
