#pragma once

// Loader for the appended monster image written by link_dusk_imports.py
// (--monster-image). Layout, all little endian:
//   Header (24 bytes), Row[count] (20 bytes each), uint32 relocation[count],
//   blob[blobSize].
// Each relocation names a blob offset holding a blob-relative quadword.
// Loading adds the blob's address to it. Rows give the blob offsets of the
// four localized 0x38-byte monster rows (JP, EN, SC, TC) and the 8-byte
// internal-name pointer.

#include <windows.h>

#include <cstdint>
#include <cstring>
#include <vector>

namespace MonsterImage {

struct Header {
    char magic[4];
    uint32_t version;
    uint32_t count;
    uint32_t firstId;
    uint32_t relocationCount;
    uint32_t blobSize;
};
struct Row {
    uint32_t localized[4];
    uint32_t nameSlot;
};
static_assert(sizeof(Header) == 24);
static_assert(sizeof(Row) == 20);

constexpr uint32_t kRowSize = 0x38;
constexpr uint32_t kVariantSize = 0x80;
constexpr uint32_t kMaxVariants = 16;
constexpr uint32_t kMoveBankBytes = 14 * 4;
constexpr uint32_t kStrengthBytes = 8 * 4;
constexpr uint32_t kDropBytes = 24 * 4;
constexpr uint32_t kMaxBlob = 4 * 1024 * 1024;

struct Parsed {
    Header header{};
    std::vector<Row> rows;
    std::vector<uint32_t> relocations;
    const uint8_t* blob = nullptr;
};

inline uint64_t ReadQ(const uint8_t* p) { uint64_t v; memcpy(&v, p, 8); return v; }
inline int32_t ReadI(const uint8_t* p) { int32_t v; memcpy(&v, p, 4); return v; }

inline bool Relocated(const Parsed& image, uint32_t offset) {
    size_t lo = 0, hi = image.relocations.size();
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (image.relocations[mid] < offset) lo = mid + 1; else hi = mid;
    }
    return lo < image.relocations.size() && image.relocations[lo] == offset;
}

constexpr uint32_t kSkillRowSize = 0x70;

// Structural checks on the file. Nothing is allocated. `skills` selects the
// DSKL layout: four 0x70-byte rows with name, label, description and script
// pointers, and no internal-name slot (the fifth row word is 0xFFFFFFFF).
inline const char* Parse(const std::vector<uint8_t>& data, Parsed& out, bool skills = false) {
    if (data.size() < sizeof(Header)) return "truncated monster image header";
    memcpy(&out.header, data.data(), sizeof(Header));
    const Header& h = out.header;
    if (memcmp(h.magic, skills ? "DSKL" : "DMON", 4) || h.version != 1 || !h.count || h.count > 256
            || h.relocationCount > 65536 || !h.blobSize || h.blobSize > kMaxBlob || h.blobSize % 8) {
        return "unsupported monster image header";
    }
    const size_t rowBytes = size_t(h.count) * sizeof(Row);
    const size_t relocationBytes = size_t(h.relocationCount) * 4;
    if (data.size() != sizeof(Header) + rowBytes + relocationBytes + h.blobSize) {
        return "invalid monster image size";
    }
    out.rows.resize(h.count);
    memcpy(out.rows.data(), data.data() + sizeof(Header), rowBytes);
    out.relocations.resize(h.relocationCount);
    if (relocationBytes) {
        memcpy(out.relocations.data(), data.data() + sizeof(Header) + rowBytes, relocationBytes);
    }
    out.blob = data.data() + sizeof(Header) + rowBytes + relocationBytes;

    for (size_t i = 0; i < out.relocations.size(); ++i) {
        const uint32_t at = out.relocations[i];
        if (at % 8 || at > h.blobSize - 8 || (i && at <= out.relocations[i - 1])) {
            return "invalid monster relocation offset";
        }
        if (ReadQ(out.blob + at) >= h.blobSize) return "monster relocation target outside image";
    }
    if (skills) {
        for (const Row& row : out.rows) {
            if (row.nameSlot != 0xFFFFFFFFu) return "skill row table is malformed";
            for (uint32_t offset : row.localized) {
                if (offset % 8 || offset > h.blobSize - kSkillRowSize) return "skill row outside image";
                for (uint32_t field : {0u, 0x08u, 0x60u}) {
                    if (!Relocated(out, offset + field)) return "skill row pointer is not relocated";
                }
                if (ReadQ(out.blob + offset + 0x68) && !Relocated(out, offset + 0x68)) {
                    return "skill script pointer is not relocated";
                }
            }
        }
        return nullptr;
    }
    for (const Row& row : out.rows) {
        for (uint32_t offset : row.localized) {
            if (offset % 8 || offset > h.blobSize - kRowSize) return "monster row outside image";
            // Name, drops, and stats are required. The script pointer may be null.
            for (uint32_t field : {0u, 0x28u, 0x30u}) {
                if (!Relocated(out, offset + field)) return "monster row pointer is not relocated";
            }
            if (ReadQ(out.blob + offset + 0x20) && !Relocated(out, offset + 0x20)) {
                return "monster script pointer is not relocated";
            }
        }
        if (row.nameSlot % 8 || row.nameSlot > h.blobSize - 8 || !Relocated(out, row.nameSlot)) {
            return "monster internal name slot is invalid";
        }
    }
    return nullptr;
}

