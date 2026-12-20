#include "PakPlatform.h"

#include <cstdlib>
#include <cstring>
#include <iterator>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#ifndef _WIN32
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/uio.h>
#endif
#endif

#ifndef PAK_NO_MMAP

#ifndef _WIN32
#include <sys/mman.h>
#endif

#endif // PAK_NO_MMAP

namespace PakPlatform {

std::filesystem::path PathFromUtf8(std::string_view path)
{
    // u8path() is deprecated in C++20; constructing from a char8_t view is the
    // replacement and decodes the bytes as UTF-8 on every platform.
    return std::filesystem::path(std::u8string_view(
        reinterpret_cast<const char8_t*>(path.data()), path.size()));
}

std::string PathToUtf8(const std::filesystem::path& path)
{
    const auto bytes = path.u8string();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::string GenericPathToUtf8(const std::filesystem::path& path)
{
    const auto bytes = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

#ifndef PAK_NO_MMAP

#ifdef _WIN32

MappedFile MapFileReadOnly(const char* path)
{
    MappedFile mf{};

    if (!path) return mf;
    std::filesystem::path nativePath;
    try { nativePath = PathFromUtf8(path); }
    catch (const std::filesystem::filesystem_error&) { return mf; }
    HANDLE hFile = CreateFileW(nativePath.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
                               nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return mf;

    LARGE_INTEGER fileSize;
    if (!GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart == 0) {
        CloseHandle(hFile);
        return mf;
    }

    HANDLE hMapping = CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!hMapping) {
        CloseHandle(hFile);
        return mf;
    }

    void* mapped = MapViewOfFile(hMapping, FILE_MAP_READ, 0, 0, 0);
    if (!mapped) {
        CloseHandle(hMapping);
        CloseHandle(hFile);
        return mf;
    }

    mf.data = mapped;
    mf.size = static_cast<uint64_t>(fileSize.QuadPart);
    mf.fileHandle = hFile;
    mf.mappingHandle = hMapping;
    return mf;
}

void UnmapFile(MappedFile& mf)
{
    if (mf.data) {
        UnmapViewOfFile(static_cast<char*>(mf.data) - mf.headSkip);
        mf.data = nullptr;
    }
    if (mf.mappingHandle) {
        CloseHandle(mf.mappingHandle);
        mf.mappingHandle = nullptr;
    }
    if (mf.fileHandle) {
        CloseHandle(mf.fileHandle);
        mf.fileHandle = nullptr;
    }
    mf.size = 0;
    mf.headSkip = 0;
}

bool PrefetchMappedRange(const MappedFile& mf, uint64_t offset, uint64_t size)
{
    if (!mf.data || offset > mf.size || size > mf.size - offset) return false;
    if (size == 0) return true;

    WIN32_MEMORY_RANGE_ENTRY range{};
    range.VirtualAddress = static_cast<char*>(mf.data) + offset;
    range.NumberOfBytes = static_cast<SIZE_T>(size);
    return PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0) != FALSE;
}

bool GetMappedFileIdentity(const MappedFile& mf, PakSourceFileIdentity& out)
{
    out = {};
    HANDLE hFile = static_cast<HANDLE>(mf.fileHandle);
    if (!hFile || hFile == INVALID_HANDLE_VALUE) return false;

    FILE_ID_INFO idInfo{};
    FILE_BASIC_INFO basicInfo{};
    LARGE_INTEGER fileSize{};
    if (!GetFileInformationByHandleEx(hFile, FileIdInfo, &idInfo, static_cast<DWORD>(sizeof(idInfo))) ||
        !GetFileInformationByHandleEx(hFile, FileBasicInfo, &basicInfo, static_cast<DWORD>(sizeof(basicInfo))) ||
        !GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart < 0) {
        return false;
    }

    PakSourceFileIdentity identity;
    identity.volume = static_cast<uint64_t>(idInfo.VolumeSerialNumber);
    static_assert(sizeof(idInfo.FileId.Identifier) == sizeof(identity.fileId),
                  "FILE_ID_128 must fill PakSourceFileIdentity::fileId");
    std::memcpy(identity.fileId.data(), idInfo.FileId.Identifier, identity.fileId.size());
    identity.size = static_cast<uint64_t>(fileSize.QuadPart);
    identity.modified = static_cast<uint64_t>(basicInfo.LastWriteTime.QuadPart);
    identity.changed = static_cast<uint64_t>(basicInfo.ChangeTime.QuadPart);
    out = identity;
    return true;
}

#else // POSIX (Linux, macOS)

MappedFile MapFileReadOnly(const char* path)
{
    MappedFile mf{};

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return mf;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size == 0) {
        close(fd);
        return mf;
    }

    void* mapped = mmap(nullptr, static_cast<size_t>(st.st_size),
                         PROT_READ, MAP_PRIVATE, fd, 0);
    if (mapped == MAP_FAILED) {
        close(fd);
        return mf;
    }

    mf.data = mapped;
    mf.size = static_cast<uint64_t>(st.st_size);
    mf.fd = fd;
    return mf;
}

void UnmapFile(MappedFile& mf)
{
    if (mf.data) {
        munmap(static_cast<char*>(mf.data) - mf.headSkip, static_cast<size_t>(mf.size + mf.headSkip));
        mf.data = nullptr;
    }
    if (mf.fd >= 0) {
        close(mf.fd);
        mf.fd = -1;
    }
    mf.size = 0;
    mf.headSkip = 0;
}

bool PrefetchMappedRange(const MappedFile& mf, uint64_t offset, uint64_t size)
{
    if (!mf.data || offset > mf.size || size > mf.size - offset) return false;
    if (size == 0) return true;

    long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0) return true;

