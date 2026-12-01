#pragma once

// Additive battle-table activation (plan format DBTA v1, written by
// tools/build_dusk_activation_plan.py from a full decrypted-.text scan).
//
// Run() verifies every planned instruction and bound against the live
// image, builds extended copies of the eleven battle tables in scratch
// memory within RIP-relative reach (vanilla prefixes copied byte for byte,
// appended formation, monster and skill rows written after them, one zeroed
// terminator entry), and verifies both record images. With `activate`
// false it then frees everything, so game memory is never written. With
// `activate` true it repoints every planned table reference, raises every
// planned bound, and routes appended monster IDs to their Chara.xml rows in
// BtlCharaMonster's constructor. Any failure while patching restores the
// original bytes.

#include <windows.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

#include "BattleTablePreflight.h"
#include "MonsterImage.h"

namespace BattleTableActivation {

#pragma pack(push, 1)
struct Header {
    char magic[4];
    uint32_t version, tableCount, referenceCount, limitCount, formationCount, charaCount;
};
struct Table {
    uint32_t originalRva, stride, originalCount, requiredCount;
};
struct Reference {
    uint32_t rva;
    uint8_t table, kind, length, padding;
    uint8_t expected[16];
};
struct Limit {
    uint32_t rva, oldValue, newValue;
    uint8_t length, followLength, padding[2];
    uint8_t expected[16];
    uint8_t follow[8];
};
struct Formation {
    int32_t words[23];
};
struct Chara {
    uint32_t monsterId, charaRow;
};
#pragma pack(pop)
static_assert(sizeof(Header) == 28);
static_assert(sizeof(Table) == 16);
static_assert(sizeof(Reference) == 24);
static_assert(sizeof(Limit) == 40);
static_assert(sizeof(Formation) == 0x5c);
static_assert(sizeof(Chara) == 8);

enum TableIndex {
    kFormation, kFormationNames, kMonsterJp, kMonsterEn, kMonsterSc, kMonsterTc, kMonsterNames,
    kSkillJp, kSkillEn, kSkillSc, kSkillTc, kMonsterVoices, kTableCount
};
constexpr uint32_t kTableRvas[kTableCount] = {
    0x008d7560, 0x00d9a0a0, 0x00e59d00, 0x00e5c950, 0x00e5f5a0, 0x00e621f0, 0x00e64e40,
    0x00e7fe40, 0x00e94a80, 0x00ea96c0, 0x00ebe300, 0x00ed92f0,
};
constexpr uint32_t kTableStrides[kTableCount] = {0x5c, 8, 0x38, 0x38, 0x38, 0x38, 8, 0x70, 0x70, 0x70, 0x70, 8};
// Voice lists are indexed by an action number. An all-null block means
// "no voice" for every action (0x140410f36 skips null entries).
constexpr size_t kEmptyVoiceEntries = 512;

// BtlCharaMonster constructor: lea edx,[rdi+0x10]; mov [rbx+0x78],edi;
// or r8d,-1; mov rcx,rbx; call BtlChara::Init (0x140352480).
constexpr uint32_t kCharaSiteRva = 0x0034cc7c;
constexpr uint32_t kCharaInitRva = 0x00352480;
constexpr uint8_t kCharaSite[18] = {
    0x8d, 0x57, 0x10, 0x89, 0x7b, 0x78, 0x41, 0x83, 0xc8, 0xff, 0x48, 0x8b, 0xcb,
    0xe8, 0xf2, 0x57, 0x00, 0x00,
};

struct Notes {
    std::vector<std::string> lines;
    void Add(const char* format, ...) {
        char buffer[256];
        va_list args;
        va_start(args, format);
        vsnprintf(buffer, sizeof(buffer), format, args);
        va_end(args);
        lines.emplace_back(buffer);
    }
};

// State kept alive after activation.
struct Active {
    uint8_t* tables = nullptr;
    uint8_t* stub = nullptr;
    MonsterImage::Loaded* monsters = nullptr;
    MonsterImage::Loaded* skills = nullptr;
    std::vector<uint32_t> charaRows;
};
inline Active g_active;

inline bool WriteCode(uint8_t* address, const void* bytes, size_t length) {
    DWORD old = 0;
    if (!VirtualProtect(address, length, PAGE_EXECUTE_READWRITE, &old)) return false;
    memcpy(address, bytes, length);
    DWORD ignored = 0;
    VirtualProtect(address, length, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), address, length);
    return true;
}

