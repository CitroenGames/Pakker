#include "Pak.h"
#include "PakInternal.h"
#include "PakCompression.h"
#include "PakPlatform.h"
#include <filesystem>
#include <algorithm>
#include <limits>
#include <cstring>
#include <new>
#include <stdexcept>
#include <array>
#include <system_error>
#include <thread>

namespace fs = std::filesystem;

using namespace PakInternal;

static void EncryptDecryptSpan(std::span<uint8_t> data, std::string_view key,
                               uint64_t keyOffset = 0)
{
    if (data.empty() || key.empty()) return;
    const size_t keyLength = key.length();
    size_t keyIndex = static_cast<size_t>(keyOffset % keyLength);
    for (size_t i = 0; i < data.size(); ++i) {
        data[i] ^= static_cast<uint8_t>(key[keyIndex]);
        if (++keyIndex == keyLength) keyIndex = 0;
    }
}

// Characters a canonical entry name may never contain. A table lookup lets
// Open() check each name in one pass instead of one scan per rule, which is
// most of the per-entry validation cost on large archives.
namespace {
struct NameCharTable {
    bool rejected[256] = {};
    constexpr NameCharTable()
    {
        for (char c : std::string_view("\\<>:\"|?*")) rejected[static_cast<unsigned char>(c)] = true;
        rejected[0] = true;
    }
};
constexpr NameCharTable kNameChars{};

// Same rule as the writer: relative, forward slashes only, no reserved
// characters, no "..". Case and single dots are legal.
bool IsCanonicalEntryName(std::string_view name) noexcept
{
    if (name.empty() || name.front() == '/') return false;
    bool previousDot = false;
    for (char ch : name) {
        const auto c = static_cast<unsigned char>(ch);
        if (kNameChars.rejected[c]) return false;
        const bool dot = c == '.';
        if (dot && previousDot) return false;
        previousDot = dot;
    }
    return true;
}
} // namespace

// Entry names are absent when an archive is opened without its name blob, so
// diagnostics fall back to the path hash -- which is still enough to identify
// the entry against a build manifest.
static std::string EntryLabel(const PakFileInfo& entry)
{
    if (!entry.filename.empty()) return std::string(entry.filename);
    return "<path hash " + PakInternal::Hex64(entry.pathHash) + ">";
}

// ===========================================================================
// PakReader -- runtime read-only API for shipping builds
// ===========================================================================

PakReader::PakReader(const std::string& encryptionKey,
    std::shared_ptr<PakIssuedAllocationPolicy> allocationPolicy)
    : originalPolicy_(std::move(allocationPolicy)),
      encryptionKey_(encryptionKey.begin(), encryptionKey.end(), PakIssuedAllocator<char>(originalPolicy_)),
      pakFilename_(PakIssuedAllocator<char>(originalPolicy_))
{
}

PakReader::~PakReader()
{
    Close();
}

// Transfers the decoded memory cache shard by shard. std::list nodes survive
// a move, so the LRU iterators stored in each entry stay valid.
void PakReader::AdoptMemoryShards(PakReader& other) const
{
    for (size_t i = 0; i < kMemoryCacheShards; ++i) {
        MemoryCacheShard& destination = memoryShards_[i];
        MemoryCacheShard& source = other.memoryShards_[i];
        std::scoped_lock shardLock(destination.mutex, source.mutex);

        destination.entries = std::move(source.entries);
        destination.lru = std::move(source.lru);
        destination.bytes = source.bytes;
        destination.hits = source.hits;
        destination.misses = source.misses;
        destination.stores = source.stores;
        destination.evictions = source.evictions;

        source.entries.clear();
        source.lru.clear();
        source.bytes = 0;
        source.hits = 0;
        source.misses = 0;
        source.stores = 0;
        source.evictions = 0;
    }
}

