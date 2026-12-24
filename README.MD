# Pakker

Pakker is a C++20 asset archive library for game engines. It provides
memory-mapped I/O, zero-copy views, LZ4 and Zstd compression, hash-based
lookups, layered archives, integrity checks, and concurrent runtime reads.

## Simple usage

```cpp
#include "Pak.h"

// Build assets.pak from a directory.
Pakker builder;
PakOptions options;
builder.CreatePakFromFolder("assets.pak", "assets", options);

// Open it and load one asset.
PakReader reader;
reader.Open("assets.pak");

std::vector<uint8_t> data;
reader.Load(reader.Find("textures/diffuse.dds"), data);
```

See the [usage guide](USAGE.md) for compression, streaming reads, layered
archives, caching, integrity verification, CMake integration, installation,
and the complete API.

## Highlights

- Memory-mapped reads and zero-copy views for eligible assets
- O(1) path and precomputed-hash lookup
- LZ4 and Zstd compression, including independently decodable chunks
- Layered base, patch, DLC, and language archives
- Archives read in place from inside a larger file, such as an APK asset
- Parallel archive creation and thread-safe runtime reads
- Batched prefetch-aware reads and bounded decoded caches
- Multithreaded decoding of large chunked reads
- No external runtime dependencies; codecs are vendored

## Current large-game benchmark

Current local Windows x64 Release results for 50,000 entries and eight mount
requests:

```powershell
.\build\Release\PakkerScaleBenchmark.exe 50000 8
```

| Measurement | Result |
|-------------|-------:|
| Archive creation | 162.380 ms |
| Archive size | 7.63221 MiB |
| Open with names | 3.5785 ms |
| Resident metadata with names | 6.78125 MiB (142 bytes/entry) |
| Random path lookup | 319.596 ns/lookup |
| Missing path lookup | 114.780 ns/lookup |
| Precomputed-hash lookup with names | 33.358 ns/lookup |
| Verify all 50,000 entries | 1.8200 ms |
| Enumerate and sort all names | 6.5806 ms |
| Open without names | 2.9929 ms |
| Resident metadata without names | 4.07422 MiB (85 bytes/entry) |
| Precomputed-hash lookup without names | 15.066 ns/lookup |
| Eight duplicate mount requests | 4.4600 ms total (0.5575 ms/request) |
| Resident duplicate-mount state | 6.09375 MiB |
| Duplicate-mount result | 1 unique layer, reference count 8 |

The mount measurement uses `PakOpenOptions::loadNames = false`. Results are a
point-in-time local baseline and vary with hardware, compiler, storage state,
and background load.

## Documentation

- [Usage guide](USAGE.md) - integration, configuration, examples, and API
- [Contributor handbook](HANDBOOK.md) - architecture, invariants, and testing
- [Example application](example/main.cpp) - complete executable example

## Requirements

- C++20 compiler
- CMake 3.10 or newer

## License

Pakker is available under the [MIT License](LICENSE.txt).