    // Page alignment is relative to the OS mapping, which starts headSkip
    // bytes before `data` when only a sub-range of the file is exposed.
    uint64_t page = static_cast<uint64_t>(pageSize);
    uint64_t mappedOffset = mf.headSkip + offset;
    uint64_t alignedOffset = mappedOffset & ~(page - 1);
    uint64_t adjust = mappedOffset - alignedOffset;
    uint64_t adjustedSize = size + adjust;

    const char* base = static_cast<const char*>(mf.data) - mf.headSkip;
    void* address = const_cast<char*>(base + alignedOffset);
    return madvise(address, static_cast<size_t>(adjustedSize), MADV_WILLNEED) == 0;
}

// Nanoseconds since the Unix epoch, computed signed so pre-epoch times
// round-trip through the uint64_t storage (two's complement).
static uint64_t TimespecToNanoseconds(const struct timespec& ts)
{
    const int64_t ns = static_cast<int64_t>(ts.tv_sec) * INT64_C(1000000000) +
                       static_cast<int64_t>(ts.tv_nsec);
    return static_cast<uint64_t>(ns);
}

bool GetMappedFileIdentity(const MappedFile& mf, PakSourceFileIdentity& out)
{
    out = {};
    if (mf.fd < 0) return false;

    struct stat st;
    if (fstat(mf.fd, &st) != 0 || st.st_size < 0) return false;

    PakSourceFileIdentity identity;
    identity.volume = static_cast<uint64_t>(st.st_dev);
    const uint64_t inode = static_cast<uint64_t>(st.st_ino);
    std::memcpy(identity.fileId.data(), &inode, sizeof(inode));
    identity.size = static_cast<uint64_t>(st.st_size);
#ifdef __APPLE__
    identity.modified = TimespecToNanoseconds(st.st_mtimespec);
    identity.changed = TimespecToNanoseconds(st.st_ctimespec);
#else
    identity.modified = TimespecToNanoseconds(st.st_mtim);
    identity.changed = TimespecToNanoseconds(st.st_ctim);
#endif
    out = identity;
    return true;
}

#endif // _WIN32

#ifdef _WIN32
static uint64_t PageSize()
{
    SYSTEM_INFO info{};
    GetSystemInfo(&info);
    return info.dwPageSize ? info.dwPageSize : 4096;
}
#else
static uint64_t PageSize()
{
    long pageSize = sysconf(_SC_PAGESIZE);
    return pageSize > 0 ? static_cast<uint64_t>(pageSize) : 4096;
}
#endif

void ReleaseMappedRange(const MappedFile& mf, uint64_t offset, uint64_t size)
{
    if (!mf.data || offset > mf.size || size > mf.size - offset) return;

    // Only whole pages inside the range, so neighbouring data stays resident.
    // Pages are counted from the OS mapping, which starts headSkip bytes
    // before `data` when only a sub-range of the file is exposed.
    static const uint64_t page = PageSize();
    const uint64_t mappedOffset = mf.headSkip + offset;
    const uint64_t begin = (mappedOffset + page - 1) & ~(page - 1);
    const uint64_t end = (mappedOffset + size) & ~(page - 1);
    if (end <= begin) return;

    char* address = static_cast<char*>(mf.data) - mf.headSkip + begin;
    const size_t length = static_cast<size_t>(end - begin);
#ifdef _WIN32
    // VirtualUnlock on pages that were never locked removes them from the
    // working set; it then reports ERROR_NOT_LOCKED, which is expected here.
    VirtualUnlock(address, length);
#else
    // A clean page of a read-only file mapping is simply re-read on next use.
    madvise(address, length, MADV_DONTNEED);
#endif
}

