#pragma once

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "MonsterImage.h"

namespace BattleTablePreflight {

struct Header {
    char magic[4];
    uint32_t version;
    uint32_t tableCount;
    uint32_t referenceCount;
    uint32_t limitCount;
    uint32_t formationCount;
};
struct Table {
    uint32_t originalRva;
    uint32_t prefixBytes;
    uint32_t capacityBytes;
};
struct Instruction {
    uint32_t rva;
    uint32_t tableOrLimit;
    uint8_t expected[6];
    uint8_t padding[2];
};
struct Limit {
    uint32_t rva;
    uint32_t newLimit;
    uint8_t expected[6];
    uint8_t branch[6];
    uint8_t branchBytes;
    uint8_t padding[3];
};
struct Formation {
    int32_t words[23];
};
static_assert(sizeof(Header) == 24);
static_assert(sizeof(Formation) == 0x5c);
static_assert(sizeof(Table) == 12);
static_assert(sizeof(Instruction) == 16);
static_assert(sizeof(Limit) == 24);

inline bool Readable(const uint8_t* start, size_t length) {
    const auto end = reinterpret_cast<uintptr_t>(start) + length;
    auto cursor = reinterpret_cast<uintptr_t>(start);
    while (cursor < end) {
        MEMORY_BASIC_INFORMATION memory{};
        if (!VirtualQuery(reinterpret_cast<const void*>(cursor), &memory, sizeof(memory))
                || memory.State != MEM_COMMIT || (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
            return false;
        }
        cursor = reinterpret_cast<uintptr_t>(memory.BaseAddress) + memory.RegionSize;
    }
    return true;
}

constexpr uint32_t kMonsterTables[4] = {0x00e59d00, 0x00e5c950, 0x00e5f5a0, 0x00e621f0};  // JP EN SC TC
constexpr uint32_t kMonsterNames = 0x00e64e40;
constexpr int kFormationMemberWords[3] = {5, 7, 9};

// Checks runtime bytes and scratch table placement. Game memory is read-only throughout.
// With `monsterFile`, also loads the appended monster image, applies its
// relocations, verifies every record, and copies the rows above the vanilla
// prefixes of the scratch monster tables. `notes` receives one line per monster.
inline const char* Run(const std::vector<uint8_t>& plan, const uint8_t* image, uint32_t imageSize,
                       const std::vector<uint8_t>* monsterFile = nullptr,
                       std::vector<std::string>* notes = nullptr) {
    Header header{};
    if (plan.size() < sizeof(header)) return "truncated header";
    memcpy(&header, plan.data(), sizeof(header));
    if (memcmp(header.magic, "DBPF", 4) || header.version != 2
            || !header.tableCount || header.tableCount > 64
            || !header.referenceCount || header.referenceCount > 4096
            || !header.limitCount || header.limitCount > 4096 || header.formationCount > 1024) {
        return "unsupported preflight header";
    }

    std::vector<Table> tables(header.tableCount);
    std::vector<Instruction> refs(header.referenceCount);
    std::vector<Limit> limits(header.limitCount);
    std::vector<Formation> formations(header.formationCount);
    const size_t formationBytes = formations.size() * sizeof(Formation);
    const size_t tableBytes = tables.size() * sizeof(Table);
    const size_t refBytes = refs.size() * sizeof(Instruction);
    const size_t limitBytes = limits.size() * sizeof(Limit);
    if (plan.size() != sizeof(header) + tableBytes + refBytes + limitBytes + formationBytes) {
        return "invalid preflight size";
    }
    memcpy(tables.data(), plan.data() + sizeof(header), tableBytes);
    memcpy(refs.data(), plan.data() + sizeof(header) + tableBytes, refBytes);
    memcpy(limits.data(), plan.data() + sizeof(header) + tableBytes + refBytes, limitBytes);
    if (formationBytes) {
        memcpy(formations.data(), plan.data() + sizeof(header) + tableBytes + refBytes + limitBytes, formationBytes);
    }

    const auto imageRange = [&](uint32_t rva, uint32_t count) {
        return rva <= imageSize && count <= imageSize - rva && Readable(image + rva, count);
    };
    std::vector<size_t> offsets;
    size_t capacity = 0;
    for (const auto& table : tables) {
        if (!table.prefixBytes || !imageRange(table.originalRva, table.prefixBytes)
                || table.capacityBytes < table.prefixBytes || table.capacityBytes > 16 * 1024 * 1024) {
            return "invalid source table range";
        }
        capacity = (capacity + 15) & ~static_cast<size_t>(15);
        offsets.push_back(capacity);
        capacity += table.capacityBytes;
        if (capacity > 16 * 1024 * 1024) return "scratch tables exceed size limit";
    }
    size_t formationTable = tables.size();
    if (!formations.empty()) {
        for (size_t index = 0; index < tables.size(); ++index) {
            if (tables[index].originalRva != 0x008d7560) continue;
            if (formationTable != tables.size()) return "duplicate formation table";
            formationTable = index;
        }
        if (formationTable == tables.size()) return "missing formation table";
        const auto& table = tables[formationTable];
        if (table.prefixBytes % sizeof(Formation) || table.capacityBytes % sizeof(Formation)) {
            return "invalid formation table size";
        }
        std::vector<bool> used((table.capacityBytes - table.prefixBytes) / sizeof(Formation));
        for (const auto& formation : formations) {
            const int32_t id = formation.words[0];
            if (id < 0 || static_cast<size_t>(id) >= table.capacityBytes / sizeof(Formation)
                    || static_cast<size_t>(id) < table.prefixBytes / sizeof(Formation)) {
                return "formation row outside appended region";
            }
            const size_t slot = static_cast<size_t>(id) - table.prefixBytes / sizeof(Formation);
            if (used[slot]) return "duplicate appended formation ID";
            used[slot] = true;
        }
    }
    MonsterImage::Parsed monsters;
    size_t monsterTables[5] = {};
    if (monsterFile) {
        if (const char* error = MonsterImage::Parse(*monsterFile, monsters)) return error;
        for (int which = 0; which < 5; ++which) {
            const uint32_t rva = which < 4 ? kMonsterTables[which] : kMonsterNames;
            const uint32_t stride = which < 4 ? MonsterImage::kRowSize : 8;
            size_t found = tables.size();
            for (size_t index = 0; index < tables.size(); ++index) {
                if (tables[index].originalRva == rva) found = index;
            }
            if (found == tables.size()) return "missing monster table";
            const auto& table = tables[found];
            const uint64_t end = uint64_t(monsters.header.firstId) + monsters.header.count;
            if (table.prefixBytes % stride || monsters.header.firstId != table.prefixBytes / stride
                    || end * stride > table.capacityBytes) {
                return "monster rows outside appended region";
            }
            monsterTables[which] = found;
        }
        const uint32_t end = monsters.header.firstId + monsters.header.count;
        for (const auto& formation : formations) {
            for (int word : kFormationMemberWords) {
                const int32_t id = formation.words[word];
                if (id >= int32_t(end)) {
                    return "formation member has no appended monster record";
                }
            }
        }
    }
    MonsterImage::Loaded loadedMonsters;
    if (monsterFile) {
        if (const char* error = MonsterImage::Load(monsters, loadedMonsters)) return error;
        for (size_t index = 0; index < monsters.rows.size(); ++index) {
            MonsterImage::MonsterSummary summary{};
            if (const char* error = MonsterImage::Verify(monsters, loadedMonsters, index, summary)) return error;
            if (notes) {
                char line[192];
                snprintf(line, sizeof(line), "monster %u %s (%s): %u stat variants",
                         unsigned(monsters.header.firstId + index), summary.internalName,
                         summary.englishName, summary.variants);
                notes->emplace_back(line);
            }
        }
    }

    for (const auto& ref : refs) {
        if (ref.tableOrLimit >= tables.size() || ref.expected[0] != 0x8d
                || (ref.expected[1] & 0xc7) != 0x05
                || !imageRange(ref.rva, sizeof(ref.expected))
                || memcmp(image + ref.rva, ref.expected, sizeof(ref.expected))) {
            return "live table reference bytes differ";
        }
        int32_t displacement = 0;
        memcpy(&displacement, ref.expected + 2, sizeof(displacement));
        if (static_cast<int64_t>(ref.rva) + static_cast<int64_t>(sizeof(ref.expected)) + displacement
                != tables[ref.tableOrLimit].originalRva) {
            return "captured table reference points elsewhere";
        }
    }
    for (const auto& limit : limits) {
        uint32_t oldLimit = 0;
        memcpy(&oldLimit, limit.expected + 2, sizeof(oldLimit));
        if (limit.expected[0] != 0x81 || (limit.expected[1] & 0xf8) != 0xf8
                || limit.newLimit <= oldLimit
                || (limit.branchBytes != 2 && limit.branchBytes != 6)
                || !imageRange(limit.rva, sizeof(limit.expected) + limit.branchBytes)
                || memcmp(image + limit.rva, limit.expected, sizeof(limit.expected))
                || memcmp(image + limit.rva + sizeof(limit.expected), limit.branch, limit.branchBytes)) {
            return "live bounds instruction differs";
        }
    }

    const auto imageAddress = reinterpret_cast<uintptr_t>(image);
    uint8_t* scratch = nullptr;
    for (uintptr_t delta = 0x02000000; delta < 0x60000000 && !scratch; delta += 0x01000000) {
        scratch = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(imageAddress + delta),
            capacity, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (!scratch) return "no reachable scratch allocation";

    for (size_t index = 0; index < tables.size(); ++index) {
        const auto& table = tables[index];
        memcpy(scratch + offsets[index], image + table.originalRva, table.prefixBytes);
        if (memcmp(scratch + offsets[index], image + table.originalRva, table.prefixBytes)) {
            VirtualFree(scratch, 0, MEM_RELEASE);
            return "vanilla table prefix copy differs";
        }
    }
    for (const auto& formation : formations) {
        auto* slot = scratch + offsets[formationTable] + static_cast<size_t>(formation.words[0]) * sizeof(Formation);
        memcpy(slot, &formation, sizeof(formation));
        if (memcmp(slot, &formation, sizeof(formation))) {
            VirtualFree(scratch, 0, MEM_RELEASE);
            return "appended formation copy differs";
        }
    }
    for (size_t index = 0; monsterFile && index < monsters.rows.size(); ++index) {
        const size_t id = monsters.header.firstId + index;
        for (int which = 0; which < 5; ++which) {
            const size_t stride = which < 4 ? MonsterImage::kRowSize : 8;
            const uint32_t source = which < 4 ? monsters.rows[index].localized[which] : monsters.rows[index].nameSlot;
            auto* slot = scratch + offsets[monsterTables[which]] + id * stride;
            memcpy(slot, loadedMonsters.base + source, stride);
            if (memcmp(slot, loadedMonsters.base + source, stride)) {
                VirtualFree(scratch, 0, MEM_RELEASE);
                return "appended monster copy differs";
            }
        }
    }
    for (const auto& ref : refs) {
        const auto target = reinterpret_cast<int64_t>(scratch + offsets[ref.tableOrLimit]);
        const auto next = reinterpret_cast<int64_t>(image + ref.rva + sizeof(ref.expected));
        const int64_t displacement = target - next;
        if (displacement < std::numeric_limits<int32_t>::min()
                || displacement > std::numeric_limits<int32_t>::max()) {
            VirtualFree(scratch, 0, MEM_RELEASE);
            return "scratch table is outside RIP-relative reach";
        }
    }
    if (!VirtualFree(scratch, 0, MEM_RELEASE)) return "unable to free scratch tables";
    return nullptr;
}

}  // namespace BattleTablePreflight
