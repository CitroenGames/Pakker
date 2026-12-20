#ifndef PAK_PLATFORM_H
#define PAK_PLATFORM_H

#include <array>
#include <cstdint>
#include <cstddef>
#include <string>
#include <string_view>
#include <filesystem>

// Identity of an open file, read live from its handle on every call (never
// cached). The values come straight from the operating system:
//
//   POSIX:   volume = st_dev, fileId = st_ino, size = st_size,
//            modified = st_mtim, changed = st_ctim.
//   Windows: volume = FILE_ID_INFO::VolumeSerialNumber,
//            fileId = FILE_ID_INFO::FileId, size = GetFileSizeEx,
//            modified = FILE_BASIC_INFO::LastWriteTime,
//            changed = FILE_BASIC_INFO::ChangeTime.
//
// POSIX times are nanoseconds since the Unix epoch, computed as
// sec * 1000000000 + nsec in a signed 64-bit integer and stored as uint64_t
// (two's complement, so pre-epoch times round-trip through a cast back to
// int64_t). Windows times are the raw FILETIME tick counts (100 ns units since
// 1601-01-01), not converted.
//
// FILE_ID_INFO needs Windows 8 or later and a filesystem that supports it
// (NTFS, ReFS). FAT, exFAT and network shares may refuse the query or report
// unstable IDs, so reading an identity can fail on them.
//
// `changed` moves on metadata-only events too (for example the link count
// dropping when the path is renamed over, or an attribute change). To ask
// "same file, same length and same write time", compare volume, fileId, size
// and modified, not operator==, which also compares `changed`.
//
// An identity names a file, not its content: a writer that changes the file in
// place keeps volume and fileId. Verify content separately.
struct PakSourceFileIdentity {
    uint64_t volume = 0;               // POSIX st_dev; Windows FILE_ID_INFO::VolumeSerialNumber
    std::array<uint8_t, 16> fileId{};  // POSIX st_ino in the first 8 bytes (native byte order), rest zero; Windows FILE_ID_INFO::FileId
    uint64_t size = 0;                 // size of the whole file now (the container for a region open; never the region)
    uint64_t modified = 0;             // POSIX st_mtim as ns since the Unix epoch; Windows FILE_BASIC_INFO::LastWriteTime (raw 100-ns FILETIME ticks)
    uint64_t changed = 0;              // POSIX st_ctim as ns; Windows FILE_BASIC_INFO::ChangeTime (raw FILETIME ticks)
    bool operator==(const PakSourceFileIdentity&) const = default; // includes `changed`
};

namespace PakPlatform {

// Filesystem strings crossing the public API are UTF-8 on every platform.
// Keep conversion explicit so Windows never interprets them using the ANSI
// code page. Native filesystem::path values remain native internally.
std::filesystem::path PathFromUtf8(std::string_view path);
std::string PathToUtf8(const std::filesystem::path& path);
std::string GenericPathToUtf8(const std::filesystem::path& path);

struct MappedFile {
    void* data = nullptr;
    uint64_t size = 0;
    // Bytes between the start of the OS mapping and `data` when the caller exposes a sub-range of a larger
    // mapped file (a pak stored inside a container such as an APK). UnmapFile releases the whole mapping.
    uint64_t headSkip = 0;
#ifndef PAK_NO_MMAP
#ifdef _WIN32
    void* fileHandle = nullptr;
    void* mappingHandle = nullptr;
#else
    int fd = -1;
#endif
#endif
};

// Map entire file read-only into memory. Returns {nullptr, 0} on failure.
MappedFile MapFileReadOnly(const char* path);

// Unmap a previously mapped file and reset the struct.
void UnmapFile(MappedFile& mf);

// Reads the live identity of the file a mapping keeps open (MappedFile::fd on
// POSIX, MappedFile::fileHandle on Windows). Returns false, with `out` reset
// to {}, when the mapping holds no valid handle, when the OS query fails, or
// in a PAK_NO_MMAP build.
bool GetMappedFileIdentity(const MappedFile& mf, PakSourceFileIdentity& out);

// Best-effort hint that a mapped byte range will be read soon.
// Returns false only when the range is invalid or the platform call fails.
bool PrefetchMappedRange(const MappedFile& mf, uint64_t offset, uint64_t size);

struct PrefetchRange {
    uint64_t offset = 0;
    uint64_t size = 0;
};

// Best-effort hint covering several mapped ranges at once.
//
// Prefer this over calling PrefetchMappedRange in a loop. On Windows the
// underlying PrefetchVirtualMemory takes the whole set in one call, so hinting
// N ranges individually costs N syscalls -- enough to make a scatter read
// slower than not hinting at all when the pages are already resident.
bool PrefetchMappedRanges(const MappedFile& mf, const PrefetchRange* ranges, size_t count);

// Best-effort hint that a mapped byte range will not be read again soon: the
// whole pages inside it are dropped from the process working set. The mapping
// stays valid; a later access just faults the page back in from the file
// cache. Used for metadata that Open() parses once and never revisits.
void ReleaseMappedRange(const MappedFile& mf, uint64_t offset, uint64_t size);

// Best-effort hint that a file byte range will be read soon when mmap is not
// available. Returns true when unsupported so callers can keep this advisory.
bool PrefetchFileRange(const char* path, uint64_t offset, uint64_t size);

// Returns an OS cache directory suitable for Pakker's persistent decoded cache.
// Platforms without a reliable plain-C++ app cache directory return an empty
// string; callers can still provide an explicit directory.
std::string GetDefaultCacheDirectory();

} // namespace PakPlatform

#endif // PAK_PLATFORM_H