#else // PAK_NO_MMAP

MappedFile MapFileReadOnly(const char*) { return {}; }
void ReleaseMappedRange(const MappedFile&, uint64_t, uint64_t) {}
void UnmapFile(MappedFile& mf) { mf = {}; }
bool PrefetchMappedRange(const MappedFile&, uint64_t, uint64_t) { return false; }
bool GetMappedFileIdentity(const MappedFile&, PakSourceFileIdentity& out) { out = {}; return false; }

#endif // PAK_NO_MMAP

bool PrefetchMappedRanges(const MappedFile& mf, const PrefetchRange* ranges, size_t count)
{
    if (!mf.data || !ranges || count == 0) return true;

#ifdef _WIN32
    // One syscall for the whole set. Hinting range-by-range costs a syscall
    // each, which is enough to dominate a scatter read whose pages are
    // already resident.
    std::vector<WIN32_MEMORY_RANGE_ENTRY> entries;
    entries.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        if (ranges[i].size == 0) continue;
        if (ranges[i].offset > mf.size || ranges[i].size > mf.size - ranges[i].offset) {
            return false;
        }
        WIN32_MEMORY_RANGE_ENTRY entry{};
        entry.VirtualAddress = static_cast<char*>(mf.data) + ranges[i].offset;
        entry.NumberOfBytes = static_cast<SIZE_T>(ranges[i].size);
        entries.push_back(entry);
    }
    if (entries.empty()) return true;

    return PrefetchVirtualMemory(GetCurrentProcess(),
                                 static_cast<ULONG_PTR>(entries.size()),
                                 entries.data(), 0) != FALSE;
#else
    // madvise takes one range at a time, but it is a cheap call and callers
    // coalesce before getting here, so the loop stays short.
    bool ok = true;
    for (size_t i = 0; i < count; ++i) {
        if (!PrefetchMappedRange(mf, ranges[i].offset, ranges[i].size)) ok = false;
    }
    return ok;
#endif
}

bool PrefetchFileRange(const char* path, uint64_t offset, uint64_t size)
{
    if (!path || size == 0) return true;

#if defined(__EMSCRIPTEN__) || defined(_WIN32)
    (void)offset;
    return true;
#elif defined(__APPLE__)
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    radvisory advice{};
    advice.ra_offset = static_cast<off_t>(offset);
    advice.ra_count = static_cast<int>(size > static_cast<uint64_t>(INT32_MAX) ? INT32_MAX : size);
    int result = fcntl(fd, F_RDADVISE, &advice);
    close(fd);
    return result == 0;
#elif defined(__ANDROID__)
#if defined(__ANDROID_API__) && __ANDROID_API__ >= 21
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    int result = posix_fadvise(fd, static_cast<off_t>(offset),
                               static_cast<off_t>(size), POSIX_FADV_WILLNEED);
    close(fd);
    return result == 0;
#else
    (void)offset;
    return true;
#endif
#elif defined(__linux__)
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;

    int result = posix_fadvise(fd, static_cast<off_t>(offset),
                               static_cast<off_t>(size), POSIX_FADV_WILLNEED);
    close(fd);
    return result == 0;
#else
    (void)offset;
    return true;
#endif
}

std::string GetDefaultCacheDirectory()
{
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
    return {};
#elif defined(_WIN32)
    wchar_t buffer[32768];
    DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, static_cast<DWORD>(std::size(buffer)));
    if (length == 0 || length >= std::size(buffer)) return {};
    return PathToUtf8(std::filesystem::path(std::wstring(buffer, length)) / L"Pakker" / L"Cache");
#elif defined(__APPLE__)
    const char* home = std::getenv("HOME");
    if (!home || !*home) return {};
    return std::string(home) + "/Library/Caches/Pakker";
#else
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    if (xdg && *xdg) return std::string(xdg) + "/Pakker";

    const char* home = std::getenv("HOME");
    if (!home || !*home) return {};
    return std::string(home) + "/.cache/Pakker";
#endif
}

} // namespace PakPlatform