template <typename T>
static bool Take(const std::vector<uint8_t>& data, size_t& cursor, std::vector<T>& out, size_t count) {
    if (count > (data.size() - cursor) / sizeof(T)) return false;
    out.resize(count);
    if (count) memcpy(out.data(), data.data() + cursor, count * sizeof(T));
    cursor += count * sizeof(T);
    return true;
}

inline const char* Run(const std::vector<uint8_t>& plan, uint8_t* image, uint32_t imageSize,
                       const std::vector<uint8_t>& monsterFile, const std::vector<uint8_t>& skillFile,
                       bool activate, Notes& notes) {
    if (g_active.tables) return "battle tables are already active";
    Header header{};
    if (plan.size() < sizeof(header)) return "truncated activation plan";
    memcpy(&header, plan.data(), sizeof(header));
    if (memcmp(header.magic, "DBTA", 4) || header.version != 1 || header.tableCount != kTableCount
            || header.referenceCount > 4096 || header.limitCount > 4096
            || header.formationCount > 256 || header.charaCount > 256) {
        return "unsupported activation plan";
    }
    size_t cursor = sizeof(header);
    std::vector<Table> tables;
    std::vector<Reference> refs;
    std::vector<Limit> limits;
    std::vector<Formation> formations;
    std::vector<Chara> charas;
    if (!Take(plan, cursor, tables, header.tableCount) || !Take(plan, cursor, refs, header.referenceCount)
            || !Take(plan, cursor, limits, header.limitCount)
            || !Take(plan, cursor, formations, header.formationCount)
            || !Take(plan, cursor, charas, header.charaCount) || cursor != plan.size()) {
        return "invalid activation plan size";
    }
    for (int index = 0; index < kTableCount; ++index) {
        const auto& table = tables[index];
        if (table.originalRva != kTableRvas[index] || table.stride != kTableStrides[index]
                || !table.originalCount || table.requiredCount < table.originalCount
                || table.requiredCount - table.originalCount > 256) {
            return "activation plan tables do not match this build";
        }
    }
    const auto inImage = [&](uint32_t rva, uint32_t length) {
        return rva <= imageSize && length <= imageSize - rva
            && BattleTablePreflight::Readable(image + rva, length);
    };

    // 1. Verify live code against the plan.
    for (const auto& ref : refs) {
        if (ref.table >= kTableCount || ref.kind > 1 || ref.length < 7 || ref.length > 16
                || !inImage(ref.rva, ref.length) || memcmp(image + ref.rva, ref.expected, ref.length)) {
            return "live table reference bytes differ";
        }
        int32_t displacement = 0;
        memcpy(&displacement, ref.expected + ref.length - 4, 4);
        const auto& table = tables[ref.table];
        const int64_t target = int64_t(table.originalRva)
            + (ref.kind ? int64_t(table.originalCount) * table.stride : 0);
        if (int64_t(ref.rva) + ref.length + displacement != target) return "table reference decodes elsewhere";
    }
    for (const auto& limit : limits) {
        uint32_t immediate = 0;
        memcpy(&immediate, limit.expected + limit.length - 4, 4);
        if (limit.length < 6 || limit.length > 16 || !limit.followLength || limit.followLength > 8
                || immediate != limit.oldValue || limit.newValue < limit.oldValue
                || !inImage(limit.rva, limit.length + limit.followLength)
                || memcmp(image + limit.rva, limit.expected, limit.length)
                || memcmp(image + limit.rva + limit.length, limit.follow, limit.followLength)) {
            return "live bounds instruction differs";
        }
    }
    if (!inImage(kCharaSiteRva, sizeof(kCharaSite)) || memcmp(image + kCharaSiteRva, kCharaSite, sizeof(kCharaSite))) {
        return "monster model site differs";
    }
    {
        int32_t call = 0;
        memcpy(&call, kCharaSite + 14, 4);
        if (int64_t(kCharaSiteRva) + 18 + call != kCharaInitRva) return "monster model call decodes elsewhere";
    }

    // 2. Parse and verify the record images.
    MonsterImage::Parsed monsters, skills;
    if (const char* error = MonsterImage::Parse(monsterFile, monsters)) return error;
    if (const char* error = MonsterImage::Parse(skillFile, skills, true)) return error;
    const auto& monsterTable = tables[kMonsterEn];
    const auto& skillTable = tables[kSkillEn];
    const auto& formationTable = tables[kFormation];
    if (monsters.header.firstId != monsterTable.originalCount
            || monsters.header.firstId + monsters.header.count != monsterTable.requiredCount
            || skills.header.firstId != skillTable.originalCount
            || skills.header.firstId + skills.header.count != skillTable.requiredCount
            || formationTable.originalCount + header.formationCount != formationTable.requiredCount) {
        return "record images do not fill the appended regions";
    }
    for (int index = kFormation; index <= kFormationNames; ++index) {
        if (tables[index].requiredCount != formationTable.requiredCount) return "formation tables disagree";
    }
    for (int index : {kMonsterJp, kMonsterEn, kMonsterSc, kMonsterTc, kMonsterNames, kMonsterVoices}) {
        if (tables[index].requiredCount != monsterTable.requiredCount) return "monster tables disagree";
    }
    for (int index = kSkillJp; index <= kSkillTc; ++index) {
        if (tables[index].requiredCount != skillTable.requiredCount) return "skill tables disagree";
    }
    for (size_t index = 0; index < formations.size(); ++index) {
        const auto& words = formations[index].words;
        if (uint32_t(words[0]) != formationTable.originalCount + index) return "formation rows are out of order";
        for (int field : {5, 7, 9}) {
            if (words[field] >= int32_t(monsterTable.requiredCount)) return "formation member has no monster";
        }
    }
    std::vector<uint32_t> charaRows(monsters.header.count, 0);
    for (const auto& chara : charas) {
        if (chara.monsterId < monsters.header.firstId
                || chara.monsterId >= monsters.header.firstId + monsters.header.count || !chara.charaRow
                || chara.charaRow > 4096) {
            return "monster model row is out of range";
        }
        charaRows[chara.monsterId - monsters.header.firstId] = chara.charaRow;
    }
    for (uint32_t row : charaRows) {
        if (!row) return "an appended monster has no model row";
    }

    auto* monsterBlob = new MonsterImage::Loaded();
    auto* skillBlob = new MonsterImage::Loaded();
    auto discard = [&](const char* error) {
        delete monsterBlob;
        delete skillBlob;
        return error;
    };
    if (const char* error = MonsterImage::Load(monsters, *monsterBlob)) return discard(error);
    if (const char* error = MonsterImage::Load(skills, *skillBlob)) return discard(error);
    for (size_t index = 0; index < monsters.rows.size(); ++index) {
        MonsterImage::MonsterSummary summary{};
        if (const char* error = MonsterImage::Verify(monsters, *monsterBlob, index, summary)) return discard(error);
        notes.Add("monster %u %s (%s): %u stat variants, model row %u",
                  unsigned(monsters.header.firstId + index), summary.internalName, summary.englishName,
                  summary.variants, charaRows[index]);
    }
    for (size_t index = 0; index < skills.rows.size(); ++index) {
        const char* name = nullptr;
        if (const char* error = MonsterImage::VerifySkill(skills, *skillBlob, index, name)) return discard(error);
    }
    notes.Add("%u appended skills verified", unsigned(skills.rows.size()));

    // 3. Build extended tables in reachable scratch memory.
    std::vector<size_t> offsets;
    size_t capacity = 0;
    for (const auto& table : tables) {
        capacity = (capacity + 15) & ~size_t(15);
        offsets.push_back(capacity);
        capacity += size_t(table.requiredCount + 1) * table.stride;  // + zeroed terminator
    }
    capacity = (capacity + 15) & ~size_t(15);
    const size_t emptyVoices = capacity;
    capacity += kEmptyVoiceEntries * 8;
    uint8_t* scratch = nullptr;
    const auto imageAddress = reinterpret_cast<uintptr_t>(image);
    for (uintptr_t delta = 0x02000000; delta < 0x60000000 && !scratch; delta += 0x01000000) {
        scratch = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(imageAddress + delta), capacity,
                                                     MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    }
    if (!scratch) return discard("no reachable scratch allocation");
    auto fail = [&](const char* error) {
        VirtualFree(scratch, 0, MEM_RELEASE);
        return discard(error);
    };
    for (int index = 0; index < kTableCount; ++index) {
        const auto& table = tables[index];
        const size_t prefix = size_t(table.originalCount) * table.stride;
        if (!inImage(table.originalRva, prefix)) return fail("table prefix is unreadable");
        memcpy(scratch + offsets[index], image + table.originalRva, prefix);
    }
    for (size_t index = 0; index < formations.size(); ++index) {
        memcpy(scratch + offsets[kFormation] + (formationTable.originalCount + index) * sizeof(Formation),
               &formations[index], sizeof(Formation));
        // Imported encounters use the shared Dusk group name.
        static const char kGroupName[] = "ENCOUNT_GROUP_DUSK_IMPORT";
        const auto pointer = reinterpret_cast<uint64_t>(kGroupName);
        memcpy(scratch + offsets[kFormationNames] + (formationTable.originalCount + index) * 8, &pointer, 8);
    }
    for (size_t index = 0; index < monsters.rows.size(); ++index) {
        const size_t id = monsters.header.firstId + index;
        for (int language = 0; language < 4; ++language) {
            memcpy(scratch + offsets[kMonsterJp + language] + id * MonsterImage::kRowSize,
                   monsterBlob->base + monsters.rows[index].localized[language], MonsterImage::kRowSize);
        }
        memcpy(scratch + offsets[kMonsterNames] + id * 8, monsterBlob->base + monsters.rows[index].nameSlot, 8);
        const auto voices = reinterpret_cast<uint64_t>(scratch + emptyVoices);  // zeroed by VirtualAlloc
        memcpy(scratch + offsets[kMonsterVoices] + id * 8, &voices, 8);
    }
    for (size_t index = 0; index < skills.rows.size(); ++index) {
        const size_t id = skills.header.firstId + index;
        for (int language = 0; language < 4; ++language) {
            memcpy(scratch + offsets[kSkillJp + language] + id * MonsterImage::kSkillRowSize,
                   skillBlob->base + skills.rows[index].localized[language], MonsterImage::kSkillRowSize);
        }
    }
    for (int index = 0; index < kTableCount; ++index) {
        const auto& table = tables[index];
        if (memcmp(scratch + offsets[index], image + table.originalRva, size_t(table.originalCount) * table.stride)) {
            return fail("vanilla table prefix copy differs");
        }
    }
    // Every reference must stay within RIP-relative reach of its table.
    std::vector<int32_t> newDisplacements;
    for (const auto& ref : refs) {
        const auto& table = tables[ref.table];
        const int64_t target = int64_t(reinterpret_cast<uintptr_t>(scratch + offsets[ref.table]))
            + (ref.kind ? int64_t(table.requiredCount) * table.stride : 0);
        const int64_t next = int64_t(imageAddress) + ref.rva + ref.length;
        const int64_t displacement = target - next;
        if (displacement < std::numeric_limits<int32_t>::min() || displacement > std::numeric_limits<int32_t>::max()) {
            return fail("scratch table is outside RIP-relative reach");
        }
        newDisplacements.push_back(int32_t(displacement));
    }
    notes.Add("%u references, %u bounds, %u formation rows, %u monsters, %u skills verified in scratch",
              unsigned(refs.size()), unsigned(limits.size()), unsigned(formations.size()),
              unsigned(monsters.rows.size()), unsigned(skills.rows.size()));
    if (!activate) {
        VirtualFree(scratch, 0, MEM_RELEASE);
        delete monsterBlob;
        delete skillBlob;
        return nullptr;
    }

    // 4. Model stub for appended monsters, then patch. Restore on any failure.
    g_active.charaRows = charaRows;
    auto* stub = static_cast<uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!stub) return fail("unable to allocate the model stub");
    {
        uint8_t* p = stub;
        auto emit = [&](std::initializer_list<uint8_t> bytes) { for (uint8_t b : bytes) *p++ = b; };
        auto emit32 = [&](uint32_t v) { memcpy(p, &v, 4); p += 4; };
        auto emit64 = [&](uint64_t v) { memcpy(p, &v, 8); p += 8; };
        emit({0x8d, 0x57, 0x10, 0x89, 0x7b, 0x78, 0x41, 0x83, 0xc8, 0xff, 0x48, 0x8b, 0xcb});
        emit({0x8d, 0x87}); emit32(uint32_t(-int32_t(monsters.header.firstId)));  // lea eax,[rdi-first]
        emit({0x3d}); emit32(monsters.header.count);                              // cmp eax,count
        emit({0x73, 0x0e});                                                        // jae skip
        emit({0x49, 0xbb}); emit64(reinterpret_cast<uint64_t>(g_active.charaRows.data()));  // mov r11,rows
        emit({0x41, 0x8b, 0x14, 0x83});                                            // mov edx,[r11+rax*4]
        emit({0x49, 0xbb}); emit64(imageAddress + kCharaInitRva);                  // skip: mov r11,Init
        emit({0x41, 0xff, 0xd3});                                                  // call r11
        emit({0xff, 0x25, 0, 0, 0, 0}); emit64(imageAddress + kCharaSiteRva + sizeof(kCharaSite));
        FlushInstructionCache(GetCurrentProcess(), stub, size_t(p - stub));
    }
    struct Saved { uint8_t* at; std::vector<uint8_t> bytes; };
    std::vector<Saved> saved;
    auto patch = [&](uint8_t* at, const void* bytes, size_t length) {
        saved.push_back({at, std::vector<uint8_t>(at, at + length)});
        return WriteCode(at, bytes, length);
    };
    auto rollback = [&](const char* error) {
        for (auto it = saved.rbegin(); it != saved.rend(); ++it) WriteCode(it->at, it->bytes.data(), it->bytes.size());
        VirtualFree(stub, 0, MEM_RELEASE);
        g_active.charaRows.clear();
        return fail(error);
    };
    for (size_t index = 0; index < refs.size(); ++index) {
        const auto& ref = refs[index];
        if (!patch(image + ref.rva + ref.length - 4, &newDisplacements[index], 4)) return rollback("reference patch failed");
    }
    for (const auto& limit : limits) {
        if (!patch(image + limit.rva + limit.length - 4, &limit.newValue, 4)) return rollback("bounds patch failed");
    }
    uint8_t jump[sizeof(kCharaSite)];
    memset(jump, 0x90, sizeof(jump));
    jump[0] = 0xff;
    jump[1] = 0x25;
    memset(jump + 2, 0, 4);
    const auto target = reinterpret_cast<uint64_t>(stub);
    memcpy(jump + 6, &target, 8);
    if (!patch(image + kCharaSiteRva, jump, sizeof(jump))) return rollback("model site patch failed");

    g_active.tables = scratch;
    g_active.stub = stub;
    g_active.monsters = monsterBlob;
    g_active.skills = skillBlob;
    notes.Add("activated: encounters %u..%u, monsters %u..%u, skills %u..%u",
              unsigned(formationTable.originalCount), unsigned(formationTable.requiredCount - 1),
              unsigned(monsterTable.originalCount), unsigned(monsterTable.requiredCount - 1),
              unsigned(skillTable.originalCount), unsigned(skillTable.requiredCount - 1));
    return nullptr;
}

}  // namespace BattleTableActivation