// Owns the loaded blob. The destructor releases it.
struct Loaded {
    uint8_t* base = nullptr;
    uint32_t size = 0;
    Loaded() = default;
    Loaded(const Loaded&) = delete;
    Loaded& operator=(const Loaded&) = delete;
    ~Loaded() { if (base) VirtualFree(base, 0, MEM_RELEASE); }

    bool Contains(uint64_t pointer, uint64_t length) const {
        const auto start = reinterpret_cast<uint64_t>(base);
        return pointer >= start && length <= size && pointer - start <= size - length;
    }
    const char* Text(uint64_t pointer) const {
        if (!Contains(pointer, 1)) return nullptr;
        const auto* text = reinterpret_cast<const char*>(pointer);
        const size_t room = reinterpret_cast<uint64_t>(base) + size - pointer;
        return memchr(text, 0, room) ? text : nullptr;
    }
};

inline const char* Load(const Parsed& image, Loaded& out) {
    out.base = static_cast<uint8_t*>(VirtualAlloc(nullptr, image.header.blobSize,
                                                  MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!out.base) return "unable to allocate monster image";
    out.size = image.header.blobSize;
    memcpy(out.base, image.blob, out.size);
    const auto base = reinterpret_cast<uint64_t>(out.base);
    for (uint32_t at : image.relocations) {
        const uint64_t value = ReadQ(out.base + at) + base;
        memcpy(out.base + at, &value, 8);
    }
    return nullptr;
}

struct MonsterSummary {
    const char* internalName;
    const char* englishName;
    uint32_t variants;
};

// Walks every relocated pointer of one loaded skill.
inline const char* VerifySkill(const Parsed& image, const Loaded& loaded, size_t index, const char*& name) {
    const Row& row = image.rows[index];
    const uint8_t* first = loaded.base + row.localized[0];
    for (int language = 0; language < 4; ++language) {
        const uint8_t* record = loaded.base + row.localized[language];
        for (uint32_t field : {0x00u, 0x08u, 0x60u}) {
            if (!loaded.Text(ReadQ(record + field))) return "skill string pointer is invalid";
        }
        const uint64_t script = ReadQ(record + 0x68);
        if (script && !loaded.Text(script)) return "skill script is not a string";
        if (memcmp(record + 0x10, first + 0x10, 20 * 4)) return "localized skill words differ";
    }
    name = reinterpret_cast<const char*>(ReadQ(loaded.base + row.localized[1]));
    return nullptr;
}

// Walks every relocated pointer of one loaded monster.
inline const char* Verify(const Parsed& image, const Loaded& loaded, size_t index, MonsterSummary& out) {
    const Row& row = image.rows[index];
    const uint8_t* first = loaded.base + row.localized[0];
    const char* internalName = loaded.Text(ReadQ(loaded.base + row.nameSlot));
    if (!internalName) return "monster internal name is not a string";
    for (int language = 0; language < 4; ++language) {
        const uint8_t* record = loaded.base + row.localized[language];
        if (!loaded.Text(ReadQ(record))) return "monster display name is not a string";
        if (memcmp(record + 8, first + 8, 24)) return "localized monster headers differ";
        for (uint32_t field : {0x20u, 0x28u, 0x30u}) {
            if (ReadQ(record + field) != ReadQ(first + field)) return "localized monster pointers differ";
        }
    }
    const uint64_t script = ReadQ(first + 0x20);
    if (script && !loaded.Text(script)) return "monster script is not a string";
    if (!loaded.Contains(ReadQ(first + 0x28), kDropBytes)) return "monster drops outside image";
    const uint64_t stats = ReadQ(first + 0x30);
    uint32_t variants = 0;
    for (;; ++variants) {
        if (variants > kMaxVariants) return "monster stat variants are unterminated";
        const uint64_t variant = stats + uint64_t(variants) * kVariantSize;
        if (!loaded.Contains(variant, kVariantSize)) return "monster stat variant outside image";
        const auto* words = reinterpret_cast<const uint8_t*>(variant);
        if (ReadI(words) == -1) break;
        const uint64_t ai = ReadQ(words + 0x60), moves = ReadQ(words + 0x68);
        const uint64_t strength = ReadQ(words + 0x70), phases = ReadQ(words + 0x78);
        if (!loaded.Contains(moves, kMoveBankBytes) || !loaded.Contains(strength, kStrengthBytes)
                || (ai && !loaded.Contains(ai, 0x38)) || (phases && !loaded.Contains(phases, 4))) {
            return "monster variant pointer outside image";
        }
        if (ai) {
            // Both AI contexts point at a rule list ending with type -1.
            for (int context = 0; context < 2; ++context) {
                uint64_t rule = ReadQ(reinterpret_cast<const uint8_t*>(ai) + context * 8);
                for (int count = 0;; ++count, rule += 0x20) {
                    if (count > 64 || !loaded.Contains(rule, 0x20)) return "monster AI rules are unterminated";
                    if (ReadI(reinterpret_cast<const uint8_t*>(rule)) == -1) break;
                }
            }
        }
    }
    if (!variants) return "monster has no stat variants";
    out = {internalName, reinterpret_cast<const char*>(ReadQ(loaded.base + row.localized[1])), variants};
    return nullptr;
}

}  // namespace MonsterImage