PakReader::PakReader(PakReader&& other) noexcept
    : encryptionKey_()
      // mutex_ and streamMutex_ are default-constructed (non-movable)
{
    std::unique_lock lock(other.mutex_);
    std::lock_guard cacheLock(other.cacheMutex_);

    originalPolicy_ = std::move(other.originalPolicy_);
    encryptionKey_ = std::move(other.encryptionKey_);
    pakStream_ = std::move(other.pakStream_);
    pakFilename_ = std::move(other.pakFilename_);
    header_ = other.header_;
    alignment_ = other.alignment_;
    regionBase_ = other.regionBase_;

    snapshotOwner_ = std::move(other.snapshotOwner_);
    snapshot_.store(other.snapshot_.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
    other.snapshot_.store(nullptr, std::memory_order_relaxed);

    cacheOptionsOwner_ = std::move(other.cacheOptionsOwner_);
    cacheOptions_.store(cacheOptionsOwner_.get(), std::memory_order_relaxed);
    other.cacheOptions_.store(nullptr, std::memory_order_relaxed);
    cacheStats_ = other.cacheStats_;
    sourceReads_.Store(other.sourceReads_.Load());
    other.sourceReads_.Reset();
    AdoptMemoryShards(other);
    effectivePersistentCacheDirectory_ = std::move(other.effectivePersistentCacheDirectory_);

    other.alignment_ = 1;
}

PakReader& PakReader::operator=(PakReader&& other) noexcept
{
    if (this == &other) return *this;

    // Lock both mutexes in address order to prevent deadlock
    std::unique_lock<std::shared_mutex> lk1, lk2;
    if (this < &other) {
        lk1 = std::unique_lock(mutex_);
        lk2 = std::unique_lock(other.mutex_);
    } else {
        lk2 = std::unique_lock(other.mutex_);
        lk1 = std::unique_lock(mutex_);
    }

    // Takes and releases cacheMutex_, so it must run before the scoped_lock
    // below rather than inside it.
    CloseLocked();

    std::scoped_lock cacheLock(cacheMutex_, other.cacheMutex_);

    originalPolicy_ = std::move(other.originalPolicy_);
    encryptionKey_ = std::move(other.encryptionKey_);
    pakStream_ = std::move(other.pakStream_);
    pakFilename_ = std::move(other.pakFilename_);
    header_ = other.header_;
    alignment_ = other.alignment_;
    regionBase_ = other.regionBase_;

    snapshotOwner_ = std::move(other.snapshotOwner_);
    snapshot_.store(other.snapshot_.load(std::memory_order_relaxed),
                    std::memory_order_relaxed);
    other.snapshot_.store(nullptr, std::memory_order_relaxed);

    cacheOptionsOwner_ = std::move(other.cacheOptionsOwner_);
    cacheOptions_.store(cacheOptionsOwner_.get(), std::memory_order_relaxed);
    other.cacheOptions_.store(nullptr, std::memory_order_relaxed);
    cacheStats_ = other.cacheStats_;
    sourceReads_.Store(other.sourceReads_.Load());
    other.sourceReads_.Reset();
    AdoptMemoryShards(other);
    effectivePersistentCacheDirectory_ = std::move(other.effectivePersistentCacheDirectory_);
    // mutex_ and streamMutex_ stay as-is (non-movable)

    other.alignment_ = 1;
    return *this;
}

bool PakReader::Open(const std::string& pakFilename)
{
    return Open(pakFilename, PakOpenOptions{});
}

bool PakReader::Open(const std::string& pakFilename, const PakOpenOptions& options)
{
    std::unique_lock lock(mutex_);
    CloseLocked();

    try {
        pakFilename_ = pakFilename;

        // A pak may be a sub-range of a larger container file (for example
        // an asset stored uncompressed inside an application package). Every
        // offset in the archive is relative to regionBase_; pakFileSize is
        // the region's length, never the container's.
        regionBase_ = options.regionOffset;
        const auto resolveRegion = [&](uint64_t containerSize, uint64_t& regionSize) {
            if (regionBase_ > containerSize ||
                (options.regionSize != 0 && options.regionSize > containerSize - regionBase_)) {
                Log(PakLogLevel::Error, "PakReader::Open: Region outside the file: " + pakFilename);
                return false;
            }
            regionSize = options.regionSize != 0 ? options.regionSize : containerSize - regionBase_;
            return true;
        };

        // Map first. On the mapped path the archive is opened exactly once and
        // the header, record table and name blob are parsed in place: no
        // stream, no bulk copy of the metadata, and no close-and-reopen to
        // switch to the mapping afterwards. The stream is only the fallback
        // for when mapping is unavailable.
        auto guard = std::allocate_shared<PakInternal::MappedFileGuard>(
            PakIssuedAllocator<PakInternal::MappedFileGuard>(originalPolicy_));
        guard->mf = PakPlatform::MapFileReadOnly(pakFilename.c_str());
        const bool useMmap = guard->mf.data != nullptr;
        if (!useMmap) guard.reset();

        uint64_t pakFileSize = 0;
        const uint8_t* mapped = nullptr;
        if (useMmap) {
            if (!resolveRegion(guard->mf.size, pakFileSize)) return false;
            if (regionBase_ != 0 || pakFileSize != guard->mf.size) {
                // Expose only the region; UnmapFile still releases the whole mapping.
                guard->mf.data = static_cast<char*>(guard->mf.data) + regionBase_;
                guard->mf.headSkip = regionBase_;
                guard->mf.size = pakFileSize;
            }
            mapped = static_cast<const uint8_t*>(guard->mf.data);
            if (!ReadPakHeader(mapped, pakFileSize, header_)) return false;
        } else {
            if (originalPolicy_) originalPolicy_->mark_incomplete();
            pakStream_.open(PakPlatform::PathFromUtf8(pakFilename), std::ios::binary);
            if (!pakStream_) {
                Log(PakLogLevel::Error, "PakReader::Open: Unable to open pak file: " + pakFilename);
                return false;
            }
            pakStream_.seekg(0, std::ios::end);
            const uint64_t containerSize = SafeStreamPos(pakStream_, pakStream_.tellg());
            if (!pakStream_ || !resolveRegion(containerSize, pakFileSize)) {
                pakStream_.close();
                return false;
            }
            pakStream_.seekg(static_cast<std::streamoff>(regionBase_), std::ios::beg);
            if (!pakStream_ || !ReadPakHeader(pakStream_, header_)) {
                pakStream_.close();
                return false;
            }
        }
        alignment_ = (header_.alignment > 0) ? header_.alignment : 1;

        uint64_t fingerprint = FNV_OFFSET_BASIS;
        {
            std::error_code ec;
            fs::path absolutePath = fs::absolute(PakPlatform::PathFromUtf8(pakFilename), ec);
            std::string pathForHash = ec ? pakFilename : PakPlatform::PathToUtf8(absolutePath);
            HashString(fingerprint, pathForHash);
            HashValue(fingerprint, pakFileSize);
            HashValue(fingerprint, regionBase_);
            HashValue(fingerprint, header_.numFiles);
            HashValue(fingerprint, header_.fileTableOffset);
            uint64_t modifiedTime = FileTimeFingerprint(PakPlatform::PathFromUtf8(pakFilename));
            HashValue(fingerprint, modifiedTime);
        }

        if (header_.fileTableOffset > pakFileSize) {
            Log(PakLogLevel::Error, "PakReader::Open: Invalid file table offset.");
            pakStream_.close();
            return false;
        }

        const uint32_t numFiles = header_.numFiles;
        if (header_.nameBlobSize > pakFileSize ||
            header_.nameBlobOffset > pakFileSize - header_.nameBlobSize) {
            Log(PakLogLevel::Error, "PakReader::Open: Name blob outside archive bounds.");
            pakStream_.close();
            return false;
        }
        if (static_cast<uint64_t>(numFiles) * sizeof(PakEntryRecord) >
                pakFileSize - header_.fileTableOffset) {
            Log(PakLogLevel::Error, "PakReader::Open: Entry table outside archive bounds.");
            pakStream_.close();
            return false;
        }

        // Bounds and budgets are established before any archive-sized container.
        const uint64_t recordBytes = static_cast<uint64_t>(numFiles) * sizeof(PakEntryRecord);
        const uint64_t tableEnd = header_.fileTableOffset + recordBytes;
        const uint64_t namesEnd = header_.nameBlobOffset + header_.nameBlobSize;
        const auto overlaps = [](uint64_t begin, uint64_t length,
                                 uint64_t otherBegin, uint64_t otherEnd) {
            return length != 0 && otherBegin < otherEnd &&
                begin < otherEnd && otherBegin < begin + length;
        };
        if (header_.fileTableOffset < sizeof(PakHeader) ||
            header_.nameBlobOffset < sizeof(PakHeader) ||
            overlaps(header_.fileTableOffset, recordBytes, header_.nameBlobOffset, namesEnd) ||
            (alignment_ & (alignment_ - 1)) != 0) {
            Log(PakLogLevel::Error, "PakReader::Open: Invalid metadata layout or alignment.");
            pakStream_.close();
            return false;
        }
        uint64_t slotCount = numFiles == 0 ? 0 : 16;
        const uint64_t requiredSlots = (static_cast<uint64_t>(numFiles) * 10 + 6) / 7;
        while (slotCount != 0 && slotCount < requiredSlots) slotCount <<= 1;
        uint64_t metadataRemaining = options.maxMetadataBytes;
        const auto charge = [&metadataRemaining](uint64_t bytes) {
            if (bytes > metadataRemaining) return false;
            metadataRemaining -= bytes;
            return true;
        };
        if (numFiles > options.maxEntries ||
            !charge(recordBytes) ||
            !charge(static_cast<uint64_t>(numFiles) * sizeof(PakFileInfo)) ||
            !charge(header_.nameBlobSize) ||
            !charge(slotCount * sizeof(LookupSlot)) ||
            numFiles > std::vector<PakEntryRecord>{}.max_size() ||
            numFiles > std::vector<PakFileInfo>{}.max_size() ||
            slotCount > std::vector<LookupSlot>{}.max_size() ||
            header_.nameBlobSize > std::vector<char>{}.max_size() ||
            recordBytes > static_cast<uint64_t>((std::numeric_limits<std::streamsize>::max)()) ||
            header_.nameBlobSize > static_cast<uint64_t>((std::numeric_limits<std::streamsize>::max)()) ||
            pakFileSize > static_cast<uint64_t>((std::numeric_limits<std::streamoff>::max)())) {
            Log(PakLogLevel::Error, "PakReader::Open: Archive exceeds metadata or entry budget.");
            pakStream_.close();
            return false;
        }

        // Ask for the whole metadata region up front. On a cold open this turns
        // a run of page faults across the table and names into one large read
        // the OS can issue at once; on a warm open it is a single cheap call.
        // Advisory only.
        if (useMmap) {
            const PakPlatform::PrefetchRange metadata[2] = {
                {header_.fileTableOffset, recordBytes},
                {header_.nameBlobOffset, header_.nameBlobSize},
            };
            PakPlatform::PrefetchMappedRanges(guard->mf, metadata, 2);
        }

        auto snapshot = std::allocate_shared<ReadSnapshot>(
            PakIssuedAllocator<ReadSnapshot>(originalPolicy_), originalPolicy_);
        snapshot->fileSize = pakFileSize;
        snapshot->archiveFingerprint = fingerprint;
        snapshot->verifyOnRead = options.verifyOnRead;
        snapshot->maxEntryDecodedBytes = options.maxEntryDecodedBytes;
        snapshot->decodeThreads = options.decodeThreads;

        RuntimeTable& table = snapshot->table;
        table.pakFilename = pakFilename_;
        table.namesLoaded = options.loadNames;

        // Mapped: records and names are read where they lie. Streaming: one
        // bulk read for the records and one for the names. Either way there
        // are no per-entry reads or allocations -- the point of the
        // fixed-size table.
        const uint8_t* recordBase = nullptr;
        const char* names = nullptr;
        std::vector<PakEntryRecord> records;
        if (useMmap) {
            recordBase = mapped + header_.fileTableOffset;
            if (header_.nameBlobSize > 0) {
                names = reinterpret_cast<const char*>(mapped + header_.nameBlobOffset);
            }
        } else if (numFiles > 0) {
            records.resize(numFiles);
            recordBase = reinterpret_cast<const uint8_t*>(records.data());
            pakStream_.seekg(static_cast<std::streamoff>(regionBase_ + header_.fileTableOffset), std::ios::beg);
            if (!pakStream_) {
                Log(PakLogLevel::Error, "PakReader::Open: Failed to seek to file table.");
                pakStream_.close();
                return false;
            }
            pakStream_.read(reinterpret_cast<char*>(records.data()),
                            static_cast<std::streamsize>(records.size() * sizeof(PakEntryRecord)));
            if (!pakStream_) {
                Log(PakLogLevel::Error, "PakReader::Open: Failed to read entry records.");
                pakStream_.close();
                return false;
            }
        }

        if (!useMmap && header_.nameBlobSize > 0) {
            table.nameBlob.resize(static_cast<size_t>(header_.nameBlobSize));
            pakStream_.seekg(static_cast<std::streamoff>(regionBase_ + header_.nameBlobOffset), std::ios::beg);
            if (!pakStream_) {
                Log(PakLogLevel::Error, "PakReader::Open: Failed to seek to name blob.");
                pakStream_.close();
                return false;
            }
            pakStream_.read(table.nameBlob.data(),
                            static_cast<std::streamsize>(table.nameBlob.size()));
            if (!pakStream_) {
                Log(PakLogLevel::Error, "PakReader::Open: Failed to read name blob.");
                pakStream_.close();
                return false;
            }
            names = table.nameBlob.data();
        }

        table.infos.resize(numFiles);

        // Validates records [begin, end) and fills their infos. Returns the
        // diagnostic for the first bad record (and its index), or nullptr.
        // Touches nothing shared except its own slice of infos, so disjoint
        // ranges can run concurrently.
        const auto validateRange = [&](uint32_t begin, uint32_t end,
                                       uint32_t& failedIndex) noexcept -> const char* {
            for (uint32_t i = begin; i < end; ++i) {
                failedIndex = i;
                // Copied out rather than referenced: the table may sit at any
                // offset in the mapping, and a local keeps every check below
                // reading the same bytes.
                PakEntryRecord record;
                std::memcpy(&record, recordBase + static_cast<size_t>(i) * sizeof(PakEntryRecord),
                            sizeof(PakEntryRecord));

                const uint64_t diskSize = record.compressedSize;
                const uint8_t compressionFlags = record.flags &
                    (PAK_FLAG_LZ4_COMPRESSED | PAK_FLAG_ZSTD_COMPRESSED);
                const bool chunked = PakInternal::IsChunked(record.flags);
                if ((record.flags & ~(PAK_FLAG_LZ4_COMPRESSED | PAK_FLAG_ZSTD_COMPRESSED | PAK_FLAG_CHUNKED)) != 0 ||
                    compressionFlags == (PAK_FLAG_LZ4_COMPRESSED | PAK_FLAG_ZSTD_COMPRESSED) ||
                    (chunked && (compressionFlags == 0 || record.chunkSizeLog2 < 12 || record.chunkSizeLog2 > 24)) ||
                    (!chunked && record.chunkSizeLog2 != 0) ||
                    (compressionFlags == 0 && diskSize != record.originalSize) ||
                    (compressionFlags != 0 && (record.originalSize == 0 || diskSize == 0 ||
                        record.originalSize > MAX_COMPRESSIBLE_ENTRY_SIZE || diskSize > MAX_COMPRESSIBLE_ENTRY_SIZE)) ||
                    record.originalSize > options.maxEntryDecodedBytes) {
                    return "PakReader::Open: Invalid entry flags, sizes, or decoded-size budget.";
                }
                if (record.offset > pakFileSize || diskSize > pakFileSize - record.offset) {
                    return "PakReader::Open: Entry exceeds archive bounds.";
                }
                if (record.offset < sizeof(PakHeader) ||
                    overlaps(record.offset, diskSize, header_.fileTableOffset, tableEnd) ||
                    overlaps(record.offset, diskSize, header_.nameBlobOffset, namesEnd)) {
                    return "PakReader::Open: Entry overlaps archive metadata.";
                }
                // Names are bounds-checked against the blob size from the header, so
                // this holds whether or not the blob was actually loaded.
                if (record.nameLength == 0 ||
                    record.nameOffset > header_.nameBlobSize ||
                    record.nameLength > header_.nameBlobSize - record.nameOffset) {
                    return "PakReader::Open: Name range outside the name blob.";
                }

                PakFileInfo& info = table.infos[i];
                info.originalSize = record.originalSize;
                info.compressedSize = record.compressedSize;
                info.offset = record.offset;
                info.pathHash = record.pathHash;
                info.contentHash = record.contentHash;
                info.flags = record.flags;
                info.compressed = PakInternal::IsCompressed(record.flags);
                if (chunked) info.chunkSize = 1u << record.chunkSizeLog2;

                if (names) {
                    // On the mapped path this view points into the mapping, which
                    // the snapshot owns for as long as the table exists.
                    std::string_view name(names + record.nameOffset, record.nameLength);
                    if (!IsCanonicalEntryName(name) || PakPathHash(name) != record.pathHash) {
                        return "PakReader::Open: Invalid canonical filename or path hash.";
                    }
                    if (options.loadNames) info.filename = name;
                }
            }
            return nullptr;
        };

        // Large tables are validated in parallel slices. Every check is
        // independent per record, so this is a straight split; the earliest
        // failing record decides the diagnostic, exactly as a serial pass
        // would. Small tables stay on this thread, where starting workers
        // would cost more than it saves.
        constexpr uint32_t kEntriesPerWorker = 8192;
        constexpr uint32_t kMaxWorkers = 8;
        uint32_t workers = numFiles / kEntriesPerWorker;
        const uint32_t hardware = (std::max)(1u, std::thread::hardware_concurrency());
        workers = (std::min)({workers, hardware, kMaxWorkers});
        if (workers < 2) workers = 1;

        struct SliceResult {
            const char* error = nullptr;
            uint32_t failedIndex = 0;
        };
        std::array<SliceResult, kMaxWorkers> results{};
        const uint32_t sliceSize = workers > 1 ? (numFiles + workers - 1) / workers : numFiles;
        const auto runSlice = [&](uint32_t slice) noexcept {
            const uint32_t begin = slice * sliceSize;
            const uint32_t end = (std::min)(numFiles, begin + sliceSize);
            results[slice].error = validateRange(begin, end, results[slice].failedIndex);
        };
        {
            std::vector<std::thread> threads;
            uint32_t inlineFrom = 1;
            try {
                threads.reserve(workers - 1);
                for (uint32_t slice = 1; slice < workers; ++slice) {
                    threads.emplace_back(runSlice, slice);
                    inlineFrom = slice + 1;
                }
            } catch (const std::exception&) {
                // Could not start a worker (system_error or bad_alloc): the remaining slices just run here.
            }
            runSlice(0);
            for (uint32_t slice = inlineFrom; slice < workers; ++slice) runSlice(slice);
            for (auto& thread : threads) thread.join();
        }
        for (uint32_t slice = 0; slice < workers; ++slice) {
            if (results[slice].error) {
                Log(PakLogLevel::Error, results[slice].error);
                pakStream_.close();
                return false;
            }
        }
        if (!options.loadNames) decltype(table.nameBlob){table.nameBlob.get_allocator()}.swap(table.nameBlob);

        if (!BuildLookupTable(table)) {
            Log(PakLogLevel::Error, "PakReader::Open: Duplicate path hash in file table.");
            pakStream_.close();
            return false;
        }

        // The record table is never read again -- infos now holds it -- and
        // without resident names neither is the name blob, so their pages
        // leave the working set instead of lingering as metadata nobody uses.
        if (useMmap) {
            PakPlatform::ReleaseMappedRange(guard->mf, header_.fileTableOffset, recordBytes);
            if (!options.loadNames) {
                PakPlatform::ReleaseMappedRange(guard->mf, header_.nameBlobOffset,
                                                header_.nameBlobSize);
            }
        }

        // Streaming keeps the stream it parsed with; the mapped path never
        // opened one.
        snapshot->useMmap = useMmap;
        if (useMmap) {
            snapshot->guardPtr = guard.get();
            snapshot->guard = std::move(guard);
        } else {
            pakStream_.clear();
        }

        {
            std::lock_guard cacheLock(cacheMutex_);
            ResolvePersistentCacheDirectoryLocked();
        }

        // Publish last. Everything the snapshot points at is fully constructed
        // before this store, and the release ordering pairs with the acquire load
        // in AcquireSnapshot() so readers observe it completely initialized.
        snapshotOwner_ = std::move(snapshot);
        snapshot_.store(snapshotOwner_.get(), std::memory_order_release);

        Log(PakLogLevel::Info, "PakReader::Open: Opened '" + pakFilename + "' with " +
            std::to_string(header_.numFiles) + " files" +
            (snapshotOwner_->useMmap ? " (memory-mapped)" : " (streaming)") + ".");
        return true;
    } catch (const fs::filesystem_error&) {
        CloseLocked();
        return false;
    } catch (const std::bad_alloc&) {
        CloseLocked();
        return false;
    } catch (const std::length_error&) {
        CloseLocked();
        return false;
    }
}

void PakReader::CloseLocked()
{
    // Unpublish before releasing. After this store no new read can reach the
    // snapshot; the documented threading contract (no Close() concurrent with
    // reads) covers reads already inside one. PakView/PakSpan values already
    // handed out keep the mapping alive through their own shared_ptr.
    snapshot_.store(nullptr, std::memory_order_release);
    snapshotOwner_.reset();

    pakStream_.close();
    header_ = PakHeader{};
    alignment_ = 1;
    regionBase_ = 0;
    pakFilename_.clear();

    std::lock_guard cacheLock(cacheMutex_);
    for (auto& shard : memoryShards_) {
        std::lock_guard shardLock(shard.mutex);
        shard.entries.clear();
        shard.lru.clear();
        shard.bytes = 0;
    }
    cacheStats_.memoryBytes = 0;
}

void PakReader::Close()
{
    std::unique_lock lock(mutex_);
    CloseLocked();
}

bool PakReader::IsOpen() const
{
    return AcquireSnapshot() != nullptr;
}

bool PakReader::IsMapped() const
{
    const ReadSnapshot* snapshot = AcquireSnapshot();
    return snapshot != nullptr && snapshot->useMmap;
}

std::intptr_t PakReader::SourceNativeHandle() const noexcept
{
    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (snapshot == nullptr || !snapshot->useMmap || snapshot->guardPtr == nullptr) return -1;
#ifndef PAK_NO_MMAP
    const PakPlatform::MappedFile& mf = snapshot->guardPtr->mf;
#ifdef _WIN32
    // The file handle, never mappingHandle. A null handle maps to the sentinel.
    if (mf.fileHandle == nullptr) return -1;
    return reinterpret_cast<std::intptr_t>(mf.fileHandle);
#else
    return mf.fd >= 0 ? static_cast<std::intptr_t>(mf.fd) : -1;
#endif
#else
    return -1;
#endif
}

bool PakReader::GetSourceFileIdentity(PakSourceFileIdentity& out) const
{
    out = {};
    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (snapshot == nullptr || !snapshot->useMmap || snapshot->guardPtr == nullptr) return false;
#ifndef PAK_NO_MMAP
    return PakPlatform::GetMappedFileIdentity(snapshot->guardPtr->mf, out);
#else
    return false;
#endif
}

// ---------------------------------------------------------------------------
// Handle lookup and metadata
// ---------------------------------------------------------------------------

bool PakReader::NeedsPathNormalization(std::string_view path)
{
    return path.find('\\') != std::string_view::npos ||
           (!path.empty() && path.front() == '/');
}

std::string PakReader::NormalizePath(std::string_view path)
{
    return PakInternal::NormalizePathSeparators(std::string(path));
}

// Builds the open-addressing name index over the path hashes the archive
// already stores and Open() validates. Kept at <=70%
// load; the table is sized once and never grows.
bool PakReader::BuildLookupTable(RuntimeTable& table)
{
    const size_t count = table.infos.size();
    if (count == 0) {
        table.lookup.clear();
        table.lookupMask = 0;
        return true;
    }

    uint64_t slotCount = 16;
    const uint64_t required = (static_cast<uint64_t>(count) * 10 + 6) / 7;
    while (slotCount < required) slotCount <<= 1;

    table.lookup.assign(static_cast<size_t>(slotCount), PakInternal::LookupSlot{});
    table.lookupMask = slotCount - 1;

    for (size_t i = 0; i < count; ++i) {
        const uint64_t pathHash = table.infos[i].pathHash;
        uint64_t position = pathHash & table.lookupMask;
        while (true) {
            PakInternal::LookupSlot& slot = table.lookup[static_cast<size_t>(position)];
            if (slot.entryIndex == PakFileHandle::InvalidIndex) {
                slot.hashTag = static_cast<uint32_t>(pathHash >> 32);
                slot.entryIndex = static_cast<uint32_t>(i);
                break;
            }
            if (slot.hashTag == static_cast<uint32_t>(pathHash >> 32) &&
                table.infos[slot.entryIndex].pathHash == pathHash) {
                // Two entries sharing a path hash means either a duplicate
                // path or a genuine collision. Either way the archive is
                // unusable as written, so refuse it rather than silently
                // making one of the two unreachable.
                return false;
            }
            position = (position + 1) & table.lookupMask;
        }
    }
    return true;
}

PakFileHandle PakReader::FindByHashInTable(const RuntimeTable& table, uint64_t pathHash,
                                           std::string_view verifyName)
{
    if (table.lookup.empty()) return {};

    const uint32_t tag = static_cast<uint32_t>(pathHash >> 32);
    uint64_t position = pathHash & table.lookupMask;
    while (true) {
        const PakInternal::LookupSlot& slot = table.lookup[static_cast<size_t>(position)];
        if (slot.entryIndex == PakFileHandle::InvalidIndex) return {};

        // The 32-bit tag rejects almost every non-match without touching the
        // entry array, so a probe usually costs one cache line, not two.
        if (slot.hashTag == tag) {
            const PakFileInfo& info = table.infos[slot.entryIndex];
            if (info.pathHash == pathHash) {
                // Confirm against the stored name when it is resident, so a
                // hash collision cannot hand back the wrong asset. With names
                // dropped there is nothing to confirm against and the 64-bit
                // hash has to stand on its own.
                if (!verifyName.empty() && !info.filename.empty() &&
                    info.filename != verifyName) {
                    return {};
                }
                return PakFileHandle{slot.entryIndex};
            }
        }
        position = (position + 1) & table.lookupMask;
    }
}

PakFileHandle PakReader::FindInTable(const RuntimeTable& table, std::string_view filename)
{
    if (filename.empty()) return {};

    if (NeedsPathNormalization(filename)) {
        const std::string normalized = NormalizePath(filename);
        return FindByHashInTable(table, PakPathHash(normalized), normalized);
    }
    return FindByHashInTable(table, PakPathHash(filename), filename);
}

PakFileHandle PakReader::Find(std::string_view filename) const
{
    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (!snapshot) return {};
    return FindInTable(snapshot->table, filename);
}

PakFileHandle PakReader::FindByHash(uint64_t pathHash) const
{
    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (!snapshot) return {};
    return FindByHashInTable(snapshot->table, pathHash, std::string_view{});
}

size_t PakReader::Resolve(std::span<const std::string_view> filenames,
                          std::span<PakFileHandle> handles) const
{
    size_t resolvedCount = 0;
    size_t count = std::min(filenames.size(), handles.size());

    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (!snapshot) {
        for (size_t i = 0; i < count; ++i) handles[i] = {};
        return 0;
    }

    for (size_t i = 0; i < count; ++i) {
        handles[i] = FindInTable(snapshot->table, filenames[i]);
        if (handles[i]) ++resolvedCount;
    }
    return resolvedCount;
}

const PakFileInfo* PakReader::Info(PakFileHandle handle) const
{
    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (!snapshot || !handle || handle.index >= snapshot->table.infos.size()) return nullptr;
    return &snapshot->table.infos[handle.index];
}

const PakFileInfo* PakReader::InfoByIndex(uint32_t index) const
{
    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (!snapshot || index >= snapshot->table.infos.size()) return nullptr;
    return &snapshot->table.infos[index];
}

// ---------------------------------------------------------------------------
// Read helpers
// ---------------------------------------------------------------------------

const PakReader::ReadSnapshot* PakReader::ResolveHandle(PakFileHandle handle,
    PakStatus& outStatus) const noexcept
{
    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (!snapshot) {
        outStatus = PakStatus::NotOpen;
        return nullptr;
    }
    if (!handle || handle.index >= snapshot->table.infos.size()) {
        outStatus = PakStatus::InvalidHandle;
        return nullptr;
    }
    outStatus = PakStatus::Ok;
    return snapshot;
}

PakStatus PakReader::ValidateReadRequest(const PakFileInfo& entry,
    uint64_t destinationSize, const ReadSnapshot& snapshot) const
{
    const uint64_t diskSize = entry.compressedSize;
    const bool compressed = PakInternal::IsCompressed(entry.flags);

    if (entry.offset > snapshot.fileSize || diskSize > snapshot.fileSize - entry.offset) {
        Log(PakLogLevel::Error, "PakReader::Read: Entry exceeds file bounds: " + EntryLabel(entry));
        return PakStatus::CorruptArchive;
    }

    if (!compressed && diskSize != entry.originalSize) {
        Log(PakLogLevel::Error, "PakReader::Read: Uncompressed entry has mismatched disk size: " + EntryLabel(entry));
        return PakStatus::CorruptArchive;
    }

    if (entry.originalSize > destinationSize) {
        return PakStatus::BufferTooSmall;
    }

    if (compressed && (entry.originalSize > MAX_COMPRESSIBLE_ENTRY_SIZE || diskSize > MAX_COMPRESSIBLE_ENTRY_SIZE)) {
        Log(PakLogLevel::Error, "PakReader::Read: Entry exceeds compressed size limit: " + EntryLabel(entry));
        return PakStatus::CorruptArchive;
    }

    return PakStatus::Ok;
}

PakStatus PakReader::ReadEntryToBuffer(const PakFileInfo& entry,
    std::span<uint8_t> destination, uint64_t* bytesWritten,
    const ReadSnapshot& snapshot) const
{
    if (bytesWritten) *bytesWritten = 0;

    const uint64_t diskSize = entry.compressedSize;
    const bool compressed = PakInternal::IsCompressed(entry.flags);

    PakStatus validation = ValidateReadRequest(entry, static_cast<uint64_t>(destination.size()), snapshot);
    if (validation != PakStatus::Ok) return validation;

    if (entry.originalSize == 0) {
        return PakStatus::Ok;
    }

    auto output = destination.first(static_cast<size_t>(entry.originalSize));

    const uint8_t* mappedPtr = nullptr;
    if (snapshot.useMmap && snapshot.guardPtr && snapshot.guardPtr->mf.data) {
        mappedPtr = static_cast<const uint8_t*>(snapshot.guardPtr->mf.data) + entry.offset;
    }

    if (!compressed) {
        if (mappedPtr) {
            std::memcpy(output.data(), mappedPtr, output.size());
        } else {
            if (diskSize > static_cast<uint64_t>((std::numeric_limits<std::streamsize>::max)())) {
                return PakStatus::IoError;
            }
            std::lock_guard streamLock(streamMutex_);
            pakStream_.clear();
            pakStream_.seekg(static_cast<std::streamoff>(regionBase_ + entry.offset), std::ios::beg);
            if (!pakStream_) return PakStatus::IoError;
            pakStream_.read(reinterpret_cast<char*>(output.data()),
                            static_cast<std::streamsize>(diskSize));
            if (!pakStream_) return PakStatus::IoError;
        }

        // output currently holds the raw on-disk bytes (pre-decrypt) -- verify
        // here, before EncryptDecryptSpan mutates them in place.
        if (snapshot.verifyOnRead) {
            uint64_t hash = HashBytesFast(output.data(), output.size());
            if (hash != entry.contentHash) {
                Log(PakLogLevel::Error, "PakReader::Read: Content hash mismatch: " + EntryLabel(entry));
                return PakStatus::HashMismatch;
            }
        }

        EncryptDecryptSpan(output, encryptionKey_);
        if (bytesWritten) *bytesWritten = entry.originalSize;
        return PakStatus::Ok;
    }

    const uint8_t* compressedData = mappedPtr;
    std::vector<uint8_t> compressedScratch;
    if (!compressedData || !encryptionKey_.empty()) {
        if (diskSize > static_cast<uint64_t>((std::numeric_limits<std::streamsize>::max)())) {
            return PakStatus::IoError;
        }

        compressedScratch.resize(static_cast<size_t>(diskSize));
        if (mappedPtr) {
            std::memcpy(compressedScratch.data(), mappedPtr, compressedScratch.size());
        } else {
            std::lock_guard streamLock(streamMutex_);
            pakStream_.clear();
            pakStream_.seekg(static_cast<std::streamoff>(regionBase_ + entry.offset), std::ios::beg);
            if (!pakStream_) return PakStatus::IoError;
            pakStream_.read(reinterpret_cast<char*>(compressedScratch.data()),
                            static_cast<std::streamsize>(diskSize));
            if (!pakStream_) return PakStatus::IoError;
        }

        // compressedScratch currently holds the raw on-disk bytes (pre-decrypt,
        // still compressed) -- verify before EncryptDecryptSpan mutates them.
        if (snapshot.verifyOnRead) {
            uint64_t hash = HashBytesFast(compressedScratch.data(), compressedScratch.size());
            if (hash != entry.contentHash) {
                Log(PakLogLevel::Error, "PakReader::Read: Content hash mismatch: " + EntryLabel(entry));
                return PakStatus::HashMismatch;
            }
        }

        EncryptDecryptSpan(compressedScratch, encryptionKey_);
        compressedData = compressedScratch.data();
    } else if (snapshot.verifyOnRead) {
        // compressedData points directly at mapped, unencrypted on-disk bytes.
        uint64_t hash = HashBytesFast(compressedData, diskSize);
        if (hash != entry.contentHash) {
            Log(PakLogLevel::Error, "PakReader::Read: Content hash mismatch: " + EntryLabel(entry));
            return PakStatus::HashMismatch;
        }
    }

    PakStatus decompressStatus;
    if (PakInternal::IsChunked(entry.flags)) {
        // A full read of a chunked entry is just the whole range: every chunk,
        // decoded in order straight into the destination.
        thread_local std::vector<uint8_t> chunkScratch;
        decompressStatus = PakInternal::DecompressChunkedRange(
            entry.flags, compressedData, diskSize, entry.originalSize,
            0, output.data(), entry.originalSize, chunkScratch, snapshot.decodeThreads);
    } else {
        decompressStatus = PakInternal::DecompressBuffer(
            entry.flags, compressedData, diskSize, output.data(), entry.originalSize);
    }
    if (decompressStatus != PakStatus::Ok) {
        Log(PakLogLevel::Error, "PakReader::Read: Decompression failed for: " + EntryLabel(entry));
        return decompressStatus;
    }

    if (bytesWritten) *bytesWritten = entry.originalSize;
    return PakStatus::Ok;
}

// ---------------------------------------------------------------------------
// Engine read API
// ---------------------------------------------------------------------------

PakStatus PakReader::View(PakFileHandle handle, PakView& outView) const
{
    outView = PakView{};

    PakStatus status = PakStatus::Ok;
    const ReadSnapshot* snapshotPtr = ResolveHandle(handle, status);
    if (!snapshotPtr) return status;
    const ReadSnapshot& snapshot = *snapshotPtr;

    const auto& entry = snapshot.table.infos[handle.index];
    if (PakInternal::IsCompressed(entry.flags) || !encryptionKey_.empty()) {
        return PakStatus::Unsupported;
    }
    if (!snapshot.useMmap || !snapshot.guardPtr || !snapshot.guardPtr->mf.data) {
        return PakStatus::Unsupported;
    }
    if (entry.offset > snapshot.fileSize || entry.originalSize > snapshot.fileSize - entry.offset) {
        return PakStatus::CorruptArchive;
    }

    outView.data = static_cast<const uint8_t*>(snapshot.guardPtr->mf.data) + entry.offset;
    outView.size = entry.originalSize;
    outView.mapped = true;
    // The one reference count the read path still takes. PakView is
    // documented to stay valid after Close(), which requires it to own a
    // share of the mapping -- there is no way to honour that without it.
    outView.mappingRef_ = snapshot.guard;
    return PakStatus::Ok;
}

PakStatus PakReader::Read(PakFileHandle handle, std::span<uint8_t> destination,
                          uint64_t* bytesWritten) const
{
    PakStatus status = PakStatus::Ok;
    const ReadSnapshot* snapshotPtr = ResolveHandle(handle, status);
    if (!snapshotPtr) return status;
    const ReadSnapshot& snapshot = *snapshotPtr;

    const auto& entry = snapshot.table.infos[handle.index];
    return ReadEntryWithCache(handle, entry, destination, bytesWritten, snapshot);
}

PakStatus PakReader::Load(PakFileHandle handle, std::vector<uint8_t>& outData) const
{
    PakStatus status = PakStatus::Ok;
    const ReadSnapshot* snapshotPtr = ResolveHandle(handle, status);
    if (!snapshotPtr) {
        outData.clear();
        return status;
    }
    const ReadSnapshot& snapshot = *snapshotPtr;

    const auto& entry = snapshot.table.infos[handle.index];
    if (entry.originalSize > snapshot.maxEntryDecodedBytes ||
        entry.originalSize > static_cast<uint64_t>(outData.max_size())) {
        outData.clear();
        return PakStatus::InvalidArgument;
    }

    // Validate structural and decoder constraints before allocation, rather
    // than resizing from an untrusted declaration and checking afterward.
    status = ValidateReadRequest(entry, entry.originalSize, snapshot);
    if (status != PakStatus::Ok) {
        outData.clear();
        return status;
    }
    try {
        outData.resize(static_cast<size_t>(entry.originalSize));
        status = ReadEntryWithCache(handle, entry, outData, nullptr, snapshot);
    } catch (const fs::filesystem_error&) {
        status = PakStatus::IoError;
    } catch (const std::bad_alloc&) {
        status = PakStatus::IoError;
    } catch (const std::length_error&) {
        status = PakStatus::InvalidArgument;
    }
    if (status != PakStatus::Ok) outData.clear();
    return status;
}

PakStatus PakReader::ReadRange(PakFileHandle handle, uint64_t rangeOffset,
                               std::span<uint8_t> destination, uint64_t* bytesWritten) const
{
    if (bytesWritten) *bytesWritten = 0;

    PakStatus status = PakStatus::Ok;
    const ReadSnapshot* snapshotPtr = ResolveHandle(handle, status);
    if (!snapshotPtr) return status;
    const ReadSnapshot& snapshot = *snapshotPtr;

    const auto& entry = snapshot.table.infos[handle.index];

    // A chunked entry carries its own block index, so a range read only has
    // to decode the blocks that range actually covers.
    if (PakInternal::IsChunked(entry.flags)) {
        if (rangeOffset > entry.originalSize ||
            destination.size() > entry.originalSize - rangeOffset) {
            return PakStatus::InvalidArgument;
        }
        if (entry.offset > snapshot.fileSize ||
            entry.compressedSize > snapshot.fileSize - entry.offset) {
            Log(PakLogLevel::Error,
                "PakReader::ReadRange: Entry exceeds file bounds: " + EntryLabel(entry));
            return PakStatus::CorruptArchive;
        }
        if (destination.empty()) return PakStatus::Ok;

        const uint8_t* payload = nullptr;
        std::vector<uint8_t> payloadScratch;
        if (snapshot.useMmap && snapshot.guardPtr && snapshot.guardPtr->mf.data &&
            encryptionKey_.empty()) {
            payload = static_cast<const uint8_t*>(snapshot.guardPtr->mf.data) + entry.offset;
        } else {
            // Without a mapping -- or with encryption in play -- the payload
            // has to be materialized first. The chunk table is at its head, so
            // the whole payload is needed before any block can be located.
            if (entry.compressedSize >
                static_cast<uint64_t>((std::numeric_limits<std::streamsize>::max)())) {
                return PakStatus::IoError;
            }
            payloadScratch.resize(static_cast<size_t>(entry.compressedSize));
            if (snapshot.useMmap && snapshot.guardPtr && snapshot.guardPtr->mf.data) {
                std::memcpy(payloadScratch.data(),
                            static_cast<const uint8_t*>(snapshot.guardPtr->mf.data) + entry.offset,
                            payloadScratch.size());
            } else {
                std::lock_guard streamLock(streamMutex_);
                pakStream_.clear();
                pakStream_.seekg(static_cast<std::streamoff>(regionBase_ + entry.offset), std::ios::beg);
                if (!pakStream_) return PakStatus::IoError;
                pakStream_.read(reinterpret_cast<char*>(payloadScratch.data()),
                                static_cast<std::streamsize>(payloadScratch.size()));
                if (!pakStream_) return PakStatus::IoError;
            }
            EncryptDecryptSpan(payloadScratch, encryptionKey_);
            payload = payloadScratch.data();
        }

        thread_local std::vector<uint8_t> chunkScratch;
        PakStatus chunkStatus = PakInternal::DecompressChunkedRange(
            entry.flags, payload, entry.compressedSize, entry.originalSize,
            rangeOffset, destination.data(), destination.size(), chunkScratch,
            snapshot.decodeThreads);
        if (chunkStatus != PakStatus::Ok) return chunkStatus;

        if (bytesWritten) *bytesWritten = destination.size();
        return PakStatus::Ok;
    }

    // Whole-entry compressed frames have no internal index, so there is no way
    // to reach an arbitrary offset without decoding everything before it. Fail
    // closed rather than faking partial-read semantics via a full decode --
    // build the archive with PakOptions::compressionChunkSize set if these
    // entries need range reads.
    if (PakInternal::IsCompressed(entry.flags)) {
        return PakStatus::Unsupported;
    }

    if (entry.compressedSize != entry.originalSize) {
        Log(PakLogLevel::Error, "PakReader::ReadRange: Uncompressed entry has mismatched disk size: " + EntryLabel(entry));
        return PakStatus::CorruptArchive;
    }

    if (rangeOffset > entry.originalSize ||
        destination.size() > entry.originalSize - rangeOffset) {
        return PakStatus::InvalidArgument;
    }

    if (entry.offset > snapshot.fileSize || entry.originalSize > snapshot.fileSize - entry.offset) {
        Log(PakLogLevel::Error, "PakReader::ReadRange: Entry exceeds file bounds: " + EntryLabel(entry));
        return PakStatus::CorruptArchive;
    }

    const uint64_t diskOffset = entry.offset + rangeOffset;

    if (snapshot.useMmap && snapshot.guardPtr && snapshot.guardPtr->mf.data) {
        const uint8_t* mappedPtr = static_cast<const uint8_t*>(snapshot.guardPtr->mf.data) + diskOffset;
        if (!destination.empty()) {
            std::memcpy(destination.data(), mappedPtr, destination.size());
        }
    } else {
        if (destination.size() > static_cast<uint64_t>((std::numeric_limits<std::streamsize>::max)())) {
            return PakStatus::IoError;
        }
        std::lock_guard streamLock(streamMutex_);
        pakStream_.clear();
        pakStream_.seekg(static_cast<std::streamoff>(regionBase_ + diskOffset), std::ios::beg);
        if (!pakStream_) return PakStatus::IoError;
        if (!destination.empty()) {
            pakStream_.read(reinterpret_cast<char*>(destination.data()),
                            static_cast<std::streamsize>(destination.size()));
            if (!pakStream_) return PakStatus::IoError;
        }
    }

    // XOR-with-repeating-key is range-safe: byte i only depends on
    // key[i % keyLength], so offset the key index by rangeOffset instead of
    // decrypting from the start of the entry.
    if (!encryptionKey_.empty() && !destination.empty()) {
        EncryptDecryptSpan(destination, encryptionKey_, rangeOffset);
    }

    if (bytesWritten) *bytesWritten = destination.size();
    return PakStatus::Ok;
}

size_t PakReader::ReadBatch(std::span<PakReadRequest> requests,
                            const PakBatchOptions& options) const
{
    if (requests.empty()) return 0;

    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (!snapshot) {
        for (auto& request : requests) {
            request.status = PakStatus::NotOpen;
            request.bytesWritten = 0;
        }
        return 0;
    }

    // Order is decided here rather than by mutating the caller's array: an
    // engine builds its request list in whatever order assets were asked for,
    // and having that list come back permuted would be a nasty surprise.
    // Sort keys are materialized rather than dereferenced inside the
    // comparator: sorting indices would chase two pointers into the entry
    // array per comparison, and that indirection costs more than the ordering
    // buys back.
    thread_local std::vector<std::pair<uint64_t, uint32_t>> order;
    order.clear();
    order.reserve(requests.size());

    bool alreadyOrdered = true;
    uint64_t previousOffset = 0;
    for (uint32_t i = 0; i < static_cast<uint32_t>(requests.size()); ++i) {
        PakReadRequest& request = requests[i];
        request.bytesWritten = 0;

        if (!request.handle || request.handle.index >= snapshot->table.infos.size()) {
            request.status = PakStatus::InvalidHandle;
            continue;
        }
        request.status = PakStatus::Ok;

        const uint64_t offset = snapshot->table.infos[request.handle.index].offset;
        if (!order.empty() && offset < previousOffset) alreadyOrdered = false;
        previousOffset = offset;
        order.emplace_back(offset, i);
    }
    if (order.empty()) return 0;

    // An engine that resolves handles in archive order hands them over already
    // sorted; skipping the sort then is free.
    if (!alreadyOrdered) std::sort(order.begin(), order.end());

    // Hint every entry before consuming any of them, so faults can be in
    // flight concurrently instead of one blocking fault per read. Purely
    // advisory: a failed hint changes nothing about correctness.
    //
    // Coalescing first matters more than it looks. Entries are already sorted
    // by offset, and archives are written in that same order, so a batch
    // typically collapses to a handful of spans. Issuing one hint per entry
    // instead costs one syscall per entry, which is enough to make ReadBatch
    // several times *slower* than a plain read loop whenever the pages are
    // already resident.
    if (options.prefetch && snapshot->useMmap && snapshot->guardPtr &&
        snapshot->guardPtr->mf.data) {
        // Ranges closer together than this are merged: the gap costs less to
        // fault in than a separate hint costs to issue.
        constexpr uint64_t kCoalesceGap = 64ull * 1024;

        thread_local std::vector<PakPlatform::PrefetchRange> ranges;
        ranges.clear();
        ranges.reserve(order.size());

        for (const auto& [offset, index] : order) {
            const PakFileInfo& entry = snapshot->table.infos[requests[index].handle.index];
            if (entry.compressedSize == 0) continue;

            if (!ranges.empty()) {
                PakPlatform::PrefetchRange& last = ranges.back();
                const uint64_t lastEnd = last.offset + last.size;
                if (entry.offset >= last.offset && entry.offset <= lastEnd + kCoalesceGap) {
                    const uint64_t newEnd = (std::max)(lastEnd, entry.offset + entry.compressedSize);
                    last.size = newEnd - last.offset;
                    continue;
                }
            }
            ranges.push_back(PakPlatform::PrefetchRange{entry.offset, entry.compressedSize});
        }

        if (!ranges.empty()) {
            PakPlatform::PrefetchMappedRanges(snapshot->guardPtr->mf, ranges.data(),
                                              ranges.size());
        }
    }

    size_t succeeded = 0;
    for (const auto& [offset, index] : order) {
        PakReadRequest& request = requests[index];
        const PakFileInfo& entry = snapshot->table.infos[request.handle.index];

        request.status = ReadEntryWithCache(request.handle, entry, request.destination,
                                            &request.bytesWritten, *snapshot);
        if (request.status == PakStatus::Ok) ++succeeded;
    }
    return succeeded;
}

PakStatus PakReader::VerifyEntry(PakFileHandle handle) const
{
    PakStatus status = PakStatus::Ok;
    const ReadSnapshot* snapshotPtr = ResolveHandle(handle, status);
    if (!snapshotPtr) return status;
    const ReadSnapshot& snapshot = *snapshotPtr;

    const auto& entry = snapshot.table.infos[handle.index];

    uint64_t hash = 0;
    status = HashEntrySourceBytes(entry, snapshot, hash);
    if (status != PakStatus::Ok) return status;

    return hash == entry.contentHash ? PakStatus::Ok : PakStatus::HashMismatch;
}

PakStatus PakReader::Prefetch(PakFileHandle handle) const
{
    PakStatus status = PakStatus::Ok;
    const ReadSnapshot* snapshotPtr = ResolveHandle(handle, status);
    if (!snapshotPtr) return status;
    const ReadSnapshot& snapshot = *snapshotPtr;

    const auto& entry = snapshot.table.infos[handle.index];
    if (entry.compressedSize == 0) return PakStatus::Ok;
    if (!snapshot.useMmap || !snapshot.guardPtr || !snapshot.guardPtr->mf.data) {
        if (!PakPlatform::PrefetchFileRange(snapshot.table.pakFilename.c_str(),
                                            regionBase_ + entry.offset, entry.compressedSize)) {
            return PakStatus::IoError;
        }
        return PakStatus::Ok;
    }
    if (!PakPlatform::PrefetchMappedRange(snapshot.guardPtr->mf, entry.offset, entry.compressedSize)) {
        return PakStatus::IoError;
    }
    return PakStatus::Ok;
}

// ---------------------------------------------------------------------------
// Convenience wrappers
// ---------------------------------------------------------------------------

std::vector<uint8_t> PakReader::ReadFile(const std::string& filename) const
{
    PakFileHandle handle = Find(filename);
    if (!handle) {
        Log(PakLogLevel::Error, "PakReader::ReadFile: File not found: " + filename);
        return {};
    }

    std::vector<uint8_t> data;
    PakStatus status = Load(handle, data);
    if (status != PakStatus::Ok) {
        Log(PakLogLevel::Error, "PakReader::ReadFile: " + std::string(PakStatusToString(status)) +
            " for file: " + filename);
        return {};
    }
    return data;
}

std::shared_ptr<std::vector<uint8_t>> PakReader::LoadFile(const std::string& filename) const
{
    PakFileHandle handle = Find(filename);
    if (!handle) return nullptr;

    auto data = std::make_shared<std::vector<uint8_t>>();
    PakStatus status = Load(handle, *data);
    return status == PakStatus::Ok ? data : nullptr;
}

PakSpan PakReader::ReadFileZeroCopy(const std::string& filename) const
{
    PakSpan span;
    PakFileHandle handle = Find(filename);
    if (!handle) {
        Log(PakLogLevel::Error, "PakReader::ReadFileZeroCopy: File not found: " + filename);
        return span;
    }

    PakView view;
    PakStatus status = View(handle, view);
    if (status == PakStatus::Ok) {
        span.data = view.data;
        span.size = view.size;
        span.ownsData = false;
        span.mappingRef_ = std::move(view.mappingRef_);
        return span;
    }

    auto data = std::make_shared<std::vector<uint8_t>>();
    status = Load(handle, *data);
    if (status != PakStatus::Ok) return span;

    if (data->empty()) {
        span.data = nullptr;
        span.size = 0;
        span.ownsData = true;
        span.cachedDataRef_ = std::move(data);
        return span;
    }

    span.data = data->data();
    span.size = data->size();
    span.ownsData = true;
    span.cachedDataRef_ = std::move(data);
    return span;
}

bool PakReader::FileExists(std::string_view filename) const
{
    return static_cast<bool>(Find(filename));
}

uint32_t PakReader::GetFileCount() const
{
    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (!snapshot) return 0;
    return static_cast<uint32_t>(snapshot->table.infos.size());
}

PakReader::FileInfo PakReader::GetFileInfo(const std::string& filename) const
{
    FileInfo info{};
    info.found = false;
    info.compressed = false;
    info.originalSize = 0;
    info.compressedSize = 0;

    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (!snapshot) return info;

    PakFileHandle handle = FindInTable(snapshot->table, filename);
    if (handle) {
        const PakFileInfo& runtimeInfo = snapshot->table.infos[handle.index];
        info.filename = std::string(runtimeInfo.filename);
        info.originalSize = runtimeInfo.originalSize;
        info.compressedSize = runtimeInfo.compressedSize;
        info.compressed = runtimeInfo.compressed;
        info.found = true;
    }
    return info;
}

// ---------------------------------------------------------------------------
// Enumeration
// ---------------------------------------------------------------------------

std::vector<std::string> PakReader::ListFiles() const
{
    const ReadSnapshot* snapshot = AcquireSnapshot();
    if (!snapshot) return {};

    // Nothing to enumerate when the archive was opened without its name blob;
    // returning a run of empty strings would be worse than returning nothing.
    if (!snapshot->table.namesLoaded) return {};

    std::vector<std::string> files;
    files.reserve(snapshot->table.infos.size());
    for (const auto& info : snapshot->table.infos) {
        files.emplace_back(info.filename);
    }
    std::sort(files.begin(), files.end());
    return files;
}

std::vector<std::string> PakReader::ListFilesWithPrefix(const std::string& prefix) const
{
    const std::string normalizedPrefix = PakInternal::NormalizePathSeparators(prefix);
    std::vector<std::string> files = ListFiles();

    std::vector<std::string> matching;
    for (auto& file : files) {
        if (file.starts_with(normalizedPrefix)) {
            matching.push_back(std::move(file));
        }
    }
    return matching;
}

// ---------------------------------------------------------------------------
// Batch read wrapper
// ---------------------------------------------------------------------------

std::vector<std::pair<std::string, std::vector<uint8_t>>>
PakReader::ReadFiles(const std::vector<std::string>& filenames) const
{
    std::vector<std::pair<std::string, std::vector<uint8_t>>> results;
    results.resize(filenames.size());

    for (size_t i = 0; i < filenames.size(); ++i) {
        results[i].first = filenames[i];
        PakFileHandle handle = Find(filenames[i]);
        if (handle) {
            Load(handle, results[i].second);
        }
    }

    return results;
}
