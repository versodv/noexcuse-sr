#pragma once
#include <cstdint>
#include <cstddef>

namespace fsr4opt {

static constexpr uint32_t CACHE_MAGIC   = 0x33523446u; // "F4R3"
static constexpr uint32_t CACHE_VERSION = 2u;

static constexpr uint32_t FLAG_NEEDS_AMD_EXT_UAV = 1u << 0;
static constexpr uint32_t FLAG_BUCKET_1080P      = 1u << 1;
static constexpr uint32_t FLAG_MODEL_A           = 1u << 2;
static constexpr uint32_t FLAG_TURBO_ODD_VARIANT = 1u << 3;
static constexpr uint32_t FLAG_TURBO_SKIP_ODD    = 1u << 4;
static constexpr uint32_t FLAG_TURBO_HALF_X      = 1u << 5;
static constexpr uint32_t FLAG_TURBO_HALF_Y      = 1u << 6;
static constexpr uint32_t FLAG_LITE_VARIANT      = 1u << 7;

#pragma pack(push, 1)
struct CacheFileHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t entryCount;
    uint32_t reserved;
};

struct CacheEntryHeader {
    uint64_t stockHash;
    uint32_t stockSize;
    uint32_t optSize;
    uint32_t optOffset;
    uint32_t flags;
    char     name[64];
};
#pragma pack(pop)

static inline uint64_t fnv1a64(const void* data, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    const uint8_t* b = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        h ^= b[i];
        h *= 1099511628211ULL;
    }
    return h;
}

} // namespace fsr4opt
