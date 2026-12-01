// Atelier Sophie DX - Playable Logy Mod (Virtual PAK Overlay + Dynamic XML Patcher)
// - Zero .PAK file modification on disk (100% drag-and-drop install & uninstall)
// - Works on Windows and Linux (Steam Proton / Wine) via clean KERNEL32 IAT hooks
// - Reads Mods\PlayableLogy.ini to choose which party member slot Logy replaces
// - Mounts retargeted Logy battle animations from Mods\PlayableLogy\VFS\PACK00_01\
// - Dynamically patches Chara.xml, CharaBase.xml, CharaWeapon.xml, and all UI portrait/
//   nameplate/timecard/cut-in XMLs in PACK01.PAK at load time.

#include <windows.h>
#include <tlhelp32.h>
#include "BattleTablePreflight.h"
#include "BattleTableActivation.h"
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

// ============================================================================
// Logging & Config
// ============================================================================
static FILE* g_log = nullptr;
static CRITICAL_SECTION g_cs;
static bool g_csInit = false;

static std::wstring g_exeDir;
static std::wstring g_vfsRoot;
static std::atomic<bool> g_inFallenRuins{false};
static std::atomic<bool> g_flameuBattleRequested{false};

struct SlotInfo {
    const char* iniName;
    int index;          // 0..8 (Logy is 9)
    const char* charaName;
    const char* baseTag;
};

static const SlotInfo kSlots[] = {
    { "PLACHTA",  1, "Plachta",  "PC01A" },
    { "MONIKA",   2, "Monika",   "PC02A" },
    { "OSKAR",    3, "Oskar",    "PC03A" },
    { "JULIO",    4, "Julio",    "PC04A" },
    { "FRITZ",    5, "Fritz",    "PC05A" },
    { "CORNERIA", 6, "Corneria", "PC06A" },
    { "HAROL",    7, "Harol",    "PC07A" },
    { "LEON",     8, "Leon",     "PC08A" },
};

static SlotInfo g_slot = kSlots[3]; // Default: JULIO (index 4)
static bool g_enabled = true;
static bool g_slot10Mode = true;    // True 10th party member mode (PARTY_LOGIX = 9)
static bool g_logyGrowthEnabled = true;
static bool g_autoRecruit = true;   // Auto-recruit Logy into 10th slot when save loads
static bool g_battleTableScan = false;
static bool g_dumpDecryptedText = false;  // Diagnostic: write the decrypted .text to Mods\SophieText.bin
static bool g_battleTablePreflight = false;
static bool g_diagScan = false;     // Optional diagnostic dump -> Mods\PlayableLogy_diag.log
static bool g_mountFlameuStage = false;
// Additive import test: mount Mods\PlayableLogy\DuskStage and activate its tables.
static bool g_duskStage = false;
static bool g_duskActivate = false;
static int g_probeCharacter = 191;   // Field actor row the Talk probe spawns and finds.
static int g_probeGroup = 41;        // Encounter the Talk probe forces.
static bool g_flameuBattleProbe = false;
static bool g_flameuTestInAtelier = false;
static constexpr int kAtelierFieldSlot = 0;
static constexpr int kFlameuBattleArena = 25;

static void Log(const char* fmt, ...) {
    if (!g_log) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    fprintf(g_log, "\n");
    fflush(g_log);
    va_end(ap);
}

static std::string ToLowerAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static std::string ToUpperAscii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

static std::wstring GetExeDirW() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    wchar_t* slash = wcsrchr(buf, L'\\');
    if (slash) *(slash + 1) = L'\0';
    return std::wstring(buf);
}

static void LoadConfig() {
    std::wstring iniPath = g_exeDir + L"Mods\\PlayableLogy.ini";
    int en = GetPrivateProfileIntW(L"PlayableLogy", L"Enabled", 1, iniPath.c_str());
    g_enabled = (en != 0);
    g_logyGrowthEnabled = GetPrivateProfileIntW(L"PlayableLogy", L"LogyGrowth", 1, iniPath.c_str()) != 0;
    g_autoRecruit = (GetPrivateProfileIntW(L"PlayableLogy", L"AutoRecruit", 1, iniPath.c_str()) != 0);
    g_diagScan = (GetPrivateProfileIntW(L"PlayableLogy", L"DiagScan", 0, iniPath.c_str()) != 0);
    g_battleTableScan = (GetPrivateProfileIntW(L"PlayableLogy", L"BattleTableScan", 0, iniPath.c_str()) != 0);
    g_dumpDecryptedText =
        (GetPrivateProfileIntW(L"PlayableLogy", L"DumpDecryptedText", 0, iniPath.c_str()) != 0);
    g_battleTablePreflight =
        (GetPrivateProfileIntW(L"PlayableLogy", L"BattleTablePreflight", 0, iniPath.c_str()) != 0);
    g_mountFlameuStage = (GetPrivateProfileIntW(L"PlayableLogy", L"MountFlameuStage", 0, iniPath.c_str()) != 0);
    g_duskStage = (GetPrivateProfileIntW(L"PlayableLogy", L"DuskStage", 0, iniPath.c_str()) != 0);
    g_duskActivate = (GetPrivateProfileIntW(L"PlayableLogy", L"DuskActivate", 0, iniPath.c_str()) != 0);
    if (g_duskStage) {
        g_probeCharacter = GetPrivateProfileIntW(L"PlayableLogy", L"DuskFieldChara", 157, iniPath.c_str());
        g_probeGroup = GetPrivateProfileIntW(L"PlayableLogy", L"DuskEncounter", 451, iniPath.c_str());
    }
    g_flameuBattleProbe = (GetPrivateProfileIntW(L"PlayableLogy", L"FlameuBattleProbe", 0, iniPath.c_str()) != 0);

    g_flameuTestInAtelier = (GetPrivateProfileIntW(L"PlayableLogy", L"FlameuTestInAtelier", 0, iniPath.c_str()) != 0);

    wchar_t slotBuf[64] = {};
    GetPrivateProfileStringW(L"PlayableLogy", L"ReplaceSlot", L"SLOT10", slotBuf, 64, iniPath.c_str());
    std::string slotStr;
    for (wchar_t* p = slotBuf; *p; ++p) {
        if (*p <= 127 && !isspace(*p)) slotStr.push_back(static_cast<char>(toupper(*p)));
    }
    if (slotStr == "NONE" || slotStr == "SLOT10") {
        g_slot10Mode = true;
        Log("[PlayableLogy] Enabled=%d Mode=SLOT10 (10th Party Member) AutoRecruit=%d DiagScan=%d",
            g_enabled ? 1 : 0, g_autoRecruit ? 1 : 0, g_diagScan ? 1 : 0);
        return;
    }
    g_slot10Mode = false;
    bool found = false;
    for (const auto& s : kSlots) {
        if (slotStr == s.iniName) {
            g_slot = s;
            found = true;
            break;
        }
    }
    if (!found) {
        Log("[PlayableLogy] Unknown ReplaceSlot='%s', defaulting to JULIO", slotStr.c_str());
        g_slot = kSlots[3];
    }
    Log("[PlayableLogy] Enabled=%d Mode=SWAP ReplaceSlot=%s (index=%d) DiagScan=%d",
        g_enabled ? 1 : 0, g_slot.iniName, g_slot.index, g_diagScan ? 1 : 0);
}

// ============================================================================
// Original Win32 File API Pointers (IAT Hooked)
// ============================================================================
using PFN_CreateFileW      = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using PFN_CreateFileA      = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using PFN_ReadFile         = BOOL(WINAPI*)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
using PFN_SetFilePointerEx = BOOL(WINAPI*)(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD);
using PFN_GetFileSizeEx    = BOOL(WINAPI*)(HANDLE, PLARGE_INTEGER);
using PFN_CloseHandle      = BOOL(WINAPI*)(HANDLE);

static PFN_CreateFileW      g_origCreateFileW      = nullptr;
static PFN_CreateFileA      g_origCreateFileA      = nullptr;
static PFN_ReadFile         g_origReadFile         = nullptr;
static PFN_SetFilePointerEx g_origSetFilePointerEx = nullptr;
static PFN_GetFileSizeEx    g_origGetFileSizeEx    = nullptr;
static PFN_CloseHandle      g_origCloseHandle      = nullptr;

// ============================================================================
// Gust A17/Sophie DX PAK Format Structs
// ============================================================================
#pragma pack(push, 1)
struct PakHeader {
    uint32_t version;   // 0x00020000
    uint32_t count;
    uint32_t hdrSize;   // 16
    uint32_t flags;     // 0x0D
};

struct PakEntry {
    uint8_t  encName[128];
    uint32_t size;
    uint8_t  key[20];
    uint32_t relOffset; // offset relative to data_base (16 + count * 160)
    uint32_t flags;
};
#pragma pack(pop)
static_assert(sizeof(PakHeader) == 16, "PakHeader must be 16 bytes");
static_assert(sizeof(PakEntry) == 160, "PakEntry must be 160 bytes");

static std::string DecodePakName(const PakEntry& e) {
    char buf[129] = {};
    for (int i = 0; i < 128; ++i) {
        buf[i] = static_cast<char>(e.encName[i] ^ e.key[i % 20]);
        if (buf[i] == '\0') break;
    }
    return std::string(buf);
}

static void EncodePakName(PakEntry& e, const std::string& name) {
    memset(e.encName, 0, sizeof(e.encName));
    size_t n = std::min<size_t>(name.size(), 127);
    memcpy(e.encName, name.data(), n);
    for (int i = 0; i < 128; ++i) {
        e.encName[i] ^= e.key[i % 20];
    }
}

static void XorBuffer(std::vector<uint8_t>& buf, const uint8_t key[20]) {
    for (size_t i = 0; i < buf.size(); ++i) {
        buf[i] ^= key[i % 20];
    }
}

// ============================================================================
// Dynamic XML Patchers (in-memory, preserving BOM/encoding/CRLF)
// ============================================================================
static bool SetXmlAttr(std::string& tag, const std::string& attrName, const std::string& newVal) {
    std::string needle = " " + attrName + "=\"";
    size_t pos = tag.find(needle);
    if (pos != std::string::npos) {
        size_t valStart = pos + needle.size();
        size_t valEnd = tag.find('"', valStart);
        if (valEnd != std::string::npos) {
            tag.replace(valStart, valEnd - valStart, newVal);
            return true;
        }
    }
    // Attribute not present: insert before "/>" or ">"
    size_t ins = tag.rfind("/>");
    if (ins == std::string::npos) ins = tag.rfind('>');
    if (ins == std::string::npos) return false;
    tag.insert(ins, " " + attrName + "=\"" + newVal + "\"");
    return true;
}

static std::string GetXmlAttr(const std::string& tag, const std::string& attrName) {
    std::string needle = " " + attrName + "=\"";
    size_t pos = tag.find(needle);
    if (pos == std::string::npos) return "";
    size_t valStart = pos + needle.size();
    size_t valEnd = tag.find('"', valStart);
    if (valEnd == std::string::npos) return "";
    return tag.substr(valStart, valEnd - valStart);
}

static bool FindTagRangeByNeedle(const std::string& xml, const std::string& needle, size_t& startOut, size_t& endOut) {
    size_t hit = xml.find(needle);
    if (hit == std::string::npos) return false;
    size_t lt = xml.rfind('<', hit);
    size_t gt = xml.find('>', hit);
    if (lt == std::string::npos || gt == std::string::npos) return false;
    startOut = lt;
    endOut = gt + 1;
    return true;
}

static void PatchCharaXml(std::string& xml) {
    // 1. Copy Logy's physical parameters onto the replaced party slot and set BaseTag="PC09A"
    size_t s0, s1;
    std::string needle = std::string("Name=\"") + g_slot.charaName + "\"";
    if (!FindTagRangeByNeedle(xml, needle, s0, s1)) {
        Log("[XML] Chara.xml: could not find %s", needle.c_str());
        return;
    }
    std::string tag = xml.substr(s0, s1 - s0);
    SetXmlAttr(tag, "BaseTag", "PC09A");
    SetXmlAttr(tag, "Body",    "0.76");
    SetXmlAttr(tag, "Face",    "0.9");
    SetXmlAttr(tag, "Size",    "1,1,1");
    SetXmlAttr(tag, "Height",  "180");
    SetXmlAttr(tag, "Radius",  "30");
    SetXmlAttr(tag, "CamH",    "210");
    SetXmlAttr(tag, "CamR",    "55");
    xml.replace(s0, s1 - s0, tag);
    Log("[XML] Patched Chara.xml: %s -> BaseTag=PC09A", g_slot.charaName);
}

static void PatchCharaBaseXml(std::string& xml) {
    size_t s0, s1;
    if (!FindTagRangeByNeedle(xml, "BaseTag=\"PC09A\"", s0, s1)) {
        Log("[XML] CharaBase.xml: could not find PC09A");
        return;
    }
    std::string tag = xml.substr(s0, s1 - s0);
    SetXmlAttr(tag, "WAIT",       "B_WAIT");
    SetXmlAttr(tag, "PINCH",      "B_PINCH");
    SetXmlAttr(tag, "BREAK",      "B_PINCH");
    SetXmlAttr(tag, "GUARD",      "B_GUARD");
    SetXmlAttr(tag, "DAMAGE",     "B_DAMAGE");
    SetXmlAttr(tag, "DOWN",       "B_DOWNALL");
    SetXmlAttr(tag, "DOWN_LOOP",  "B_DOWNALL");
    SetXmlAttr(tag, "STANDUP",    "B_DOWNALL");
    SetXmlAttr(tag, "B_RUN",      "B_RUN");
    SetXmlAttr(tag, "WIN_ACTION", "B_WINACT");
    SetXmlAttr(tag, "LVUP",       "B_LVUP");
    SetXmlAttr(tag, "ATTACK00",   "B_ATTACK_01");
    SetXmlAttr(tag, "ATTACK01",   "B_ATTACK_02");
    SetXmlAttr(tag, "ATTACK02",   "B_ATTACK_03");
    SetXmlAttr(tag, "ATTACK03",   "B_ATTACK_04");
    SetXmlAttr(tag, "ATTACK04",   "B_ATTACK_04");
    SetXmlAttr(tag, "S_ATTACK",   "B_S_ATTACK");
    SetXmlAttr(tag, "S_GUARD_1",  "B_S_GUARD");
    SetXmlAttr(tag, "S_GUARD_2",  "B_S_GUARD");
    SetXmlAttr(tag, "S_COMBO_IN", "B_S_COMBO_IN");
    SetXmlAttr(tag, "S_COMBO_1",  "B_S_COMBO_1");
    SetXmlAttr(tag, "S_COMBO_2",  "B_S_COMBO_2");
    SetXmlAttr(tag, "S_COMBO_3",  "B_S_COMBO_3");
    SetXmlAttr(tag, "S_BURST",    "B_BURST");
    SetXmlAttr(tag, "EX1",        "B_S_SPECIAL");
    SetXmlAttr(tag, "EX2",        "B_S_SPECIAL");
    SetXmlAttr(tag, "EX3",        "B_S_COMBO_1");
    SetXmlAttr(tag, "EX4",        "B_BURST");
    SetXmlAttr(tag, "EX5",        "B_ATTACK_02");
    SetXmlAttr(tag, "EX6",        "B_BURST");
    SetXmlAttr(tag, "EX7",        "B_S_SPECIAL");
    SetXmlAttr(tag, "ITEMUSE00",  "B_ITEM_01");
    SetXmlAttr(tag, "ITEMUSE01",  "B_ITEM_02");
    SetXmlAttr(tag, "ITEMUSE02",  "B_ITEM_03");
    SetXmlAttr(tag, "ITEMUSE04",  "B_BURST");
    SetXmlAttr(tag, "ITEMUSE05",  "B_ITEM_03");
    xml.replace(s0, s1 - s0, tag);
    Log("[XML] Patched CharaBase.xml: PC09A battle motion bindings updated");
}

static void PatchCharaDivXml(std::string& xml) {
    if (xml.find("BaseTag=\"PC09A\"") != std::string::npos) return;
    size_t closeRoot = xml.rfind("</Root>");
    if (closeRoot == std::string::npos) return;
    // Authentic Logy (PC61) animation Div frame-range timings extracted from Atelier Shallie DX CharaDiv.xml
    static const char* kLogyDivs =
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"WAIT\" Div0=\"0,-1,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"PINCH\" Div0=\"0,-1,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"BREAK\" Div0=\"0,-1,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"DOWN\" Div0=\"0,30,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"DOWN_LOOP\" Div0=\"30,60,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"STANDUP\" Div0=\"60,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"B_RUN\" Div0=\"0,13,0\" Div1=\"14,30,1\" Div2=\"30,45,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"GUARD\" Div0=\"0,41,0\" Div1=\"42,72,1\" Div2=\"72,96,0\" Div3=\"96,-1,0\" Div10=\"72,96,0\" Div11=\"42,72,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"S_ATTACK\" Div0=\"0,6,0\" Div1=\"6,27,0\" Div2=\"27,36,0\" Div3=\"34,46,1\" Div4=\"45,67,0\" Div5=\"68,76,0\" Div6=\"77,90,0\" Div7=\"91,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"S_GUARD_1\" Div0=\"0,21,0\" Div1=\"22,30,1\" Div2=\"30,34,0\" Div3=\"34,48,0\" Div4=\"48,57,0\" Div5=\"57,76,0\" Div6=\"77,90,0\" Div7=\"86,105,1\" Div8=\"105,123,0\" Div9=\"123,-1,0\" Div10=\"105,123,0\" Div11=\"86,105,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"S_GUARD_2\" Div0=\"0,21,0\" Div1=\"22,30,1\" Div2=\"30,34,0\" Div3=\"34,48,0\" Div4=\"48,57,0\" Div5=\"57,76,0\" Div6=\"77,90,0\" Div7=\"86,105,1\" Div8=\"105,123,0\" Div9=\"123,-1,0\" Div10=\"105,123,0\" Div11=\"86,105,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"ATTACK00\" Div0=\"0,2,0\" Div1=\"3,6,0\" Div2=\"6,18,1\" Div3=\"18,30,0\" Div4=\"31,33,0\" Div5=\"33,36,0\" Div6=\"36,49,0\" Div7=\"50,60,1\" Div8=\"60,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"ATTACK01\" Div0=\"0,24,0\" Div1=\"25,42,0\" Div2=\"42,51,0\" Div3=\"51,63,0\" Div4=\"53,85,0\" Div5=\"86,99,0\" Div6=\"99,128,0\" Div7=\"129,169,1\" Div8=\"169,192,0\" Div9=\"193,203,1\" Div10=\"204,225,0\" Div11=\"226,245,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"ATTACK02\" Div0=\"0,21,0\" Div1=\"22,33,0\" Div2=\"33,42,0\" Div3=\"42,54,0\" Div4=\"54,66,0\" Div5=\"66,105,0\" Div6=\"105,120,0\" Div7=\"120,132,0\" Div8=\"132,135,0\" Div9=\"135,189,0\" Div10=\"189,204,0\" Div11=\"204,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"ATTACK03\" Div0=\"3,12,0\" Div1=\"13,27,0\" Div2=\"27,39,0\" Div3=\"39,46,0\" Div4=\"47,84,0\" Div5=\"84,106,0\" Div6=\"107,109,0\" Div7=\"109,120,1\" Div8=\"121,132,0\" Div9=\"132,135,0\" Div10=\"136,142,0\" Div11=\"143,156,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"ATTACK04\" Div0=\"156,162,0\" Div1=\"162,168,0\" Div2=\"169,177,0\" Div3=\"177,200,0\" Div4=\"201,222,0\" Div5=\"222,246,0\" Div6=\"246,261,0\" Div7=\"261,284,0\" Div8=\"285,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"EX1\" Div0=\"15,39,0\" Div1=\"40,57,0\" Div2=\"58,83,0\" Div3=\"84,98,1\" Div4=\"98,126,0\" Div5=\"126,133,0\" Div6=\"134,141,0\" Div7=\"141,156,0\" Div8=\"159,168,0\" Div9=\"174,186,0\" Div10=\"192,201,0\" Div11=\"207,213,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"EX2\" Div0=\"15,39,0\" Div1=\"40,57,0\" Div2=\"58,83,0\" Div3=\"84,98,1\" Div4=\"98,126,0\" Div5=\"126,133,0\" Div6=\"134,141,0\" Div7=\"141,156,0\" Div8=\"159,168,0\" Div9=\"174,186,0\" Div10=\"192,201,0\" Div11=\"207,213,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"EX3\" Div0=\"0,13,0\" Div1=\"14,23,0\" Div2=\"24,35,0\" Div3=\"36,60,0\" Div4=\"61,88,0\" Div5=\"89,101,0\" Div6=\"102,119,0\" Div7=\"120,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"EX4\" Div0=\"0,9,0\" Div1=\"9,13,0\" Div2=\"14,25,0\" Div3=\"25,39,0\" Div4=\"40,48,0\" Div5=\"49,57,0\" Div6=\"57,62,0\" Div7=\"59,70,0\" Div8=\"70,90,1\" Div9=\"90,111,0\" Div10=\"111,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"EX5\" Div0=\"244,256,1\" Div1=\"260,290,0\" Div2=\"290,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"EX6\" Div0=\"267,285,0\" Div1=\"286,321,0\" Div2=\"322,324,0\" Div3=\"325,342,0\" Div4=\"343,346,0\" Div5=\"347,390,0\" Div6=\"391,403,0\" Div7=\"404,432,0\" Div8=\"432,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"EX7\" Div0=\"213,219,0\" Div1=\"220,230,1\" Div2=\"230,236,0\" Div3=\"237,255,0\" Div4=\"256,264,0\" Div5=\"265,279,0\" Div6=\"280,300,0\" Div7=\"300,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"S_COMBO_1\" Div0=\"0,13,0\" Div1=\"14,23,0\" Div2=\"24,35,0\" Div3=\"36,60,0\" Div4=\"61,-1,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"S_COMBO_2\" Div0=\"0,13,0\" Div1=\"14,23,0\" Div2=\"24,35,0\" Div3=\"36,60,0\" Div4=\"61,-1,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"S_COMBO_3\" Div0=\"0,13,0\" Div1=\"14,23,0\" Div2=\"24,35,0\" Div3=\"36,60,0\" Div4=\"61,88,0\" Div5=\"89,101,0\" Div6=\"102,119,0\" Div7=\"120,-1,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"S_COMBO_IN\" Div0=\"0,13,0\" Div1=\"14,23,0\" Div2=\"24,35,0\" Div3=\"36,60,1\" Div4=\"61,88,0\" Div5=\"89,101,0\" Div6=\"102,119,1\" Div7=\"120,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"S_BURST\" Div0=\"0,9,0\" Div1=\"9,13,0\" Div2=\"14,25,0\" Div3=\"25,39,0\" Div4=\"40,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"WIN_ACTION\" Div0=\"0,27,0\" Div1=\"28,39,0\" Div2=\"40,48,0\" Div3=\"49,79,0\" Div4=\"80,-1,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"LVUP\" Div0=\"0,33,0\" Div1=\"34,54,0\" Div2=\"55,70,0\" Div3=\"71,78,0\" Div4=\"79,93,0\" Div5=\"94,99,0\" Div6=\"100,-1,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"ITEMUSE00\" Div0=\"0,14,0\" Div1=\"15,24,0\" Div2=\"24,30,0\" Div3=\"30,36,0\" Div4=\"37,51,0\" Div5=\"51,-1,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"ITEMUSE01\" Div0=\"0,18,0\" Div1=\"18,24,0\" Div2=\"24,33,0\" Div3=\"34,51,0\" Div4=\"51,66,0\" Div5=\"66,70,0\" Div6=\"71,73,0\" Div7=\"73,84,0\" Div8=\"84,117,0\" Div9=\"117,148,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"ITEMUSE02\" Div0=\"0,9,0\" Div1=\"9,30,0\" Div2=\"30,36,0\" Div3=\"36,40,0\" Div4=\"41,49,0\" Div5=\"50,-1,1\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"ITEMUSE04\" Div0=\"0,18,0\" Div1=\"19,39,0\" Div2=\"40,57,0\" Div3=\"58,72,0\" Div4=\"73,114,0\" Div5=\"115,129,0\" Div6=\"130,138,0\" Div7=\"139,145,0\" Div8=\"146,180,1\" Div9=\"180,211,0\" Div10=\"212,243,0\" Div11=\"243,267,0\"/>\r\n"
        "\t<CharaDiv BaseTag=\"PC09A\" MotionTag=\"ITEMUSE05\" Div0=\"0,9,0\" Div1=\"9,30,0\" Div2=\"30,36,0\" Div3=\"36,40,0\" Div4=\"41,49,0\" Div5=\"50,-1,1\"/>\r\n";
    xml.insert(closeRoot, kLogyDivs);
    Log("[XML] Patched CharaDiv.xml: injected 35 authentic Shallie PC61 Div entries for PC09A");
}

static void PatchCharaWeaponXml(std::string& xml) {
    if (xml.find("BaseTag=\"PC09A\"") != std::string::npos) return;
    size_t closeRoot = xml.rfind("</Root>");
    if (closeRoot == std::string::npos) return;
    // Map WeaponNo 0..4 to all 5 ported Shallie Alchemic Sword models (Sword1..Sword5)
    std::string add;
    for (int w = 0; w < 5; ++w) {
        char line[128];
        snprintf(line, sizeof(line),
            "\t<CharaWeapon BaseTag=\"PC09A\" WeaponNo=\"%d\" Node1=\"P_M_Wep_A_Sword%d\"/>\r\n", w, w + 1);
        add += line;
    }
    xml.insert(closeRoot, add);
    Log("[XML] Patched CharaWeapon.xml: added PC09A WeaponNo 0..4 -> P_M_Wep_A_Sword1..5");
}


static void PatchItemDataXml(std::string& xml) {
    // Item equip flags: attribute PCnn="-1" => party member nn may equip. Engine's parser already
    // knows PC09 (canEquip[10] at ItemData+0xa0) but vanilla data never sets it.
    // 1) Armor/Accessories usable by Julio (PC04) are also usable by Logy (PC09).
    // 2) Logy's placeholder weapons ITEM_PC_09_WEP_00..04 become clones of Julio's sword line (PC09 only).
    std::vector<std::string> lines;
    size_t start = 0;
    while (start < xml.size()) {
        size_t nl = xml.find('\n', start);
        if (nl == std::string::npos) { lines.push_back(xml.substr(start)); break; }
        lines.push_back(xml.substr(start, nl - start + 1));
        start = nl + 1;
    }
    auto tagOf = [](const std::string& l) { return GetXmlAttr(l, "itemTag"); };
    std::map<std::string, std::string> julioWep;
    for (const auto& l : lines) {
        std::string t = tagOf(l);
        if (t.rfind("ITEM_PC_04_WEP_0", 0) == 0) julioWep[t] = l;
    }
    int nEquip = 0, nWep = 0;
    for (auto& l : lines) {
        if (l.find("<itemData ") == std::string::npos) continue;
        std::string t = tagOf(l);
        std::string base = GetXmlAttr(l, "base");
        if ((base == "ITEM_KIND_ARMOR" || base == "ITEM_KIND_ACCESSORY") &&
            l.find(" PC04=\"-1\"") != std::string::npos && l.find(" PC09=") == std::string::npos) {
            size_t pos = l.find(" PC04=\"-1\"");
            l.insert(pos + strlen(" PC04=\"-1\""), " PC09=\"-1\"");
            ++nEquip;
        } else if (t.rfind("ITEM_PC_09_WEP_0", 0) == 0) {
            std::string src = "ITEM_PC_04_WEP_0" + t.substr(strlen("ITEM_PC_09_WEP_0"));
            auto it = julioWep.find(src);
            if (it == julioWep.end()) continue;
            std::string c = it->second;
            std::string imageNo = GetXmlAttr(l, "ImageNo");
            std::string abcOrder = GetXmlAttr(l, "AbcOrder");
            SetXmlAttr(c, "itemTag", t);
            SetXmlAttr(c, "ItemName", std::string("Logy's Sword ") + char('1' + (t.back() - '0')));
            if (!imageNo.empty())  SetXmlAttr(c, "ImageNo", imageNo);
            if (!abcOrder.empty()) SetXmlAttr(c, "AbcOrder", abcOrder);
            size_t pos = c.find(" PC04=\"-1\"");
            if (pos != std::string::npos) c.replace(pos, strlen(" PC04=\"-1\""), " PC09=\"-1\"");
            l = c;
            ++nWep;
        }
    }
    std::string rebuilt;
    rebuilt.reserve(xml.size() + 4096);
    for (const auto& l : lines) rebuilt += l;
    xml.swap(rebuilt);
    Log("[XML] Patched itemData.xml: PC09 equip flag on %d armor/accessory items, %d Logy weapons cloned from Julio", nEquip, nWep);
}

static void PatchSysMessXml(std::string& xml) {
    // In SysMess.xml, exploration/world-map/gathering voice blocks have 12 entries (0..11)
    // where +9 is CHARA_PAMELA and +10 is CHARA_LOGIX (Logy's native Sophie DX exploration lines!).
    // Swap adjacent CHARA_PAMELA / CHARA_LOGIX lines so PARTY_LOGIX (partyId == 9) speaks his own lines!
    std::vector<std::string> lines;
    lines.reserve(2000);
    size_t start = 0;
    while (start < xml.size()) {
        size_t nl = xml.find('\n', start);
        if (nl == std::string::npos) {
            lines.push_back(xml.substr(start));
            break;
        }
        lines.push_back(xml.substr(start, nl - start + 1));
        start = nl + 1;
    }
    int swapped = 0;
    for (size_t i = 1; i < lines.size(); ++i) {
        if (lines[i - 1].find("CharaTag=\"CHARA_PAMELA\"") != std::string::npos &&
            lines[i].find("CharaTag=\"CHARA_LOGIX\"") != std::string::npos) {
            std::swap(lines[i - 1], lines[i]);
            ++swapped;
        }
    }
    if (swapped > 0) {
        std::string rebuilt;
        rebuilt.reserve(xml.size());
        for (const auto& l : lines) rebuilt += l;
        xml.swap(rebuilt);
        Log("[XML] Patched SysMess.xml: swapped %d CHARA_PAMELA/CHARA_LOGIX exploration voice pairs for PARTY_LOGIX (slot 9)", swapped);
    }
}

static void CopyImageAttrs(std::string& xml, const std::string& srcName, const std::string& dstName, const char* label) {
    size_t a0, a1, b0, b1;
    if (!FindTagRangeByNeedle(xml, "name=\"" + srcName + "\"", a0, a1)) {
        Log("[XML] %s: missing src %s", label, srcName.c_str());
        return;
    }
    if (!FindTagRangeByNeedle(xml, "name=\"" + dstName + "\"", b0, b1)) {
        Log("[XML] %s: missing dst %s", label, dstName.c_str());
        return;
    }
    std::string srcTag = xml.substr(a0, a1 - a0);
    std::string dstTag = xml.substr(b0, b1 - b0);
    std::string tex = GetXmlAttr(srcTag, "texture");
    std::string tidx = GetXmlAttr(srcTag, "texture_index");
    std::string uvwh = GetXmlAttr(srcTag, "uvwh");
    if (!tex.empty())  SetXmlAttr(dstTag, "texture", tex);
    if (!tidx.empty()) SetXmlAttr(dstTag, "texture_index", tidx);
    if (!uvwh.empty()) SetXmlAttr(dstTag, "uvwh", uvwh);
    xml.replace(b0, b1 - b0, dstTag);
    Log("[XML] %s: %s <- %s", label, dstName.c_str(), srcName.c_str());
}

static void PatchBattleCutinXml(std::string& xml) {
    char dstName[64];
    snprintf(dstName, sizeof(dstName), "etc_a17_battle_characutin_%04d", g_slot.index);
    size_t b0, b1;
    if (!FindTagRangeByNeedle(xml, std::string("name=\"") + dstName + "\"", b0, b1)) return;
    std::string dstTag = xml.substr(b0, b1 - b0);
    // Use Logy's native high-res portrait texture (a17_charabig_image03.g1t), cropped to upper bust!
    SetXmlAttr(dstTag, "texture", "ui/a17_charabig_image03.g1t");
    SetXmlAttr(dstTag, "texture_index", "0");
    SetXmlAttr(dstTag, "uvwh", " 0, 120, 1024, 576");
    xml.replace(b0, b1 - b0, dstTag);
    Log("[XML] uis_a17_battle_characutin.xml: %s -> a17_charabig_image03.g1t (Logy)", dstName);
}

// ============================================================================
// Virtual PAK Image & Handle State
// ============================================================================
struct VirtualOverlay {
    std::string pakInternalPath; // e.g. \Data\Win32\Character\PC09A\PC09A_B_ATTACK_01.elixir.gz
    std::vector<uint8_t> encData;
    uint8_t key[20];
    uint64_t virtualOffset;      // absolute virtual file offset in the PAK
};

struct VirtualPakImage {
    std::string pakNameUpper;
    uint64_t realFileSize = 0;
    uint64_t realDataBase = 0;
    uint64_t virtDataBase = 0;
    uint64_t virtFileSize = 0;
    std::vector<uint8_t> virtHeaderAndIndex; // [0 .. virtDataBase)
    std::vector<VirtualOverlay> overlays;    // sorted by virtualOffset
};

struct OpenVirtualHandle {
    std::shared_ptr<VirtualPakImage> image;
    uint64_t cursor = 0;
};

static std::unordered_map<std::string, std::shared_ptr<VirtualPakImage>> g_pakCache;
static std::unordered_map<HANDLE, OpenVirtualHandle> g_openHandles;

static bool ReadAllFromRealHandle(HANDLE h, uint64_t offset, void* dst, uint32_t size) {
    LARGE_INTEGER li;
    li.QuadPart = static_cast<LONGLONG>(offset);
    if (!g_origSetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    uint8_t* p = static_cast<uint8_t*>(dst);
    uint32_t rem = size;
    while (rem > 0) {
        DWORD got = 0;
        if (!g_origReadFile(h, p, rem, &got, nullptr) || got == 0) return false;
        p += got;
        rem -= got;
    }
    return true;
}

static bool ReadDiskFile(const std::wstring& path, std::vector<uint8_t>& out) {
    HANDLE h = g_origCreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz = {};
    bool ok = g_origGetFileSizeEx(h, &sz) && sz.QuadPart >= 0 && sz.QuadPart < 256 * 1024 * 1024;
    if (ok) {
        out.resize(static_cast<size_t>(sz.QuadPart));
        if (!out.empty()) ok = ReadAllFromRealHandle(h, 0, out.data(), static_cast<uint32_t>(out.size()));
    }
    g_origCloseHandle(h);
    return ok;
}

static void CollectLooseVfsFiles(const std::wstring& dir, const std::string& relPrefix,
                                 std::map<std::string, std::vector<uint8_t>>& outMap) {
    WIN32_FIND_DATAW fd = {};
    HANDLE hFind = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring full = dir + L"\\" + fd.cFileName;
        std::string nameAscii;
        for (const wchar_t* p = fd.cFileName; *p; ++p) nameAscii.push_back(static_cast<char>(*p));
        std::string nextRel = relPrefix + "\\" + nameAscii;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            CollectLooseVfsFiles(full, nextRel, outMap);
        } else {
            std::vector<uint8_t> data;
            if (ReadDiskFile(full, data)) {
                outMap[nextRel] = std::move(data);
            }
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
}

static void CollectFlameuStageFiles(
    const std::string& pakStem,
    std::map<std::string, std::vector<uint8_t>>& files)
{
    if (g_duskStage && (pakStem == "PACK01" || pakStem == "PACK00_01")) {
        // Generated by tools/build_dusk_runtime_package.py, laid out by PAK path.
        const std::wstring dusk = g_exeDir + L"Mods\\PlayableLogy\\DuskStage\\" +
            std::wstring(pakStem.begin(), pakStem.end());
        CollectLooseVfsFiles(dusk, "", files);
        Log("[DuskStage] Prepared %zu files for %s", files.size(), pakStem.c_str());
        return;
    }
    if (!g_mountFlameuStage || (pakStem != "PACK01" && pakStem != "PACK00_01" && pakStem != "PACK00_00")) return;
    const std::wstring root = g_exeDir + L"Mods\\PlayableLogy\\FlameuStage\\";
    if (pakStem == "PACK00_00") {
        if (!g_flameuBattleProbe) return;
        std::vector<uint8_t> geometry, objects;
        const auto arena = root + L"sophie_battle_arena\\BF_POINT25\\";
        if (!ReadDiskFile(arena + L"BF_POINT25.elixir.gz", geometry) || geometry.empty() ||
            !ReadDiskFile(arena + L"BF_POINT25_Obj.elixir.gz", objects) || objects.empty()) return;
        files.emplace("\\Data\\Win32\\Field\\BF_POINT25\\BF_POINT25.elixir.gz", std::move(geometry));
        files.emplace("\\Data\\Win32\\Field\\BF_POINT25\\BF_POINT25_Obj.elixir.gz", std::move(objects));
        Log("[FlameuStage] Prepared BF_POINT25 battle arena archives");
        return;
    }
    // Verify both character packages before offering either to the PAK loader.
    for (const wchar_t* archive : {
            L"PC37\\PC37_MODEL.elixir.gz", L"PC37\\PC37_BASE_MOTION1.elixir.gz",
            L"MOB24A\\MOB24A_MODEL.elixir.gz", L"MOB24A\\MOB24A_BASE_MOTION1.elixir.gz"}) {
        const DWORD attributes = GetFileAttributesW((root + L"assets\\Character\\" + archive).c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) {
            Log("[FlameuStage] Missing required character archive %ls", archive);
            return;
        }
    }

    std::map<std::string, std::vector<uint8_t>> tables;
    for (const char* name : {"Chara.xml", "CharaBase.xml", "CharaDiv.xml",
                             "CharaEffect.xml", "CharaPartsChange.xml"}) {
        const std::wstring filename(name, name + strlen(name));
        std::vector<uint8_t> xml;
        if (!ReadDiskFile(root + L"sophie_character_tables\\" + filename, xml) || xml.empty()) {
            Log("[FlameuStage] Missing required character table %s", name);
            return;
        }
        tables.emplace(std::string("\\Saves\\chara\\") + name, std::move(xml));
    }
    if (pakStem == "PACK00_01") {
        CollectLooseVfsFiles(root + L"assets", "\\Data\\Win32", files);
    } else {
        files = std::move(tables);
        CollectLooseVfsFiles(root + L"sophie_skill_scripts", "\\Event\\skill", files);
        std::vector<uint8_t> shaderRegistry;
        if (GetFileAttributesW((root + L"assets\\Shader\\CharaMTSt2O.g1s").c_str()) != INVALID_FILE_ATTRIBUTES &&
            ReadDiskFile(root + L"sophie_shader.xml", shaderRegistry) && !shaderRegistry.empty()) {
            files.emplace("\\Saves\\shader\\shader.xml", std::move(shaderRegistry));
        }
    }
    Log("[FlameuStage] Prepared %zu files for %s", files.size(), pakStem.c_str());
}

static std::shared_ptr<VirtualPakImage> BuildVirtualPak(const std::string& pakNameUpper, HANDLE hReal) {
    LARGE_INTEGER realSz = {};
    if (!g_origGetFileSizeEx(hReal, &realSz) || realSz.QuadPart < 16) return nullptr;

    PakHeader hdr = {};
    if (!ReadAllFromRealHandle(hReal, 0, &hdr, sizeof(hdr))) return nullptr;
    if (hdr.version != 0x00020000 || hdr.hdrSize != 16 || hdr.count > 200000) return nullptr;

    std::vector<PakEntry> entries(hdr.count);
    if (!ReadAllFromRealHandle(hReal, 16, entries.data(), hdr.count * sizeof(PakEntry))) return nullptr;

    // Collect loose file overrides from Mods\PlayableLogy\VFS\<PAKSTEM>\...
    std::string pakStem = pakNameUpper;
    size_t dot = pakStem.rfind('.');
    if (dot != std::string::npos) pakStem.resize(dot);

    std::map<std::string, std::vector<uint8_t>> modFiles; // pakInternalPath -> plaintext bytes
    std::wstring pakVfsDir = g_vfsRoot + std::wstring(pakStem.begin(), pakStem.end());
    CollectLooseVfsFiles(pakVfsDir, "", modFiles);
    std::map<std::string, std::vector<uint8_t>> flameuFiles;
    CollectFlameuStageFiles(pakStem, flameuFiles);
    // Prefer explicit VFS entries, regardless of filename capitalization.
    std::set<std::string> explicitPaths;
    if (!flameuFiles.empty()) {
        for (const auto& [path, data] : modFiles) explicitPaths.insert(ToLowerAscii(path));
    }

    // Build lookup of existing entries (lowercase path -> index)
    std::unordered_map<std::string, size_t> existingIdx;
    existingIdx.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        existingIdx[ToLowerAscii(DecodePakName(entries[i]))] = i;
    }

    uint64_t realDataBase = 16ULL + static_cast<uint64_t>(hdr.count) * sizeof(PakEntry);
    uint64_t realDataSize = static_cast<uint64_t>(realSz.QuadPart) - realDataBase;

    // Dynamic in-memory XML patches for PACK01.PAK
    if (pakStem == "PACK01") {
        auto readOrigText = [&](const char* path) -> std::string {
            const std::string lowerPath = ToLowerAscii(path);
            const auto staged = flameuFiles.find(path);
            if (staged != flameuFiles.end() && explicitPaths.count(lowerPath) == 0) {
                const auto& xml = staged->second;
                return std::string(reinterpret_cast<const char*>(xml.data()), xml.size());
            }
            auto it = existingIdx.find(lowerPath);
            if (it == existingIdx.end()) return "";
            const PakEntry& e = entries[it->second];
            std::vector<uint8_t> buf(e.size);
            if (!ReadAllFromRealHandle(hReal, realDataBase + e.relOffset, buf.data(), e.size)) return "";
            XorBuffer(buf, e.key);
            return std::string(reinterpret_cast<const char*>(buf.data()), buf.size());
        };
        auto putModText = [&](const char* path, const std::string& txt) {
            if (!txt.empty() && modFiles.find(path) == modFiles.end() &&
                explicitPaths.count(ToLowerAscii(path)) == 0) {
                modFiles[path] = std::vector<uint8_t>(txt.begin(), txt.end());
            }
        };

        if (!g_slot10Mode) {
            if (std::string x = readOrigText("\\Saves\\chara\\Chara.xml"); !x.empty()) {
                PatchCharaXml(x);
                putModText("\\Saves\\chara\\Chara.xml", x);
            }
        }
        if (std::string x = readOrigText("\\Saves\\chara\\CharaBase.xml"); !x.empty()) {
            PatchCharaBaseXml(x);
            putModText("\\Saves\\chara\\CharaBase.xml", x);
        }
        if (std::string x = readOrigText("\\Saves\\chara\\CharaDiv.xml"); !x.empty()) {
            PatchCharaDivXml(x);
            putModText("\\Saves\\chara\\CharaDiv.xml", x);
        }
        if (std::string x = readOrigText("\\Saves\\chara\\CharaWeapon.xml"); !x.empty()) {
            PatchCharaWeaponXml(x);
            putModText("\\Saves\\chara\\CharaWeapon.xml", x);
        }
        if (g_slot10Mode) {
            if (std::string x = readOrigText("\\Saves\\item\\itemData.xml"); !x.empty()) {
                PatchItemDataXml(x);
                putModText("\\Saves\\item\\itemData.xml", x);
            }
            if (std::string x = readOrigText("\\Saves\\systemMessage\\SysMess.xml"); !x.empty()) {
                PatchSysMessXml(x);
                putModText("\\Saves\\systemMessage\\SysMess.xml", x);
            }
            // In 10th-member mode, patch Logy's battle cut-in (index 9) since all other UI XMLs already have Logy at index 9!
            if (std::string x = readOrigText("\\Saves\\ui\\etc\\uis_a17_battle_characutin.xml"); !x.empty()) {
                size_t b0, b1;
                if (FindTagRangeByNeedle(x, "name=\"etc_a17_battle_characutin_0009\"", b0, b1)) {
                    std::string dstTag = x.substr(b0, b1 - b0);
                    SetXmlAttr(dstTag, "texture", "ui/a17_charabig_image03.g1t");
                    SetXmlAttr(dstTag, "texture_index", "0");
                    SetXmlAttr(dstTag, "uvwh", " 0, 120, 1024, 576");
                    x.replace(b0, b1 - b0, dstTag);
                    putModText("\\Saves\\ui\\etc\\uis_a17_battle_characutin.xml", x);
                    Log("[XML] SLOT10: patched etc_a17_battle_characutin_0009 -> Logy portrait");
                }
            }
            // Point Logy's 5 Alchemic Sword large item card entries (0271..0275) from placeholder 000 -> 271..275
            if (std::string x = readOrigText("\\Saves\\ui\\etc\\uis_a17_item_l.xml"); !x.empty()) {
                int patched = 0;
                for (int imgNo = 271; imgNo <= 275; ++imgNo) {
                    char needle[64], tex[64];
                    snprintf(needle, sizeof(needle), "name=\"etc_a17_item_l_%04d\"", imgNo);
                    snprintf(tex, sizeof(tex), "ui/a17_item_l_%03d.g1t", imgNo);
                    size_t b0, b1;
                    if (FindTagRangeByNeedle(x, needle, b0, b1)) {
                        std::string dstTag = x.substr(b0, b1 - b0);
                        SetXmlAttr(dstTag, "texture", tex);
                        x.replace(b0, b1 - b0, dstTag);
                        ++patched;
                    }
                }
                if (patched > 0) {
                    putModText("\\Saves\\ui\\etc\\uis_a17_item_l.xml", x);
                    Log("[XML] SLOT10: patched %d entries in uis_a17_item_l.xml (0271..0275 -> Logy Alchemic Swords)", patched);
                }
            }

            // Clone battle skill scripts Skill_PARTY_JULIO_*.ebd -> Skill_PARTY_LOGIX_*.ebd
            // and item-use scripts SKILL_COMMON_SYSTEM_ITEMUSE_PC04A_*.ebd -> ..._PC09A_*.ebd
            // so Logy can execute normal attacks, skills, supports, burst, and battle items cleanly!
            int clonedSkills = 0;
            for (const auto& e : entries) {
                std::string origPath = DecodePakName(e);
                std::string newPath;
                size_t p1 = origPath.find("Skill_PARTY_JULIO_");
                size_t p2 = origPath.find("SKILL_COMMON_SYSTEM_ITEMUSE_PC04A_");
                if (p1 != std::string::npos) {
                    newPath = origPath;
                    newPath.replace(p1, strlen("Skill_PARTY_JULIO_"), "Skill_PARTY_LOGIX_");
                } else if (p2 != std::string::npos) {
                    newPath = origPath;
                    newPath.replace(p2, strlen("SKILL_COMMON_SYSTEM_ITEMUSE_PC04A_"), "SKILL_COMMON_SYSTEM_ITEMUSE_PC09A_");
                }
                if (!newPath.empty() && modFiles.find(newPath) == modFiles.end()) {
                    std::vector<uint8_t> buf(e.size);
                    if (ReadAllFromRealHandle(hReal, realDataBase + e.relOffset, buf.data(), e.size)) {
                        XorBuffer(buf, e.key);
                        modFiles[newPath] = std::move(buf);
                        ++clonedSkills;
                    }
                }
            }
            Log("[VFS] SLOT10: cloned %d battle skill & item-use .ebd scripts for PARTY_LOGIX / PC09A", clonedSkills);
        } else {
            if (std::string x = readOrigText("\\Saves\\ui\\etc\\uis_a17_charabig_image.xml"); !x.empty()) {
                char dst[64]; snprintf(dst, sizeof(dst), "etc_a17_charabig_image_%04d", g_slot.index);
                CopyImageAttrs(x, "etc_a17_charabig_image_0009", dst, "uis_a17_charabig_image.xml");
                putModText("\\Saves\\ui\\etc\\uis_a17_charabig_image.xml", x);
            }
            if (std::string x = readOrigText("\\Saves\\ui\\etc\\uis_a17_battle_timecard.xml"); !x.empty()) {
                char dst[64]; snprintf(dst, sizeof(dst), "etc_a17_battle_timecard_%04d", g_slot.index);
                CopyImageAttrs(x, "etc_a17_battle_timecard_0009", dst, "uis_a17_battle_timecard.xml");
                putModText("\\Saves\\ui\\etc\\uis_a17_battle_timecard.xml", x);
            }
            if (std::string x = readOrigText("\\Saves\\ui\\etc\\uis_a17_battle_characutin.xml"); !x.empty()) {
                PatchBattleCutinXml(x);
                putModText("\\Saves\\ui\\etc\\uis_a17_battle_characutin.xml", x);
            }
            if (std::string x = readOrigText("\\Saves\\ui\\gen_styles\\uis_gen_a17_sub_status.xml"); !x.empty()) {
                char dst1[64], dst2[64];
                snprintf(dst1, sizeof(dst1), "gen_a17_sub_status01_ph01__xLIST%02d", g_slot.index);
                snprintf(dst2, sizeof(dst2), "gen_a17_sub_status01_ph02__xLIST%02d", g_slot.index);
                CopyImageAttrs(x, "gen_a17_sub_status01_ph01__xLIST09", dst1, "uis_gen_a17_sub_status.xml");
                CopyImageAttrs(x, "gen_a17_sub_status01_ph02__xLIST09", dst2, "uis_gen_a17_sub_status.xml");
                putModText("\\Saves\\ui\\gen_styles\\uis_gen_a17_sub_status.xml", x);
            }
            if (std::string x = readOrigText("\\Saves\\ui\\gen_styles\\uis_gen_a17_battle.xml"); !x.empty()) {
                char dstA[64], dstD[64];
                snprintf(dstA, sizeof(dstA), "gen_a17_battle02_image_a__xLIST%02d", g_slot.index + 1);
                snprintf(dstD, sizeof(dstD), "gen_a17_battle02_image_d__xLIST%02d", g_slot.index + 1);
                CopyImageAttrs(x, "gen_a17_battle02_image_a__xLIST10", dstA, "uis_gen_a17_battle.xml");
                CopyImageAttrs(x, "gen_a17_battle02_image_d__xLIST10", dstD, "uis_gen_a17_battle.xml");
                putModText("\\Saves\\ui\\gen_styles\\uis_gen_a17_battle.xml", x);
            }
            if (std::string x = readOrigText("\\Saves\\ui\\gen_styles\\uis_gen_a17_chara_name.xml"); !x.empty()) {
                char dst1[64], dst2[64];
                snprintf(dst1, sizeof(dst1), "gen_a17_chara_name01__xLIST%02d", g_slot.index + 1);
                snprintf(dst2, sizeof(dst2), "gen_a17_chara_name02__xLIST%02d", g_slot.index + 1);
                CopyImageAttrs(x, "gen_a17_chara_name01__xLIST10", dst1, "uis_gen_a17_chara_name.xml");
                CopyImageAttrs(x, "gen_a17_chara_name02__xLIST10", dst2, "uis_gen_a17_chara_name.xml");
                putModText("\\Saves\\ui\\gen_styles\\uis_gen_a17_chara_name.xml", x);
            }
        }
    }

    for (auto& [path, data] : flameuFiles) {
        if (explicitPaths.count(ToLowerAscii(path)) == 0) {
            modFiles.try_emplace(path, std::move(data));
        }
    }
    if (modFiles.empty()) {
        return nullptr; // No overrides for this PAK!
    }

    auto img = std::make_shared<VirtualPakImage>();
    img->pakNameUpper = pakNameUpper;
    img->realFileSize = static_cast<uint64_t>(realSz.QuadPart);
    img->realDataBase = realDataBase;

    // First pass: append any new entries to `entries` so we know final `virtDataBase`
    std::vector<std::pair<size_t, std::string>> patchList;
    for (auto& kv : modFiles) {
        std::string lo = ToLowerAscii(kv.first);
        auto it = existingIdx.find(lo);
        if (it != existingIdx.end()) {
            patchList.push_back({ it->second, kv.first });
        } else {
            PakEntry ne = {};
            // Deterministic non-zero 20-byte XOR key
            for (int k = 0; k < 20; ++k) ne.key[k] = static_cast<uint8_t>(0x35 + ((k * 17) & 0x7F));
            EncodePakName(ne, kv.first);
            ne.flags = 0;
            size_t newIdx = entries.size();
            entries.push_back(ne);
            existingIdx[lo] = newIdx;
            patchList.push_back({ newIdx, kv.first });
        }
    }

    hdr.count = static_cast<uint32_t>(entries.size());
    img->virtDataBase = 16ULL + static_cast<uint64_t>(entries.size()) * sizeof(PakEntry);

    // Place all overlaid/injected file blobs right after the real data region!
    uint64_t nextRelOffset = realDataSize;
    for (auto& p : patchList) {
        size_t idx = p.first;
        const std::string& path = p.second;
        auto& plain = modFiles[path];

        VirtualOverlay ov;
        ov.pakInternalPath = path;
        memcpy(ov.key, entries[idx].key, 20);
        ov.encData = std::move(plain);
        XorBuffer(ov.encData, ov.key);
        ov.virtualOffset = img->virtDataBase + nextRelOffset;

        entries[idx].size = static_cast<uint32_t>(ov.encData.size());
        entries[idx].relOffset = static_cast<uint32_t>(nextRelOffset);

        nextRelOffset += ov.encData.size();
        img->overlays.push_back(std::move(ov));
    }

    img->virtFileSize = img->virtDataBase + nextRelOffset;
    img->virtHeaderAndIndex.resize(static_cast<size_t>(img->virtDataBase));
    memcpy(img->virtHeaderAndIndex.data(), &hdr, sizeof(hdr));
    memcpy(img->virtHeaderAndIndex.data() + 16, entries.data(), entries.size() * sizeof(PakEntry));

    // Reset real handle cursor to 0 before returning to game!
    LARGE_INTEGER zero = {};
    g_origSetFilePointerEx(hReal, zero, nullptr, FILE_BEGIN);

    Log("[VFS] Mounted Virtual PAK %s: %u entries (%zu overlays, virtSize=%llu)",
        pakNameUpper.c_str(), hdr.count, img->overlays.size(),
        static_cast<unsigned long long>(img->virtFileSize));
    return img;
}

static bool ExtractPakFileName(const std::string& path, std::string& pakUpperOut) {
    size_t pos = path.find_last_of("\\/");
    std::string base = (pos == std::string::npos) ? path : path.substr(pos + 1);
    std::string up = ToUpperAscii(base);
    if (up.size() >= 8 && up.compare(0, 4, "PACK") == 0 && up.compare(up.size() - 4, 4, ".PAK") == 0) {
        pakUpperOut = up;
        return true;
    }
    return false;
}

static void TryTrackPakHandle(HANDLE h, const std::string& pathAscii) {
    if (!g_enabled || h == INVALID_HANDLE_VALUE) return;
    std::string pakUpper;
    if (!ExtractPakFileName(pathAscii, pakUpper)) return;

    EnterCriticalSection(&g_cs);
    std::shared_ptr<VirtualPakImage> img;
    auto it = g_pakCache.find(pakUpper);
    if (it != g_pakCache.end()) {
        img = it->second;
    } else {
        img = BuildVirtualPak(pakUpper, h);
        g_pakCache[pakUpper] = img; // cache nullptr too if no overlays for this PAK
    }
    if (img) {
        g_openHandles[h] = OpenVirtualHandle{ img, 0 };
    }
    LeaveCriticalSection(&g_cs);
}

// ============================================================================
// Hooked Win32 File I/O Functions
// ============================================================================
static bool ResolveSoundRedirectW(const std::string& asciiPath, std::wstring& outPath) {
    std::string lo = ToLowerAscii(asciiPath);
    // Normalize forward slashes to backslashes for matching
    for (char& c : lo) if (c == '/') c = '\\';
    const char* suffixes[4] = {
        "\\englishvoice\\series15000.fp",
        "\\englishvoice\\series15000.fpl",
        "\\voice\\series15000.fp",
        "\\voice\\series15000.fpl",
    };
    const wchar_t* targets[4] = {
        L"Sound\\EnglishVoice\\Series15000.fp",
        L"Sound\\EnglishVoice\\Series15000.fpl",
        L"Sound\\Voice\\Series15000.fp",
        L"Sound\\Voice\\Series15000.fpl",
    };
    for (int i = 0; i < 4; ++i) {
        size_t slen = strlen(suffixes[i]);
        if (lo.size() >= slen && lo.compare(lo.size() - slen, slen, suffixes[i]) == 0) {
            if (g_duskStage || (g_mountFlameuStage && g_flameuBattleProbe)) {
                // The additive package ships the import's own bank; its voice IDs
                // differ from the probe's.
                const std::wstring voice = g_exeDir + (g_duskStage
                    ? L"Mods\\PlayableLogy\\DuskStage\\sophie_voice\\"
                    : L"Mods\\PlayableLogy\\FlameuStage\\sophie_voice\\")
                    + (i < 2 ? L"EnglishVoice\\" : L"Voice\\");
                if (GetFileAttributesW((voice + L"Series15000.fp").c_str()) != INVALID_FILE_ATTRIBUTES &&
                    GetFileAttributesW((voice + L"Series15000.fpl").c_str()) != INVALID_FILE_ATTRIBUTES) {
                    outPath = voice + (i % 2 == 0 ? L"Series15000.fp" : L"Series15000.fpl");
                    return true;
                }
            }
            std::wstring cand = g_vfsRoot + targets[i];
            if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) {
                outPath = cand;
                return true;
            }
        }
    }
    return false;
}

static bool ResolveFallenRuinsBgm(const std::string& path, std::wstring& outPath) {
    if (!g_inFallenRuins.load() && !g_flameuBattleRequested.load()) return false;
    std::string normalized = ToLowerAscii(path);
    std::replace(normalized.begin(), normalized.end(), '\\', '/');
    const auto sound = normalized.rfind("sound/bgm/");
    if (sound == std::string::npos) return false;
    const auto track = normalized.substr(sound + sizeof("sound/bgm/") - 1);
    if (g_flameuBattleRequested.load()) {
        Log("[FlameuStage] BGM request %s", track.c_str());
        if (track == "bt_boss_usually01.kvs") {
            auto theme = g_exeDir + L"Data\\Win32\\Sound\\BGM\\pack01\\a15_song_lastboss01.kvs";
            if (GetFileAttributesW(theme.c_str()) != INVALID_FILE_ATTRIBUTES) {
                outPath = std::move(theme);
                Log("[FlameuStage] Battle BGM redirected to a15_song_lastboss01.kvs");
                return true;
            }
        }
    }
    if (!g_inFallenRuins.load()) return false;
    if (track != "fm_palace01.kvs" && track != "fm_palace02.kvs") return false;
    auto bundled = g_exeDir + L"Data\\Win32\\Sound\\BGM\\pack01\\a15_fm_last01.kvs";
    if (GetFileAttributesW(bundled.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
    outPath = std::move(bundled);
    Log("[FallenRuins] BGM redirected %s -> a15_fm_last01.kvs", path.c_str());
    return true;
}

static void SidecarOnSaveFileOpen(const std::string& path, bool isWrite);

static HANDLE WINAPI Hook_CreateFileW(
    LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes, HANDLE hTemplateFile)
{
    std::wstring redirected;
    LPCWSTR openName = lpFileName;
    std::string asciiPath;
    if (lpFileName) {
        for (const wchar_t* p = lpFileName; *p; ++p) asciiPath.push_back(*p < 128 ? static_cast<char>(*p) : '?');
        if ((dwDesiredAccess & GENERIC_READ) && !(dwDesiredAccess & GENERIC_WRITE)) {
            if (ResolveFallenRuinsBgm(asciiPath, redirected)) {
                openName = redirected.c_str();
            } else if (ResolveSoundRedirectW(asciiPath, redirected)) {
                openName = redirected.c_str();
                Log("[VFS-Voice] Redirected %s -> VFS Series15000", asciiPath.c_str());
            }
        }
    }
    HANDLE h = g_origCreateFileW(openName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                 dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    if (h != INVALID_HANDLE_VALUE && lpFileName && openName == lpFileName) {
        if (dwDesiredAccess & GENERIC_WRITE) {
            SidecarOnSaveFileOpen(asciiPath, true);
        } else if (dwDesiredAccess & GENERIC_READ) {
            SidecarOnSaveFileOpen(asciiPath, false);
            TryTrackPakHandle(h, asciiPath);
        }
    }
    return h;
}

static HANDLE WINAPI Hook_CreateFileA(
    LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes, HANDLE hTemplateFile)
{
    if (lpFileName && (dwDesiredAccess & GENERIC_READ) && !(dwDesiredAccess & GENERIC_WRITE)) {
        std::wstring redirected;
        if (ResolveFallenRuinsBgm(lpFileName, redirected)) {
            return g_origCreateFileW(redirected.c_str(), dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                     dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        }
        if (ResolveSoundRedirectW(lpFileName, redirected)) {
            Log("[VFS-Voice] Redirected(A) %s -> VFS Series15000", lpFileName);
            return g_origCreateFileW(redirected.c_str(), dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                     dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
        }
    }
    HANDLE h = g_origCreateFileA(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                                 dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
    if (h != INVALID_HANDLE_VALUE && lpFileName) {
        if (dwDesiredAccess & GENERIC_WRITE) {
            SidecarOnSaveFileOpen(lpFileName, true);
        } else if (dwDesiredAccess & GENERIC_READ) {
            SidecarOnSaveFileOpen(lpFileName, false);
            TryTrackPakHandle(h, lpFileName);
        }
    }
    return h;
}

static BOOL WINAPI Hook_GetFileSizeEx(HANDLE hFile, PLARGE_INTEGER lpFileSize) {
    EnterCriticalSection(&g_cs);
    auto it = g_openHandles.find(hFile);
    if (it != g_openHandles.end()) {
        if (lpFileSize) lpFileSize->QuadPart = static_cast<LONGLONG>(it->second.image->virtFileSize);
        LeaveCriticalSection(&g_cs);
        return TRUE;
    }
    LeaveCriticalSection(&g_cs);
    return g_origGetFileSizeEx(hFile, lpFileSize);
}

static BOOL WINAPI Hook_SetFilePointerEx(
    HANDLE hFile, LARGE_INTEGER liDistanceToMove, PLARGE_INTEGER lpNewFilePointer, DWORD dwMoveMethod)
{
    EnterCriticalSection(&g_cs);
    auto it = g_openHandles.find(hFile);
    if (it != g_openHandles.end()) {
        int64_t base = 0;
        if (dwMoveMethod == FILE_BEGIN)        base = 0;
        else if (dwMoveMethod == FILE_CURRENT) base = static_cast<int64_t>(it->second.cursor);
        else if (dwMoveMethod == FILE_END)     base = static_cast<int64_t>(it->second.image->virtFileSize);
        int64_t next = base + liDistanceToMove.QuadPart;
        if (next < 0) next = 0;
        it->second.cursor = static_cast<uint64_t>(next);
        if (lpNewFilePointer) lpNewFilePointer->QuadPart = next;
        LeaveCriticalSection(&g_cs);
        return TRUE;
    }
    LeaveCriticalSection(&g_cs);
    return g_origSetFilePointerEx(hFile, liDistanceToMove, lpNewFilePointer, dwMoveMethod);
}

static BOOL WINAPI Hook_ReadFile(
    HANDLE hFile, LPVOID lpBuffer, DWORD nNumberOfBytesToRead,
    LPDWORD lpNumberOfBytesRead, LPOVERLAPPED lpOverlapped)
{
    std::shared_ptr<VirtualPakImage> img;
    uint64_t startPos = 0;
    bool tracked = false;

    EnterCriticalSection(&g_cs);
    auto it = g_openHandles.find(hFile);
    if (it != g_openHandles.end()) {
        tracked = true;
        img = it->second.image;
        if (lpOverlapped) {
            startPos = (static_cast<uint64_t>(lpOverlapped->OffsetHigh) << 32) | lpOverlapped->Offset;
        } else {
            startPos = it->second.cursor;
        }
    }
    LeaveCriticalSection(&g_cs);

    if (!tracked) {
        return g_origReadFile(hFile, lpBuffer, nNumberOfBytesToRead, lpNumberOfBytesRead, lpOverlapped);
    }

    uint64_t cur = startPos;
    uint32_t rem = nNumberOfBytesToRead;
    uint8_t* dst = static_cast<uint8_t*>(lpBuffer);
    uint32_t totalRead = 0;

    uint64_t realRegionEnd = img->virtDataBase + (img->realFileSize - img->realDataBase);

    while (rem > 0 && cur < img->virtFileSize) {
        if (cur < img->virtDataBase) {
            // 1. Virtual Header + Index Table
            uint64_t avail = img->virtDataBase - cur;
            uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(rem, avail));
            memcpy(dst, img->virtHeaderAndIndex.data() + cur, take);
            cur += take; dst += take; rem -= take; totalRead += take;
        } else if (cur < realRegionEnd) {
            // 2. Unmodified real PAK data region
            uint64_t avail = realRegionEnd - cur;
            uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(rem, avail));
            uint64_t realOff = img->realDataBase + (cur - img->virtDataBase);
            EnterCriticalSection(&g_cs);
            bool ok = ReadAllFromRealHandle(hFile, realOff, dst, take);
            LeaveCriticalSection(&g_cs);
            if (!ok) break;
            cur += take; dst += take; rem -= take; totalRead += take;
        } else {
            // 3. Overlaid / injected virtual file blobs
            bool served = false;
            for (const auto& ov : img->overlays) {
                uint64_t ovEnd = ov.virtualOffset + ov.encData.size();
                if (cur >= ov.virtualOffset && cur < ovEnd) {
                    {
                        static std::set<std::string> s_loggedOv;
                        if (ov.pakInternalPath.find("AREA_13") != std::string::npos ||
                            ov.pakInternalPath.find("BF_POINT25") != std::string::npos ||
                            ov.pakInternalPath.find("C_SPHERE") != std::string::npos ||
                            ov.pakInternalPath.find("FieldMap") != std::string::npos ||
                            ov.pakInternalPath.find("\\PC37\\") != std::string::npos ||
                            ov.pakInternalPath.find("\\MOB24A\\") != std::string::npos) {
                            if (s_loggedOv.insert(ov.pakInternalPath).second) {
                                Log("[VFS-Read] game is reading overlay %s", ov.pakInternalPath.c_str());
                            }
                        }
                    }
                    uint64_t rel = cur - ov.virtualOffset;
                    uint32_t take = static_cast<uint32_t>(std::min<uint64_t>(rem, ovEnd - cur));
                    memcpy(dst, ov.encData.data() + rel, take);
                    cur += take; dst += take; rem -= take; totalRead += take;
                    served = true;
                    break;
                }
            }
            if (!served) break;
        }
    }

    if (!lpOverlapped) {
        EnterCriticalSection(&g_cs);
        auto it2 = g_openHandles.find(hFile);
        if (it2 != g_openHandles.end()) it2->second.cursor = cur;
        LeaveCriticalSection(&g_cs);
    } else if (lpOverlapped->hEvent) {
        SetEvent(lpOverlapped->hEvent);
    }

    if (lpNumberOfBytesRead) *lpNumberOfBytesRead = totalRead;
    return TRUE;
}

static BOOL WINAPI Hook_CloseHandle(HANDLE hObject) {
    EnterCriticalSection(&g_cs);
    g_openHandles.erase(hObject);
    LeaveCriticalSection(&g_cs);
    return g_origCloseHandle(hObject);
}

// ============================================================================
// PE IAT Patcher
// ============================================================================
static bool PatchIat(HMODULE hMod, const char* dllName, const char* funcName, void* newFn, void** outOrig) {
    if (!hMod) return false;
    auto base = reinterpret_cast<BYTE*>(hMod);
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return false;
    auto imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);

    for (; imp->Name; ++imp) {
        const char* curDll = reinterpret_cast<const char*>(base + imp->Name);
        if (_stricmp(curDll, dllName) != 0) continue;

        auto origThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(
            base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        auto iatThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);

        for (; origThunk->u1.AddressOfData; ++origThunk, ++iatThunk) {
            if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
            auto ibn = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            if (strcmp(reinterpret_cast<const char*>(ibn->Name), funcName) == 0) {
                void** slot = reinterpret_cast<void**>(&iatThunk->u1.Function);
                DWORD oldProt = 0;
                if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                    if (outOrig) *outOrig = *slot;
                    *slot = newFn;
                    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
                    return true;
                }
            }
        }
    }
    return false;
}

extern "C" __declspec(dllexport) void WINAPI ModPostLoad() {
    if (!g_csInit) {
        InitializeCriticalSection(&g_cs);
        g_csInit = true;
    }
    g_exeDir = GetExeDirW();
    g_vfsRoot = g_exeDir + L"Mods\\PlayableLogy\\VFS\\";

    std::wstring logPath = g_exeDir + L"Mods\\PlayableLogy.log";
    g_log = _wfopen(logPath.c_str(), L"w");
    Log("[PlayableLogy] Initializing Atelier Sophie DX Playable Logy Mod...");

    LoadConfig();
    if (!g_enabled) {
        Log("[PlayableLogy] Mod disabled via PlayableLogy.ini");
        return;
    }

    HMODULE exe = GetModuleHandleW(nullptr);
    bool ok = true;
    ok &= PatchIat(exe, "KERNEL32.dll", "CreateFileW",      reinterpret_cast<void*>(&Hook_CreateFileW),      reinterpret_cast<void**>(&g_origCreateFileW));
    ok &= PatchIat(exe, "KERNEL32.dll", "CreateFileA",      reinterpret_cast<void*>(&Hook_CreateFileA),      reinterpret_cast<void**>(&g_origCreateFileA));
    ok &= PatchIat(exe, "KERNEL32.dll", "ReadFile",         reinterpret_cast<void*>(&Hook_ReadFile),         reinterpret_cast<void**>(&g_origReadFile));
    ok &= PatchIat(exe, "KERNEL32.dll", "SetFilePointerEx", reinterpret_cast<void*>(&Hook_SetFilePointerEx), reinterpret_cast<void**>(&g_origSetFilePointerEx));
    ok &= PatchIat(exe, "KERNEL32.dll", "GetFileSizeEx",    reinterpret_cast<void*>(&Hook_GetFileSizeEx),    reinterpret_cast<void**>(&g_origGetFileSizeEx));
    ok &= PatchIat(exe, "KERNEL32.dll", "CloseHandle",      reinterpret_cast<void*>(&Hook_CloseHandle),      reinterpret_cast<void**>(&g_origCloseHandle));

    Log("[PlayableLogy] IAT hooks installed: %s (CFW=%p CFA=%p RF=%p SFPE=%p GFSE=%p CH=%p)",
        ok ? "OK" : "PARTIAL",
        (void*)g_origCreateFileW, (void*)g_origCreateFileA, (void*)g_origReadFile,
        (void*)g_origSetFilePointerEx, (void*)g_origGetFileSizeEx, (void*)g_origCloseHandle);
}

// ============================================================================
// Runtime Decrypted .text Discovery Scanner (for 10th Party Member Restoration)
// ============================================================================
static void RunBattleTablePreflight() {
    const std::wstring path = g_exeDir + L"Mods\\BattleTablePreflight.bin";
    std::vector<uint8_t> plan;
    if (!ReadDiskFile(path, plan)) {
        Log("[BattleTablePreflight] Missing BattleTablePreflight.bin");
        return;
    }
    const auto* image = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    // Optional. When present, the appended monster records are loaded,
    // relocated, verified, and copied into the scratch tables, then released.
    std::vector<uint8_t> monsters;
    const bool haveMonsters = ReadDiskFile(g_exeDir + L"Mods\\BattleMonsterImage.bin", monsters);
    std::vector<std::string> notes;
    const char* error = BattleTablePreflight::Run(plan, image, nt->OptionalHeader.SizeOfImage,
                                                  haveMonsters ? &monsters : nullptr, &notes);
    if (error) {
        Log("[BattleTablePreflight] Failed: %s", error);
        return;
    }
    for (const auto& note : notes) Log("[BattleTablePreflight] Verified %s", note.c_str());
    Log("[BattleTablePreflight] Live references and bounds match, scratch table copies verified%s",
        haveMonsters ? " (including appended monsters)" : " (no monster image)");
}

// Writes the in-memory .text section once the game has decrypted it, for
// offline disassembly. The output is a local diagnostic: never distribute it.
static void DumpDecryptedText() {
    const auto base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto* sections = IMAGE_FIRST_SECTION(nt);
    for (unsigned index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
        const auto& section = sections[index];
        if (memcmp(section.Name, ".text", 6) != 0) continue;
        const uint8_t* start = base + section.VirtualAddress;
        const size_t size = section.Misc.VirtualSize;
        if (!BattleTablePreflight::Readable(start, size)) {
            Log("[TextDump] .text is not fully readable");
            return;
        }
        const std::wstring path = g_exeDir + L"Mods\\SophieText.bin";
        FILE* output = _wfopen(path.c_str(), L"wb");
        if (!output) {
            Log("[TextDump] Could not create SophieText.bin");
            return;
        }
        const size_t written = fwrite(start, 1, size, output);
        fclose(output);
        Log("[TextDump] Wrote %zu of %zu bytes from RVA 0x%08x", written, size,
            static_cast<unsigned>(section.VirtualAddress));
        return;
    }
    Log("[TextDump] Missing .text section");
}

static void RunBattleTableScan() {
    const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    const auto* sections = IMAGE_FIRST_SECTION(nt);
    const IMAGE_SECTION_HEADER* text = nullptr;
    for (unsigned index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
        if (memcmp(sections[index].Name, ".text", 6) == 0) {
            text = &sections[index];
            break;
        }
    }
    if (!text) {
        Log("[BattleTableScan] Missing .text section");
        return;
    }

    const std::wstring path = g_exeDir + L"Mods\\PlayableLogy_battle_tables.csv";
    FILE* output = _wfopen(path.c_str(), L"w");
    if (!output) {
        Log("[BattleTableScan] Could not open the report");
        return;
    }

    struct Table {
        const char* name;
        uint32_t rva;
        uint32_t stride;
        uint32_t count;
    };
    constexpr Table tables[] = {
        {"formation", 0x008d7560, 0x5c, 451},
        {"formation_names", 0x00d9a0a0, 8, 451},
        {"monster_jp", 0x00e59d00, 0x38, 177},
        {"monster_en", 0x00e5c950, 0x38, 177},
        {"monster_sc", 0x00e5f5a0, 0x38, 177},
        {"monster_tc", 0x00e621f0, 0x38, 177},
        {"monster_names", 0x00e64e40, 8, 177},
        {"skill_jp", 0x00e7fe40, 0x70, 0x2d5},
        {"skill_en", 0x00e94a80, 0x70, 0x2d5},
        {"skill_sc", 0x00ea96c0, 0x70, 0x2d5},
        {"skill_tc", 0x00ebe300, 0x70, 0x2d5},
    };
    const auto* code = reinterpret_cast<const uint8_t*>(base + text->VirtualAddress);
    const auto length = static_cast<size_t>(text->Misc.VirtualSize);
    fprintf(output, "table,table_offset,opcode_rva,function_start,function_end,instruction_bytes\n");
    size_t hits = 0;
    std::set<std::pair<uint32_t, uint32_t>> functionRanges;
    for (size_t i = 1; i + 5 <= length; ++i) {
        const uint8_t op = code[i - 1];
        if ((op != 0x8d && op != 0x8b && op != 0x89 && op != 0x3b && op != 0x39)
                || (code[i] & 0xc7) != 0x05) {
            continue;
        }
        int32_t displacement = 0;
        memcpy(&displacement, code + i + 1, sizeof(displacement));
        const int64_t target = static_cast<int64_t>(text->VirtualAddress)
            + static_cast<int64_t>(i) + 5 + displacement;
        for (const auto& table : tables) {
            if (target < table.rva || target >= table.rva + table.stride * table.count) continue;
            DWORD64 imageBase = 0;
            const auto* function = RtlLookupFunctionEntry(
                base + text->VirtualAddress + i - 1, &imageBase, nullptr);
            if (!function || imageBase != base) continue;
            const uint32_t opcodeRva = text->VirtualAddress + static_cast<uint32_t>(i - 1);
            if (opcodeRva < function->BeginAddress || opcodeRva + 6 > function->EndAddress) continue;
            fprintf(output, "%s,0x%llx,0x%08x,0x%08lx,0x%08lx,",
                    table.name, static_cast<unsigned long long>(target - table.rva),
                    opcodeRva, function->BeginAddress, function->EndAddress);
            for (size_t byte = i - 1; byte < i + 5; ++byte) fprintf(output, "%02x", code[byte]);
            fprintf(output, "\n");
            ++hits;
            if (target == table.rva && function->BeginAddress >= text->VirtualAddress
                    && function->EndAddress - text->VirtualAddress <= length) {
                functionRanges.emplace(function->BeginAddress, function->EndAddress);
            }
        }
    }
    fclose(output);
    const std::wstring directory = g_exeDir + L"Mods\\BattleTableFunctions";
    if (!CreateDirectoryW(directory.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
        Log("[BattleTableScan] Wrote %zu references. Could not create the function directory.", hits);
        return;
    }
    size_t written = 0;
    for (const auto& range : functionRanges) {
        wchar_t filename[32] = {};
        swprintf(filename, std::size(filename), L"dump_%06x.bin", range.first);
        const std::wstring dumpPath = directory + L"\\" + filename;
        FILE* dump = _wfopen(dumpPath.c_str(), L"wb");
        if (!dump) continue;
        const size_t bytes = range.second - range.first;
        const size_t count = fwrite(reinterpret_cast<const void*>(base + range.first), 1, bytes, dump);
        const int closeStatus = fclose(dump);
        if (count == bytes && closeStatus == 0) ++written;
    }
    Log("[BattleTableScan] Wrote %zu candidate references and %zu of %zu function dumps",
        hits, written, functionRanges.size());
}

static void RunDiagScan() {
    std::wstring diagPath = g_exeDir + L"Mods\\PlayableLogy_diag.log";
    FILE* df = _wfopen(diagPath.c_str(), L"w");
    if (!df) return;

    auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    auto sec = IMAGE_FIRST_SECTION(nt);
    uintptr_t textStart = base + sec[0].VirtualAddress;
    size_t textSize = sec[0].Misc.VirtualSize;

    fprintf(df, "Base=0x%llx .text=0x%llx size=0x%zx\n",
            (unsigned long long)base, (unsigned long long)textStart, textSize);

    struct Target { const char* name; uint32_t rva; };
    static const Target kTargets[] = {
        { "CharaWeapon_xml", 0x00a9af78 },
        { "SysMess_xml",     0x00a18308 },
    };

    const uint8_t* code = reinterpret_cast<const uint8_t*>(textStart);
    for (const auto& t : kTargets) {
        uintptr_t tgtVa = base + t.rva;
        fprintf(df, "\n=== Target %s (RVA 0x%08x) ===\n", t.name, t.rva);
        int hits = 0;
        for (size_t i = 2; i + 5 < textSize; ++i) {
            // Check ModRM rip-relative (mod=00, rm=101 -> (b & 0xc7) == 0x05)
            // preceded by common x64 opcodes (8d LEA, 8b MOV, 89 MOV, 39/3b CMP, ff CALL/JMP)
            if ((code[i] & 0xc7) != 0x05) continue;
            uint8_t op = code[i - 1];
            if (op != 0x8d && op != 0x8b && op != 0x89 && op != 0x3b && op != 0x39 && op != 0x03) continue;
            int32_t disp = 0;
            memcpy(&disp, code + i + 1, 4);
            uintptr_t rip = textStart + i + 5;
            if (rip + disp == tgtVa) {
                ++hits;
                uint32_t insRva = static_cast<uint32_t>(sec[0].VirtualAddress + i - 2);
                DWORD64 imgBaseOut = 0;
                PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(textStart + i, &imgBaseOut, nullptr);
                uint32_t fnBegin = rf ? rf->BeginAddress : 0;
                uint32_t fnEnd   = rf ? rf->EndAddress   : 0;
                fprintf(df, "  XREF #%d at RVA 0x%08x (func 0x%08x..0x%08x, len=%u)\n",
                        hits, insRva, fnBegin, fnEnd, fnEnd - fnBegin);
                // Dump full enclosing function (up to 640 bytes) around the xref
                uint32_t dumpStart = fnBegin ? fnBegin : ((insRva > 64) ? (insRva - 64) : 0);
                uint32_t dumpEnd = fnEnd ? fnEnd : (dumpStart + 320);
                if (dumpEnd - dumpStart > 3072) dumpEnd = dumpStart + 3072;
                fprintf(df, "    BYTES @ 0x%08x: ", dumpStart);
                const uint8_t* p = reinterpret_cast<const uint8_t*>(base + dumpStart);
                for (uint32_t k = 0; k < dumpEnd - dumpStart; ++k) {
                    fprintf(df, "%02x", p[k]);
                }
                fprintf(df, "\n");
                if (hits >= 16) break;
            }
        }
        if (hits == 0) fprintf(df, "  (no direct RIP xrefs)\n");
    }
    // Stage 2: Dump targeted decrypted code slices + callers of 0x2d6750 / 0x2d6770
    auto dumpRange = [&](const char* label, uint32_t rvaStart, uint32_t len) {
        fprintf(df, "\n=== DUMP %s (RVA 0x%08x, len=%u) ===\n", label, rvaStart, len);
        const uint8_t* p = reinterpret_cast<const uint8_t*>(base + rvaStart);
        for (uint32_t i = 0; i < len; i += 32) {
            fprintf(df, "0x%08x: ", rvaStart + i);
            uint32_t n = (i + 32 <= len) ? 32 : (len - i);
            for (uint32_t j = 0; j < n; ++j) fprintf(df, "%02x", p[i + j]);
            fprintf(df, "\n");
        }
    };

    // Stage 5 (equipment analysis): raw dumps of equip-related functions
    auto rawDump = [&](uint32_t rva, uint32_t len) {
        wchar_t path[MAX_PATH];
        swprintf(path, MAX_PATH, L"%lsMods\\dump_%06x.bin", g_exeDir.c_str(), rva);
        FILE* f = _wfopen(path, L"wb");
        if (f) { fwrite(reinterpret_cast<const void*>(base + rva), 1, len, f); fclose(f); }
    };
    rawDump(0x003f9700, 0x0500); // GrowManager (Lv 20+ growth exp, points, and node purchase levels)

    const uint32_t callTargets[] = { 0x003ce600 };
    for (uint32_t ct : callTargets) {
        fprintf(df, "\n=== CALLERS of 0x%08x ===\n", ct);
        int chits = 0;
        for (size_t i = 0; i + 5 < textSize; ++i) {
            if (code[i] != 0xe8) continue;
            int32_t rel = 0;
            memcpy(&rel, code + i + 1, 4);
            uint32_t dest = static_cast<uint32_t>(sec[0].VirtualAddress + i + 5 + rel);
            if (dest == ct) {
                ++chits;
                uint32_t callerRva = static_cast<uint32_t>(sec[0].VirtualAddress + i);
                DWORD64 ib = 0;
                PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(textStart + i, &ib, nullptr);
                uint32_t fnBegin = rf ? rf->BeginAddress : 0;
                uint32_t fnEnd   = rf ? rf->EndAddress   : 0;
                fprintf(df, "  CALL #%d at 0x%08x (func 0x%08x..0x%08x, len=%u)\n",
                        chits, callerRva, fnBegin, fnEnd, fnEnd - fnBegin);
                if (fnBegin && fnEnd > fnBegin) {
                    uint32_t dlen = std::min<uint32_t>(fnEnd - fnBegin, 2048);
                    fprintf(df, "    BYTES @ 0x%08x: ", fnBegin);
                    const uint8_t* p = reinterpret_cast<const uint8_t*>(base + fnBegin);
                    for (uint32_t k = 0; k < dlen; ++k) fprintf(df, "%02x", p[k]);
                    fprintf(df, "\n");
                }
            }
        }
    }

    fclose(df);
    Log("[PlayableLogy] DiagScan complete -> Mods\\PlayableLogy_diag.log");
}

// ============================================================================
// True 10th Party Member Restoration (PARTY_LOGIX = 9)
// ============================================================================
static uintptr_t g_exeBase = 0;
static uint8_t*  g_trampPool = nullptr;
static size_t    g_trampUsed = 0;

static bool PatchBytesVerified(uint32_t rva, const uint8_t* expected, const uint8_t* replacement, size_t len, const char* label) {
    uint8_t* addr = reinterpret_cast<uint8_t*>(g_exeBase + rva);
    if (memcmp(addr, expected, len) != 0) {
        Log("[Slot10] SKIP %s @ 0x%08x (bytes mismatch)", label, rva);
        return false;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(addr, len, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    memcpy(addr, replacement, len);
    VirtualProtect(addr, len, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), addr, len);
    Log("[Slot10] Patched %s @ 0x%08x", label, rva);
    return true;
}

static bool RegisterFlameuTestEncounter() {
    if (!g_mountFlameuStage) return false;
    std::map<std::string, std::vector<uint8_t>> tables;
    CollectFlameuStageFiles("PACK01", tables);
    if (tables.empty()) return false;

    constexpr uint32_t formationRva = 0x008d841c;
    constexpr uint32_t statsRva = 0x00e53160;
    constexpr int originalFormation[] = {
        41, 1, 0, 1, 1, 69, 1, -1, 0, -1, 0, -1, -1, -1,
        -1, 0, 0, 0, 0, 0, -1, 0, 0
    };
    constexpr int flameuFormation[] = {
        41, 1, 4, 1, 1, 176, 1, -1, 0, -1, 0, -1, -1, -1,
        -1, 0, 0, 0, 0, 0, -1, 0, 0
    };
    constexpr int originalStats[] = {1, 20, 5, 6, 6};
    const std::wstring stage = g_exeDir + L"Mods\\PlayableLogy\\FlameuStage\\";
    std::vector<uint8_t> formation, stats;
    if (!ReadDiskFile(stage + L"sophie_test_formation.bin", formation) ||
        formation.size() != sizeof(flameuFormation) ||
        memcmp(formation.data(), flameuFormation, sizeof(flameuFormation)) != 0 ||
        !ReadDiskFile(stage + L"sophie_test_stats.bin", stats) ||
        stats.size() != sizeof(originalStats)) {
        Log("[FlameuStage] Missing or incompatible test encounter records");
        return false;
    }

    const auto* originalFormationBytes = reinterpret_cast<const uint8_t*>(originalFormation);
    const auto* originalStatsBytes = reinterpret_cast<const uint8_t*>(originalStats);
    if (memcmp(reinterpret_cast<const void*>(g_exeBase + formationRva),
               originalFormationBytes, sizeof(originalFormation)) != 0 ||
        memcmp(reinterpret_cast<const void*>(g_exeBase + statsRva),
               originalStatsBytes, sizeof(originalStats)) != 0) {
        Log("[FlameuStage] Test encounter slot or reserve stats do not match this build");
        return false;
    }
    if (!PatchBytesVerified(statsRva, originalStatsBytes, stats.data(), stats.size(),
                            "Flameu reserve monster stats")) return false;
    if (!PatchBytesVerified(formationRva, originalFormationBytes, formation.data(),
                            formation.size(), "Flameu test encounter formation")) {
        PatchBytesVerified(statsRva, stats.data(), originalStatsBytes, stats.size(),
                           "Restore reserve monster stats");
        return false;
    }

    // First pointer in each localized monster 176 record is its display name.
    static constexpr struct {
        uint32_t nameRva;
        uint32_t originalStringRva;
        const char* name;
    } names[] = {
        {0x00e5c380, 0x008d0650, u8"フラメウ"},
        {0x00e5efd0, 0x008d1388, "Flameu"},
        {0x00e61c20, 0x008d1388, u8"芙拉梅乌"},
        {0x00e64870, 0x008d1388, u8"芙拉梅烏"},
    };
    for (const auto& entry : names) {
        const uintptr_t original = g_exeBase + entry.originalStringRva;
        const auto replacement = reinterpret_cast<uintptr_t>(entry.name);
        PatchBytesVerified(entry.nameRva, reinterpret_cast<const uint8_t*>(&original),
                           reinterpret_cast<const uint8_t*>(&replacement), sizeof(replacement),
                           "Flameu monster display name");
    }
    Log("[FlameuStage] Registered test group 41 -> monster 176");
    return true;
}

struct FlameuProbeCommand {
    uint32_t words[16];
};

static FlameuProbeCommand g_flameuSpawnCommand = {};
static bool g_flameuSpawnRequested = false;
static bool g_flameuActorObserved = false;
static bool g_flameuInInteractionRange = false;

// Allocate an executable trampoline containing `stolenLen` original bytes + 14-byte abs jump back.
// NOTE: `stolenLen` MUST NOT contain RIP-relative instructions!
static void* InstallDetour(uint32_t rva, void* hookFn, size_t stolenLen, const char* label) {
    if (!g_trampPool) {
        g_trampPool = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!g_trampPool) return nullptr;
    }
    if (stolenLen < 14 || g_trampUsed + stolenLen + 32 > 65536) return nullptr;

    uint8_t* target = reinterpret_cast<uint8_t*>(g_exeBase + rva);
    uint8_t* tramp  = g_trampPool + g_trampUsed;
    g_trampUsed = (g_trampUsed + stolenLen + 16 + 15) & ~size_t(15);

    memcpy(tramp, target, stolenLen);
    // Append: FF 25 00 00 00 00 <target + stolenLen>
    tramp[stolenLen + 0] = 0xFF;
    tramp[stolenLen + 1] = 0x25;
    memset(tramp + stolenLen + 2, 0, 4);
    uint64_t backAddr = reinterpret_cast<uint64_t>(target + stolenLen);
    memcpy(tramp + stolenLen + 6, &backAddr, 8);

    DWORD oldProt = 0;
    if (!VirtualProtect(target, stolenLen, PAGE_EXECUTE_READWRITE, &oldProt)) return nullptr;
    target[0] = 0xFF;
    target[1] = 0x25;
    memset(target + 2, 0, 4);
    uint64_t dstAddr = reinterpret_cast<uint64_t>(hookFn);
    memcpy(target + 6, &dstAddr, 8);
    for (size_t i = 14; i < stolenLen; ++i) target[i] = 0x90;
    VirtualProtect(target, stolenLen, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), target, stolenLen);
    FlushInstructionCache(GetCurrentProcess(), tramp, stolenLen + 14);
    Log("[Slot10] Detoured %s @ 0x%08x (stolen=%zu)", label, rva, stolenLen);
    return tramp;
}

using LoadMonsterMove = void(__fastcall*)(int, int, int, int, const char*);
static LoadMonsterMove g_origLoadMonsterMove = nullptr;
static bool g_flameuMoveBankReady = false;
struct FlameuMove {
    int sophieSkillId;
    const char* sourceName;
    const char* script;
};

// Escha & Logy DX level 99 English skill records 361, 438, and 365.
static constexpr FlameuMove kFlameuMoves[] = {
    {368, "Sterilize", "skill/Skill_MONSTER_RESERVE_45_0.ebd"},
    {371, "Genesis Thorns", "skill/Skill_MONSTER_RESERVE_45_1.ebd"},
    {369, "Falling Needles", "skill/Skill_MONSTER_RESERVE_45_2.ebd"},
};

static void __fastcall Hook_FlameuMove(int kind, int monster, int slot, int variant, const char* path) {
    if (g_flameuMoveBankReady && kind != 0 && monster == 176 && !path &&
        slot >= 0 && static_cast<size_t>(slot) < std::size(kFlameuMoves)) {
        path = kFlameuMoves[slot].script;
        Log("[FlameuStage] Routed move slot %d to %s", slot, path);
    }
    g_origLoadMonsterMove(kind, monster, slot, variant, path);
}

struct FlameuAiBank {
    const int (*normal)[8];
    const int (*alternate)[8];
    int slots[10];
};

// Native rule type 2 with zero condition is a chance check. Both contexts
// use only the mounted action slots, with an unconditional fallback.
static constexpr int kFlameuProbeRules[][8] = {
    {2, 0, 0, 0, 30, 2, -1, 0},
    {2, 0, 0, 0, 45, 1, -1, 0},
    {2, 0, 0, 0, 100, 0, -1, 0},
    {-1, 0, 0, 0, 0, 0, 0, 0},
};
static constexpr FlameuAiBank kFlameuProbeAi = {
    kFlameuProbeRules, kFlameuProbeRules, {0, 1, 2}
};
static_assert(offsetof(FlameuAiBank, slots) == 0x10);
static_assert(sizeof(FlameuAiBank) == 0x38);

static void InstallFlameuMoveBank() {
    if (!g_flameuBattleProbe) return;
    const auto scripts = g_exeDir + L"Mods\\PlayableLogy\\FlameuStage\\sophie_skill_scripts\\";
    for (const auto& move : kFlameuMoves) {
        const std::string name = move.script + sizeof("skill/") - 1;
        std::vector<uint8_t> script;
        if (!ReadDiskFile(scripts + std::wstring(name.begin(), name.end()), script) || script.empty()) {
            Log("[FlameuStage] Missing move script %s", move.script);
            return;
        }
    }

    constexpr uint32_t loaderRva = 0x0041d450;
    constexpr uint8_t loaderSignature[] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10,
        0x48, 0x89, 0x74, 0x24, 0x18
    };
    constexpr uint32_t moveBankRva = 0x00e70c30;
    constexpr int originalMoves[] = {0, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1};
    static_assert(std::size(kFlameuMoves) <= std::size(originalMoves));
    int flameuMoves[std::size(originalMoves)];
    std::fill(std::begin(flameuMoves), std::end(flameuMoves), -1);
    for (size_t slot = 0; slot < std::size(kFlameuMoves); ++slot) {
        flameuMoves[slot] = kFlameuMoves[slot].sophieSkillId;
    }
    constexpr uint32_t aiPointerRva = 0x00e531c0;
    const uintptr_t originalAi = g_exeBase + 0x00e58888;
    const uintptr_t probeAi = reinterpret_cast<uintptr_t>(&kFlameuProbeAi);
    if (memcmp(reinterpret_cast<const void*>(g_exeBase + loaderRva),
               loaderSignature, sizeof(loaderSignature)) != 0 ||
        memcmp(reinterpret_cast<const void*>(g_exeBase + moveBankRva),
               originalMoves, sizeof(originalMoves)) != 0 ||
        *reinterpret_cast<const uintptr_t*>(g_exeBase + aiPointerRva) != originalAi) {
        Log("[FlameuStage] Move bank or action loader did not match this build");
        return;
    }

    g_origLoadMonsterMove = reinterpret_cast<LoadMonsterMove>(
        InstallDetour(loaderRva, reinterpret_cast<void*>(&Hook_FlameuMove),
                      sizeof(loaderSignature), "Flameu move routing"));
    if (!g_origLoadMonsterMove) return;
    const auto* original = reinterpret_cast<const uint8_t*>(originalMoves);
    const auto* moves = reinterpret_cast<const uint8_t*>(flameuMoves);
    if (!PatchBytesVerified(moveBankRva, original, moves, sizeof(flameuMoves), "Flameu move bank")) return;
    if (!PatchBytesVerified(aiPointerRva, reinterpret_cast<const uint8_t*>(&originalAi),
                            reinterpret_cast<const uint8_t*>(&probeAi), sizeof(probeAi),
                            "Flameu action rules")) {
        PatchBytesVerified(moveBankRva, moves, original, sizeof(originalMoves), "Restore reserve move bank");
        return;
    }
    g_flameuMoveBankReady = true;
}

// Install a tiny 14-byte jump-only wrapper that remaps ecx==9 -> ecx=4 and jumps to `target + 14`?
// Even simpler: for functions whose first 14 bytes contain a RIP-relative LEA (like 0x2d6260..0x2d6750),
// we don't even need to relocate RIP-relative bytes! Instead, we write a tiny stub in our trampoline
// that checks `if (ecx == 9) ecx = 4;`? No, we can't overwrite the RIP-relative LEA without relocating it,
// UNLESS we replace the WHOLE tiny getter (which is only 20-80 bytes!) OR relocate the single RIP disp32!
// Even cleaner: we have the exact assembly of every getter — we can implement the 10-entry replacement
// cleanly in C++ and jump straight to it (no trampoline needed for pure getters)!

#pragma pack(push, 1)
struct PartyInitInfo {
    uint32_t gender;        // +0x00: 0=Male, 1=Female
    uint32_t initLv;        // +0x04
    uint32_t initExp;       // +0x08
    uint32_t hp;            // +0x0c
    uint32_t mp;            // +0x10
    uint32_t lp;            // +0x14
    uint32_t atk;           // +0x18
    uint32_t def;           // +0x1c
    uint32_t spd;           // +0x20
    uint32_t dmgMin;        // +0x24
    uint32_t dmgMax;        // +0x28
    uint32_t breakHp;       // +0x2c
    uint32_t breakRec;      // +0x30
    uint32_t breakAutoHeal; // +0x34
    int32_t  equip[9];      // +0x38..+0x5b (weapon, armor, 7 acc/item slots)
    uint32_t pad5c;         // +0x5c
    uint64_t growthPtr;     // +0x60
};
#pragma pack(pop)
static_assert(sizeof(PartyInitInfo) == 0x68, "PartyInitInfo must be 0x68 bytes");

static PartyInitInfo g_logyInitInfo = {};

static void WriteAbsJmp(uint32_t rva, void* fn, const char* label) {
    uint8_t* target = reinterpret_cast<uint8_t*>(g_exeBase + rva);
    DWORD oldProt = 0;
    if (!VirtualProtect(target, 14, PAGE_EXECUTE_READWRITE, &oldProt)) return;
    target[0] = 0xFF;
    target[1] = 0x25;
    memset(target + 2, 0, 4);
    uint64_t dst = reinterpret_cast<uint64_t>(fn);
    memcpy(target + 6, &dst, 8);
    VirtualProtect(target, 14, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), target, 14);
    Log("[Slot10] Replaced %s @ 0x%08x", label, rva);
}

// Helper: build a trampoline that relocates a single RIP-relative disp32 instruction if present,
// OR for the skill-table helpers (0x2d6260, 0x2d62b0, 0x2d6500, 0x2d6550, 0x2d65a0, 0x2d6600, 0x2d6660, 0x2d6690, 0x2d66f0),
// notice EVERY ONE of them starts with:
//   +0: 83 f9 08       cmp ecx, 8
//   +3: 77 XX          ja  fail
//   +5: 48 63 c1       movsxd rax, ecx  (or 48 63 c9)
//   +8: 4c/48 8d XX .. lea reg, [rip + disp32]  (7 bytes -> ends at +15!)
//   +15: mov reg, [reg + rax*8]  (4 bytes -> ends at +19!)
// Look! If we overwrite +0..+14 with a jump to our stub, our stub simply does:
//   if (ecx == 9) ecx = 4;
//   if ((unsigned)ecx > 8) goto fail;
//   reg = ((void**)(g_exeBase + 0xe7cea0))[ecx];
//   jump to target + 19!!
// Wait — even simpler: we can just copy bytes [+0..+19] into a tiny generated assembly stub in g_trampPool
// that first does `cmp ecx, 9; jne +5; mov ecx, 4;` and then executes the relocated original [+0..+19] and jumps to target+19!
static int32_t g_lastSkillQueryPartyId = -1;

static bool InstallId9ToId4SkillWrapper(uint32_t rva, const char* label) {
    if (!g_trampPool) {
        g_trampPool = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!g_trampPool) return false;
    }
    uint8_t* target = reinterpret_cast<uint8_t*>(g_exeBase + rva);
    // Verify signature: 83 f9 08 77 XX 48 63 (c1|c9) (4c|48) 8d
    if (target[0] != 0x83 || target[1] != 0xF9 || target[2] != 0x08 || target[3] != 0x77 ||
        target[5] != 0x48 || target[6] != 0x63 || target[9] != 0x8D) {
        Log("[Slot10] SKIP skill wrapper %s @ 0x%08x (sig mismatch)", label, rva);
        return false;
    }
    uint8_t* stub = g_trampPool + g_trampUsed;
    g_trampUsed = (g_trampUsed + 112 + 15) & ~size_t(15);

    uint8_t* p = stub;
    // 0. Record queried partyId so GetSkillName can return Logy's own skill names without altering Julio's
    //    48 b8 <addr>   movabs rax, &g_lastSkillQueryPartyId
    //    89 08          mov dword ptr [rax], ecx
    *p++ = 0x48; *p++ = 0xB8;
    uint64_t pidAddr = reinterpret_cast<uint64_t>(&g_lastSkillQueryPartyId);
    memcpy(p, &pidAddr, 8); p += 8;
    *p++ = 0x89; *p++ = 0x08;

    // 1. if (ecx == 9) ecx = 4;
    //    83 f9 09  cmp ecx, 9
    //    75 05     jne +5
    //    b9 04 00 00 00  mov ecx, 4
    *p++ = 0x83; *p++ = 0xF9; *p++ = 0x09;
    *p++ = 0x75; *p++ = 0x05;
    *p++ = 0xB9; *p++ = 0x04; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;

    // 2. cmp ecx, 8; jbe +14; jmp abs (failAddr)
    uint64_t failAddr = reinterpret_cast<uint64_t>(target + 5 + static_cast<int8_t>(target[4]));
    *p++ = 0x83; *p++ = 0xF9; *p++ = 0x08;
    *p++ = 0x76; *p++ = 0x0E; // jbe skip_fail
    *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
    memcpy(p, &failAddr, 8); p += 8;

    // 3. movsxd rax/rcx, ecx (3 bytes from target+5)
    memcpy(p, target + 5, 3); p += 3;

    // 4. Replace `lea reg, [rip + disp32]` (target+8..+15) with `movabs reg, 0x140e7cea0`!
    // Check ModRM reg field at target[10]: (modrm >> 3) & 7, plus REX.R at target[8] & 4
    uint8_t rex = target[8];
    uint8_t modrm = target[10];
    uint8_t regNum = ((modrm >> 3) & 7) | ((rex & 4) ? 8 : 0);
    // movabs r64, imm64 -> REX.W (0x48 | (regNum >= 8 ? 1 : 0)), opcode (0xB8 + (regNum & 7)), imm64
    *p++ = static_cast<uint8_t>(0x48 | (regNum >= 8 ? 1 : 0));
    *p++ = static_cast<uint8_t>(0xB8 + (regNum & 7));
    uint64_t tblAddr = g_exeBase + 0x00e7cea0;
    memcpy(p, &tblAddr, 8); p += 8;

    // 5. Jump back to target + 15
    uint64_t contAddr = reinterpret_cast<uint64_t>(target + 15);
    *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
    memcpy(p, &contAddr, 8); p += 8;

    FlushInstructionCache(GetCurrentProcess(), stub, static_cast<size_t>(p - stub));
    WriteAbsJmp(rva, stub, label);
    return true;
}

// Pure C++ replacements for the clean leaf getters!
static const char* Hook_GetPartyTagName(int id) {
    if (id == 9) return "PARTY_LOGIX";
    if (static_cast<unsigned>(id) <= 8) {
        auto tbl = reinterpret_cast<const char* const*>(g_exeBase + 0x00e72130);
        return tbl[id];
    }
    return reinterpret_cast<const char*>(g_exeBase + 0x00a0a1d0);
}

static const char* Hook_GetShortJpName(int id) {
    if (id == 9) return "\xE3\x83\xAD\xE3\x82\xB8\xE3\x83\xBC"; // ロジー (UTF-8)
    if (static_cast<unsigned>(id) <= 8) {
        auto tbl = reinterpret_cast<const char* const*>(g_exeBase + 0x00e72180);
        return tbl[id];
    }
    return reinterpret_cast<const char*>(g_exeBase + 0x00a0a1d0);
}

static int Hook_GetGender(int id) {
    if (id == 9) return 0; // Male
    if (static_cast<unsigned>(id) > 8) return -1;
    auto tbl = reinterpret_cast<const PartyInitInfo*>(g_exeBase + 0x00e71c40);
    return static_cast<int>(tbl[id].gender);
}

static const char* Hook_GetLocalizedName(int id) {
    using PFN_LangCheck = bool(*)();
    auto isJP = reinterpret_cast<PFN_LangCheck>(g_exeBase + 0x005ebc20);
    auto isEN = reinterpret_cast<PFN_LangCheck>(g_exeBase + 0x005ebc10);
    auto isTC = reinterpret_cast<PFN_LangCheck>(g_exeBase + 0x005ebc40);
    auto isSC = reinterpret_cast<PFN_LangCheck>(g_exeBase + 0x005ebc50);
    if (id == 9) {
        if (isJP()) return "\xE3\x83\xAD\xE3\x82\xB8\xE3\x83\xBC"; // ロジー
        if (isEN()) return "Logy";
        if (isTC()) return "\xE7\xBE\x85\xE5\x90\x89";             // 羅吉
        if (isSC()) return "\xE7\xBD\x97\xE5\x90\x89";             // 罗吉
        return "Logy";
    }
    if (static_cast<unsigned>(id) > 8) return reinterpret_cast<const char*>(g_exeBase + 0x00a0a1d0);
    if (isJP()) return reinterpret_cast<const char* const*>(g_exeBase + 0x00e71ff0)[id];
    if (isEN()) return reinterpret_cast<const char* const*>(g_exeBase + 0x00e72040)[id];
    if (isTC()) return reinterpret_cast<const char* const*>(g_exeBase + 0x00e72090)[id];
    if (isSC()) return reinterpret_cast<const char* const*>(g_exeBase + 0x00e720e0)[id];
    return reinterpret_cast<const char* const*>(g_exeBase + 0x00e71ff0)[id];
}

static PartyInitInfo* Hook_GetInitialPartyInfo(PartyInitInfo* out, int id) {
    if (id == 9) {
        *out = g_logyInitInfo;
        return out;
    }
    if (static_cast<unsigned>(id) <= 8) {
        auto tbl = reinterpret_cast<const PartyInitInfo*>(g_exeBase + 0x00e71c40);
        *out = tbl[id];
        return out;
    }
    auto def = reinterpret_cast<const PartyInitInfo*>(g_exeBase + 0x00e79250);
    *out = *def;
    return out;
}

static void* Hook_GetGrowthRatesPtr(int id) {
    if (id == 9) return reinterpret_cast<void*>(g_logyInitInfo.growthPtr);
    if (static_cast<unsigned>(id) <= 8) {
        auto tbl = reinterpret_cast<const PartyInitInfo*>(g_exeBase + 0x00e71c40);
        return reinterpret_cast<void*>(tbl[id].growthPtr);
    }
    return reinterpret_cast<void*>(g_exeBase + 0x00e79f40);
}

static void* Hook_GetSkillTablePtr(int id) {
    g_lastSkillQueryPartyId = id;
    auto tbl = reinterpret_cast<void* const*>(g_exeBase + 0x00e7cea0);
    if (id == 9) return tbl[4]; // Use Julio's skill table entries (plays Logy's PC09A anims!)
    if (static_cast<unsigned>(id) <= 8) return tbl[id];
    return nullptr;
}

using PFN_GetSkillName = const char*(__fastcall*)(int skillId);
static PFN_GetSkillName g_origGetSkillName = nullptr;

static const char* __fastcall Hook_GetSkillName(int skillId) {
    if (g_flameuMoveBankReady && g_flameuBattleRequested.load()) {
        for (const auto& move : kFlameuMoves) {
            if (move.sophieSkillId == skillId) return move.sourceName;
        }
    }
    if (g_lastSkillQueryPartyId == 9) {
        switch (skillId) {
            case 103: return "Blitz Blade";
            case 104: return "Blitz Blade+";
            case 105: return "Steel Breaker";
            case 106: return "Sonic Rush";
            case 107: return "Alchemy Drive";
            case 108: return "Overdrive";
            case 109: return "Tauzent Blitz";
            case 110: return "Tauzent Blitz EX";
            case 111: return "Alchemic Edge";
            case 112: return "Smith's Resolve";
            case 113: return "Tactical Mind";
            case 114: return "Central Training";
            case 119: return "Blitz Slash";
            default: break;
        }
    }
    return g_origGetSkillName(skillId);
}

static uint32_t Hook_GetLevelStat(int id, int level, int stat) {
    if (level < 1 || level > 99 || stat < 3 || stat > 10) return 0;
    const auto* table = reinterpret_cast<const uint32_t*>(g_exeBase + 0x00e721d0);
    const auto readStat = [&](int partyId, int atLevel) {
        return table[(partyId * 100 + atLevel - 1) * 8 + stat - 3];
    };
    if (id == 9) {
        const uint32_t startingStats[] = {
            g_logyInitInfo.hp, g_logyInitInfo.mp, g_logyInitInfo.lp, g_logyInitInfo.atk,
            g_logyInitInfo.def, g_logyInitInfo.spd, g_logyInitInfo.dmgMin, g_logyInitInfo.dmgMax
        };
        // Follow Julio more closely for frontline stats, with Leon contributing
        // equally to the other gains. Anchor the curve to Logy's recruitment stats.
        const int julioWeight = (stat == 3 || stat == 6 || stat == 7) ? 3 : 2;
        const auto growthAt = [&](int atLevel) {
            return static_cast<int>((julioWeight * readStat(4, atLevel) +
                (4 - julioWeight) * readStat(8, atLevel) + 2) / 4);
        };
        const int value = static_cast<int>(startingStats[stat - 3]) +
            growthAt(level) - growthAt(g_logyInitInfo.initLv);
        return static_cast<uint32_t>(std::max(1, value));
    }
    return static_cast<unsigned>(id) <= 8 ? readStat(id, level) : 0;
}

using PFN_InitPartyMemberData = void(*)(int id, void* dst);
static PFN_InitPartyMemberData g_origInitPartyMemberData = nullptr;

static void Hook_InitPartyMemberData(int id, void* dst) {
    if (id == 9) {
        // Initialize all 9 equipment slots & base fields via original using Julio's template (4)
        g_origInitPartyMemberData(4, dst);
        // Apply Logy's custom starting stats (lv 5, exp 145, HP 78, MP 34, LP 32, ATK 28, DEF 18, SPD 16, DMG 7..12)
        auto d = static_cast<uint32_t*>(dst);
        d[0]  = 9;                      // partyId = PARTY_LOGIX
        d[1]  = g_logyInitInfo.initLv;  // level = 5
        d[2]  = g_logyInitInfo.initExp; // exp = 145
        d[3]  = g_logyInitInfo.hp;      // curHP
        d[4]  = g_logyInitInfo.mp;      // curMP
        d[5]  = g_logyInitInfo.lp;      // curLP
        d[6]  = g_logyInitInfo.hp;      // maxHP
        d[7]  = g_logyInitInfo.mp;      // maxMP
        d[8]  = g_logyInitInfo.lp;      // maxLP
        d[9]  = g_logyInitInfo.atk;
        d[10] = g_logyInitInfo.def;
        d[11] = g_logyInitInfo.spd;
        d[12] = g_logyInitInfo.dmgMin;
        d[13] = g_logyInitInfo.dmgMax;
        d[14] = g_logyInitInfo.breakHp;
        d[15] = g_logyInitInfo.breakRec;
        d[16] = g_logyInitInfo.breakAutoHeal;
        // Equip Logy's starter Alchemic Sword (ITEM_PC_09_WEP_00 = 621) instead of Julio's Knight Blade (596)
        auto b = static_cast<uint8_t*>(dst);
        *reinterpret_cast<int16_t*>(b + 0x1be) = 621;
        b[0x3c1] = 1; // joined flag
        Log("[Slot10] Initialized PartyMember[9] (Logy) at %p (lv=%u hp=%u wep=621)", dst, d[1], d[6]);
        return;
    }
    g_origInitPartyMemberData(id, dst);
}

// Isolated Lv 20+ Growth State for Logy (PARTY_LOGIX = 9):
// - g_logyGrowPtsPair: { int16_t spent, int16_t available } (mirrors 0x0119c8c8 + id*4)
// - g_logyGrowExp:     0..2499 toward next Growth Point (mirrors 0x0119ccb0 + id*2)
// - Logy's cloned nodes use IDs 500..563. Native rank and new-flag tables
//   each hold 480 entries, so route Logy's IDs to mod-owned storage.
static constexpr int16_t kStartingGrowPoints = 10;
static int16_t g_logyGrowPtsPair[2] = {0, kStartingGrowPoints}; // [0]=spent, [1]=earned
static int16_t    g_logyGrowExp        = 0;
static constexpr int kLogyGrowNodeBaseIdx = 500;
static constexpr int kLogyGrowNodeMax     = 64;
static int8_t g_logyGrowLevels[kLogyGrowNodeMax] = {};
static bool g_logyGrowViewed[kLogyGrowNodeMax] = {};
static bool g_logyGrowStorageReady = false;
alignas(16) static uint8_t g_logyGrowNodeStorage[kLogyGrowNodeMax][0x68] = {};
static void*      g_logyGrowNodePtrs[kLogyGrowNodeMax] = {};
static uintptr_t  g_logyGrowVec[3] = { 0, 0, 0 };
static bool       g_logyGrowNodesInit = false;

static void ResetLogyGrowState() {
    g_logyGrowPtsPair[0] = 0;
    g_logyGrowPtsPair[1] = kStartingGrowPoints;
    g_logyGrowExp = 0;
    memset(g_logyGrowLevels, 0, sizeof(g_logyGrowLevels));
    memset(g_logyGrowViewed, 0, sizeof(g_logyGrowViewed));
}

static void EnsureLogyGrowNodesCloned() {
    if (g_logyGrowNodesInit || !g_logyGrowStorageReady) return;
    auto ppMgr = reinterpret_cast<uint8_t**>(g_exeBase + 0x0122d5e8);
    if (!*ppMgr) {
        using PFN_InitGrow = void(*)();
        reinterpret_cast<PFN_InitGrow>(g_exeBase + 0x00348820)();
    }
    if (!*ppMgr) return;
    // Julio's read-only GrowNode* vector is at *ppMgr + (4 + 1) * 24
    auto julVec = reinterpret_cast<void* const* const*>(*ppMgr + 5 * 24);
    void* const* first = julVec[0];
    void* const* last  = julVec[1];
    if (!first || last <= first) return;
    size_t count = static_cast<size_t>(last - first);
    if (count > kLogyGrowNodeMax) count = kLogyGrowNodeMax;
    size_t nodes = 0;
    for (size_t i = 0; i < count; ++i) {
        memcpy(g_logyGrowNodeStorage[i], first[i], sizeof(g_logyGrowNodeStorage[i]));
        uint8_t* node = g_logyGrowNodeStorage[i];
        *reinterpret_cast<int32_t*>(node + 0x24) = kLogyGrowNodeBaseIdx + static_cast<int32_t>(i); // isolated nodeIndex
        *reinterpret_cast<int32_t*>(node + 0x28) = 9;                                              // partyId = Logy
        // Rename Skill Extend node display titles to Logy's upgraded skill names (all <=15 chars, inline SSO!)
        int32_t gtype = *reinterpret_cast<int32_t*>(node + 0x20);
        int32_t prm2  = *reinterpret_cast<int32_t*>(node + 0x34);
        // Julio's level-99 event entries are reserved placeholders.
        if (gtype == 5) continue;
        if (gtype == 3) {
            const char* rename = nullptr;
            if      (prm2 == 104) rename = "Blitz Blade+";
            else if (prm2 == 106) rename = "Sonic Rush";
            else if (prm2 == 108) rename = "Overdrive";
            else if (prm2 == 110) rename = "Tauzent Blitz+";
            if (rename) {
                size_t len = strlen(rename);
                memset(node, 0, 16);
                memcpy(node, rename, len);
                *reinterpret_cast<uint64_t*>(node + 0x10) = len;
                *reinterpret_cast<uint64_t*>(node + 0x18) = 15;
            }
        }
        g_logyGrowNodePtrs[nodes++] = node;
    }
    g_logyGrowVec[0] = reinterpret_cast<uintptr_t>(&g_logyGrowNodePtrs[0]);
    g_logyGrowVec[1] = reinterpret_cast<uintptr_t>(&g_logyGrowNodePtrs[nodes]);
    g_logyGrowVec[2] = reinterpret_cast<uintptr_t>(&g_logyGrowNodePtrs[nodes]);
    g_logyGrowNodesInit = true;
    Log("[Slot10] Cloned %zu isolated Lv 20+ Growth Nodes for Logy", nodes);
}

using PFN_AddGrowExp = void(*)(int partyId, int exp);
static PFN_AddGrowExp g_origAddGrowExp = nullptr;
static void Hook_AddGrowExp(int partyId, int exp) {
    if (partyId == 9) {
        if (!g_logyGrowthEnabled) return;
        int total = static_cast<int>(g_logyGrowExp) + exp;
        int gained = total / 2500;
        g_logyGrowExp = static_cast<int16_t>(total - gained * 2500);
        g_logyGrowPtsPair[1] = static_cast<int16_t>(g_logyGrowPtsPair[1] + gained);
        return;
    }
    if (static_cast<unsigned>(partyId) > 8) return;
    g_origAddGrowExp(partyId, exp);
}

static void Hook_AddGrowPts(int partyId, int16_t delta) {
    if (partyId == 9) {
        if (!g_logyGrowthEnabled) return;
        g_logyGrowPtsPair[1] = static_cast<int16_t>(g_logyGrowPtsPair[1] + delta);
        return;
    }
    if (static_cast<unsigned>(partyId) > 8) return;
    auto p = reinterpret_cast<int16_t*>(g_exeBase + 0x0119c8ca + static_cast<ptrdiff_t>(partyId) * 4);
    *p = static_cast<int16_t>(*p + delta);
}

static void Hook_AddGrowField2(int partyId, int16_t delta) {
    if (partyId == 9) {
        if (!g_logyGrowthEnabled) return;
        g_logyGrowPtsPair[0] = static_cast<int16_t>(g_logyGrowPtsPair[0] + delta);
        return;
    }
    if (static_cast<unsigned>(partyId) > 8) return;
    auto p = reinterpret_cast<int16_t*>(g_exeBase + 0x0119c8c8 + static_cast<ptrdiff_t>(partyId) * 4);
    *p = static_cast<int16_t>(*p + delta);
}

using PFN_CheckSkillGrowState = int(*)(int partyId, int skillId);
static PFN_CheckSkillGrowState g_origCheckSkillGrowState = nullptr;
static int Hook_CheckSkillGrowState(int partyId, int skillId) {
    if (partyId == 9) {
        if (!g_logyGrowthEnabled) return -1;
        EnsureLogyGrowNodesCloned();
        void** first = reinterpret_cast<void**>(g_logyGrowVec[0]);
        void** last  = reinterpret_cast<void**>(g_logyGrowVec[1]);
        for (void** it = first; it != last; ++it) {
            const uint8_t* node = static_cast<const uint8_t*>(*it);
            int32_t idx = *reinterpret_cast<const int32_t*>(node + 0x24);
            if (g_logyGrowLevels[idx - kLogyGrowNodeBaseIdx] == 0) continue;
            int32_t type = *reinterpret_cast<const int32_t*>(node + 0x20);
            int32_t prm1 = *reinterpret_cast<const int32_t*>(node + 0x30);
            int32_t prm2 = *reinterpret_cast<const int32_t*>(node + 0x34);
            if (type == 3) {
                if (skillId == prm1) return 1;
                if (skillId == prm2) return 0;
            } else if (type == 4) {
                if (skillId == prm1) return 0;
            }
        }
        return -1;
    }
    if (static_cast<unsigned>(partyId) > 8) return -1;
    return g_origCheckSkillGrowState(partyId, skillId);
}

static void Hook_UpdateGrowExp(int partyId) {
    if (partyId == 9) {
        if (!g_logyGrowthEnabled) return;
        int v = g_logyGrowExp;
        int gained = v / 2500;
        g_logyGrowExp = static_cast<int16_t>(v - gained * 2500);
        g_logyGrowPtsPair[1] = static_cast<int16_t>(g_logyGrowPtsPair[1] + gained);
        return;
    }
    if (static_cast<unsigned>(partyId) > 8) return;
    auto pExp = reinterpret_cast<int16_t*>(g_exeBase + 0x0119ccb0 + static_cast<ptrdiff_t>(partyId) * 2);
    auto pPts = reinterpret_cast<int16_t*>(g_exeBase + 0x0119c8ca + static_cast<ptrdiff_t>(partyId) * 4);
    int v = *pExp;
    int gained = v / 2500;
    *pExp = static_cast<int16_t>(v - gained * 2500);
    *pPts = static_cast<int16_t>(*pPts + gained);
}

static int Hook_GetGrowExp(int partyId) {
    if (partyId == 9) return g_logyGrowthEnabled ? g_logyGrowExp : 0;
    if (static_cast<unsigned>(partyId) > 8) return 0;
    return *reinterpret_cast<const int16_t*>(g_exeBase + 0x0119ccb0 + static_cast<ptrdiff_t>(partyId) * 2);
}

static void* Hook_GetGrowNodeVec(int partyId) {
    if (partyId == 9) {
        EnsureLogyGrowNodesCloned();
        return g_logyGrowVec;
    }
    if (static_cast<unsigned>(partyId) > 8) return g_logyGrowVec;
    auto ppMgr = reinterpret_cast<uint8_t**>(g_exeBase + 0x0122d5e8);
    if (!*ppMgr) {
        using PFN_InitGrow = void(*)();
        reinterpret_cast<PFN_InitGrow>(g_exeBase + 0x00348820)();
    }
    return *ppMgr + static_cast<ptrdiff_t>(partyId + 1) * 24;
}

static void* Hook_GetGrowPtsPtr(int partyId) {
    static int16_t unavailablePoints[2] = {};
    if (partyId == 9 && g_logyGrowthEnabled) return g_logyGrowPtsPair;
    if (static_cast<unsigned>(partyId) > 8) return unavailablePoints;
    return reinterpret_cast<void*>(g_exeBase + 0x0119c8c8 + static_cast<ptrdiff_t>(partyId) * 4);
}

// Dedicated, isolated 0x3d0-byte PartyMember struct for Logy (PARTY_LOGIX = 9).
// Vanilla g_partyMembers at 0x14121e150 only has 9 slots (0..8); 0x1412203a0 is World Map state!
// Keeping Logy in g_logyMember guarantees ZERO memory overlap and ZERO save corruption.
alignas(16) static uint8_t g_logyMember[0x3d0] = {};

static void* GetPartyMemberPtr(int partyId) {
    if (partyId == 9) return g_logyMember;
    if (static_cast<unsigned>(partyId) <= 8) {
        return reinterpret_cast<uint8_t*>(g_exeBase + 0x0121e150) + static_cast<size_t>(partyId) * 0x3d0;
    }
    return nullptr;
}

static void* Hook_GetPartyMemberById(int partyId) {
    return GetPartyMemberPtr(partyId);
}

static bool IsLogyGrowNode(int index) {
    return index >= kLogyGrowNodeBaseIdx && index < kLogyGrowNodeBaseIdx + kLogyGrowNodeMax;
}

static int __fastcall Hook_GetGrowRank(int index) {
    if (IsLogyGrowNode(index)) return g_logyGrowLevels[index - kLogyGrowNodeBaseIdx];
    if (static_cast<unsigned>(index) >= 480) return 0;
    return reinterpret_cast<const int8_t*>(g_exeBase + 0x0119c8f0)[index];
}

static void __fastcall Hook_SetGrowRank(int index, int8_t rank) {
    if (IsLogyGrowNode(index)) g_logyGrowLevels[index - kLogyGrowNodeBaseIdx] = rank;
    else if (static_cast<unsigned>(index) < 480)
        reinterpret_cast<int8_t*>(g_exeBase + 0x0119c8f0)[index] = rank;
}

static bool __fastcall Hook_IsGrowNodeNew(int index) {
    if (IsLogyGrowNode(index)) return !g_logyGrowViewed[index - kLogyGrowNodeBaseIdx];
    return static_cast<unsigned>(index) < 480 &&
        reinterpret_cast<const int8_t*>(g_exeBase + 0x0119cad0)[index] <= 0;
}

static void __fastcall Hook_SetGrowNodeNew(int index, bool isNew) {
    if (IsLogyGrowNode(index)) g_logyGrowViewed[index - kLogyGrowNodeBaseIdx] = !isNew;
    else if (static_cast<unsigned>(index) < 480)
        reinterpret_cast<int8_t*>(g_exeBase + 0x0119cad0)[index] = !isNew;
}

using GrowNodeAction = bool(__fastcall*)(const uint8_t*);
static GrowNodeAction g_origBuyGrowNode = nullptr;
static GrowNodeAction g_origApplyGrowNode = nullptr;
static GrowNodeAction g_origRemoveGrowNode = nullptr;

static int GrowNodeField(const uint8_t* node, size_t offset) {
    int32_t value;
    memcpy(&value, node + offset, sizeof(value));
    return value;
}

static bool HasLogyGrowPoints(const uint8_t* node) {
    return g_logyGrowthEnabled &&
        g_logyGrowPtsPair[1] - g_logyGrowPtsPair[0] >= GrowNodeField(node, 0x38);
}

static void ChangeLogyGrowEffect(const uint8_t* node, int direction) {
    using AddParam = void(__fastcall*)(void*, int, int);
    using RefreshMember = void(__fastcall*)(void*);
    auto addParam = reinterpret_cast<AddParam>(g_exeBase + 0x002d31a0);
    auto refresh = reinterpret_cast<RefreshMember>(g_exeBase + 0x002d3260);
    const int param = GrowNodeField(node, 0x30);
    switch (GrowNodeField(node, 0x20)) {
        case 0:
            addParam(g_logyMember, param + 0x23, direction * GrowNodeField(node, 0x34));
            refresh(g_logyMember);
            break;
        case 1:
            for (int stat = 0x29; stat <= 0x2b; ++stat) {
                addParam(g_logyMember, stat, direction * param);
            }
            refresh(g_logyMember);
            break;
    }
}

static bool __fastcall Hook_BuyGrowNode(const uint8_t* node) {
    const int index = GrowNodeField(node, 0x24);
    if (!IsLogyGrowNode(index)) return g_origBuyGrowNode(node);
    const int rank = Hook_GetGrowRank(index);
    if (!HasLogyGrowPoints(node) || rank >= GrowNodeField(node, 0x3c)) return false;
    ChangeLogyGrowEffect(node, 1);
    Hook_SetGrowRank(index, static_cast<int8_t>(rank + 1));
    Hook_AddGrowField2(9, static_cast<int16_t>(GrowNodeField(node, 0x38)));
    reinterpret_cast<void(__fastcall*)(void*)>(g_exeBase + 0x002d3260)(g_logyMember);
    return true;
}

static bool __fastcall Hook_ApplyGrowNode(const uint8_t* node) {
    const int index = GrowNodeField(node, 0x24);
    if (!IsLogyGrowNode(index)) return g_origApplyGrowNode(node);
    const int rank = Hook_GetGrowRank(index);
    if (rank >= GrowNodeField(node, 0x3c)) return false;
    ChangeLogyGrowEffect(node, 1);
    Hook_SetGrowRank(index, static_cast<int8_t>(rank + 1));
    return true;
}

static bool __fastcall Hook_RemoveGrowNode(const uint8_t* node) {
    const int index = GrowNodeField(node, 0x24);
    if (!IsLogyGrowNode(index)) return g_origRemoveGrowNode(node);
    const int rank = Hook_GetGrowRank(index);
    if (rank <= 0) return false;
    ChangeLogyGrowEffect(node, -1);
    Hook_SetGrowRank(index, static_cast<int8_t>(rank - 1));
    return true;
}

static bool __fastcall Hook_CanAffordGrowNode(const uint8_t* node) {
    const int partyId = GrowNodeField(node, 0x28);
    if (partyId == 9) return HasLogyGrowPoints(node);
    if (static_cast<unsigned>(partyId) > 8) return false;
    const auto* points = static_cast<const int16_t*>(Hook_GetGrowPtsPtr(partyId));
    return points[1] - points[0] >= GrowNodeField(node, 0x38);
}

static void InstallLogyGrowStorage() {
    g_origBuyGrowNode = reinterpret_cast<GrowNodeAction>(
        InstallDetour(0x003f9b40, reinterpret_cast<void*>(&Hook_BuyGrowNode), 15, "GrowMgr::BuyNode"));
    g_origApplyGrowNode = reinterpret_cast<GrowNodeAction>(
        InstallDetour(0x003f9cf0, reinterpret_cast<void*>(&Hook_ApplyGrowNode), 15, "GrowMgr::ApplyNode"));
    g_origRemoveGrowNode = reinterpret_cast<GrowNodeAction>(
        InstallDetour(0x003f99e0, reinterpret_cast<void*>(&Hook_RemoveGrowNode), 15, "GrowMgr::RemoveNode"));
    if (!g_origBuyGrowNode || !g_origApplyGrowNode || !g_origRemoveGrowNode) {
        Log("[Slot10] Logy's growth storage hooks could not be installed");
        return;
    }
    WriteAbsJmp(0x003f9970, reinterpret_cast<void*>(&Hook_GetGrowRank), "GrowMgr::GetNodeRank");
    WriteAbsJmp(0x003f9f20, reinterpret_cast<void*>(&Hook_SetGrowRank), "GrowMgr::SetNodeRank");
    WriteAbsJmp(0x003f9f00, reinterpret_cast<void*>(&Hook_IsGrowNodeNew), "GrowMgr::IsNodeNew");
    WriteAbsJmp(0x003f9f70, reinterpret_cast<void*>(&Hook_SetGrowNodeNew), "GrowMgr::SetNodeNew");
    WriteAbsJmp(0x003f9e40, reinterpret_cast<void*>(&Hook_CanAffordGrowNode), "GrowMgr::CanAffordNode");
    g_logyGrowStorageReady = true;
}

static void Hook_FillActiveBattlePartyPtrs(void** out4) {
    auto active = reinterpret_cast<const int32_t*>(g_exeBase + 0x0118d2e8);
    for (int i = 0; i < 4; ++i) {
        out4[i] = GetPartyMemberPtr(active[i]);
    }
}

static void* Hook_GetJoinedPartyMember(int rosterSlot) {
    if (static_cast<unsigned>(rosterSlot) > 11) return nullptr;
    auto joined = reinterpret_cast<const int32_t*>(g_exeBase + 0x0118d2b8);
    return GetPartyMemberPtr(joined[rosterSlot]);
}

static void Hook_FillJoinedPartyMemberPtrs(void** out12) {
    auto joined = reinterpret_cast<const int32_t*>(g_exeBase + 0x0118d2b8);
    for (int i = 0; i < 12; ++i) {
        out12[i] = GetPartyMemberPtr(joined[i]);
    }
}

static void EnsureRamItemDataPatched() {
    static bool s_itemDataPatched = false;
    if (s_itemDataPatched) return;
    uintptr_t itemMgr = *reinterpret_cast<uintptr_t*>(g_exeBase + 0x0117aff0);
    if (!itemMgr) return;
    uint8_t* items = *reinterpret_cast<uint8_t**>(itemMgr);
    if (!items) return;
    int enabled = 0;
    for (int i = 0; i <= 0x3b2; ++i) {
        uint8_t* it = items + static_cast<size_t>(i) * 0x268;
        if (i >= 576 && i <= 625) {
            // Character-specific weapons: only Logy's 5 dedicated Alchemic Swords (621..625) are equippable by PC09
            it[0xa0 + 9] = (i >= 621 && i <= 625) ? 1 : 0;
        } else {
            // Unconditionally copy Julio's (PC04) canEquip/canUse byte at +0xa4 -> Logy (PC09) at +0xa9
            // (overwrites uninitialized 0xab MSVC heap fill bytes across armor, accessories & battle items)
            it[0xa0 + 9] = it[0xa0 + 4];
        }
        if (it[0xa0 + 9] != 0) ++enabled;
    }

    // Populate Logy's 5 dedicated Alchemic Swords (ITEM_PC_09_WEP_00..04 = 621..625) in RAM ItemData
    // All 5 names are <= 15 ASCII chars so they fit directly in MSVC's inline SSO std::string buffer!
    static const char* kLogySwordNames[5] = {
        "Alchemic Sword",  // 621 (Ingot)
        "Metal Sword",     // 622 (Stahl Metal)
        "Elemental Sword", // 623 (Silvalia)
        "Astral Blade",    // 624 (Rubilium)
        "Tauzent Blitz",   // 625 (Harmonium)
    };
    static const uint32_t kLogySwordIcons[5] = { 271, 272, 273, 274, 275 };
    for (int k = 0; k < 5; ++k) {
        uint8_t* jul = items + static_cast<size_t>(596 + k) * 0x268;
        uint8_t* log = items + static_cast<size_t>(621 + k) * 0x268;
        // Write inline SSO std::string at +0x000 (buf[16], size at +0x10, cap=15 at +0x18)
        const char* nm = kLogySwordNames[k];
        size_t len = strlen(nm);
        memset(log, 0, 16);
        memcpy(log, nm, len);
        *reinterpret_cast<uint64_t*>(log + 0x10) = len;
        *reinterpret_cast<uint64_t*>(log + 0x18) = 15;
        // Copy balanced weapon stats, cost, level, shapeType, and icons from Julio's 5 sword tiers
        *reinterpret_cast<uint32_t*>(log + 0x020) = kLogySwordIcons[k];                       // ImageNo
        *reinterpret_cast<uint32_t*>(log + 0x028) = *reinterpret_cast<uint32_t*>(jul + 0x028); // cost
        *reinterpret_cast<uint32_t*>(log + 0x058) = *reinterpret_cast<uint32_t*>(jul + 0x058); // level
        *reinterpret_cast<uint32_t*>(log + 0x068) = *reinterpret_cast<uint32_t*>(jul + 0x068); // shapeType (6)
        *reinterpret_cast<uint32_t*>(log + 0x0b0) = *reinterpret_cast<uint32_t*>(jul + 0x0b0); // HP
        *reinterpret_cast<uint32_t*>(log + 0x0bc) = *reinterpret_cast<uint32_t*>(jul + 0x0bc); // ATK
        *reinterpret_cast<uint32_t*>(log + 0x0c8) = *reinterpret_cast<uint32_t*>(jul + 0x0c8); // DamageMin
        *reinterpret_cast<uint32_t*>(log + 0x0cc) = *reinterpret_cast<uint32_t*>(jul + 0x0cc); // DamageMax
        for (int p = 0; p < 9; ++p) log[0xa0 + p] = 0;
        log[0xa0 + 9] = 1;
    }

    // Patch Logy's 5 Blacksmith Weapon Recipes in .data (0xe34f70..0xe3541f, stride 0xf0)
    // Copies Julio's 5 Ingot-progression recipes (0xe33800) while preserving itemId 621..625!
    {
        uint8_t* julRec = reinterpret_cast<uint8_t*>(g_exeBase + 0x00e33800);
        uint8_t* logRec = reinterpret_cast<uint8_t*>(g_exeBase + 0x00e34f70);
        DWORD oldProt = 0;
        if (VirtualProtect(logRec, 5 * 0xf0, PAGE_READWRITE, &oldProt)) {
            for (int k = 0; k < 5; ++k) {
                memcpy(logRec + k * 0xf0, julRec + k * 0xf0, 0xf0);
                *reinterpret_cast<int32_t*>(logRec + k * 0xf0) = 621 + k;
            }
            VirtualProtect(logRec, 5 * 0xf0, oldProt, &oldProt);
            Log("[Slot10] Patched 5 Blacksmith recipes for Logy (621..625: Alchemic Sword -> Tauzent Blitz)");
        }
    }

    s_itemDataPatched = true;
    Log("[Slot10] Patched RAM ItemData (%p): %d equippable/usable items + 5 dedicated Alchemic Swords (621..625)",
        (void*)items, enabled);
}

static void SyncLogyWeaponRecipesAndMigration() {
    if (!g_exeBase) return;
    // Mirror Julio's 5 weapon recipe unlock states (recipeIds 454..458) -> Logy's 5 Alchemic Swords (recipeIds 479..483)
    // in g_recipeState (0x118e1dc, uint32_t per recipeId) AND g_recipeEffects (0x119d100, 10 bytes per recipeId)
    // so Logy's 5 swords appear in Logy's Smithy ("Make Weapons") at the exact same Ingot milestones!
    uint32_t* recState = reinterpret_cast<uint32_t*>(g_exeBase + 0x0118e1dc);
    uint8_t*  recEffs  = reinterpret_cast<uint8_t*>(g_exeBase + 0x0119d100);
    for (int k = 0; k < 5; ++k) {
        if (recState[454 + k] != 0 && recState[479 + k] == 0) {
            recState[479 + k] = recState[454 + k];
        }
        for (int s = 0; s < 10; ++s) {
            if (recEffs[(454 + k) * 10 + s] != 0) {
                recEffs[(479 + k) * 10 + s] = recEffs[(454 + k) * 10 + s];
            }
        }
    }
    // Auto-migrate Logy's equipped weapon if an older sidecar save had Julio's Knight Blade (596..600)
    int16_t* wepId = reinterpret_cast<int16_t*>(g_logyMember + 0x1be);
    if (*wepId >= 596 && *wepId <= 600) {
        int16_t oldId = *wepId;
        *wepId = static_cast<int16_t>(621 + (oldId - 596));
        Log("[Slot10] Migrated Logy's equipped weapon %d -> %d (Alchemic Sword)", (int)oldId, (int)*wepId);
    }
    g_logyMember[0x3c0] = 1; // visible/available flag for party-wide queries (0x3cee10 in Smithy!)
    g_logyMember[0x3c1] = 1; // joined flag for party-wide queries (0x3ceb20 in Exercise/AutoRep!)
}

// Game std::vector<void*> layout + reserve helper (0x00329db0)
struct GamePtrVec {
    void** first;
    void** last;
    void** end;
};
using PFN_PartyVecFn = void(__fastcall*)(GamePtrVec* out);
using PFN_VecReserve = void(__fastcall*)(GamePtrVec* vec, size_t count);
static PFN_PartyVecFn g_origGetJoinedMembers = nullptr;
static PFN_PartyVecFn g_origGetAllMembers    = nullptr;
static PFN_PartyVecFn g_origGetAllMembers3c0 = nullptr;

static void AppendLogyToPartyVec(GamePtrVec* out, int requireFlagOffset) {
    if (!out || !g_exeBase) return;
    int32_t id = *reinterpret_cast<int32_t*>(g_logyMember);
    uint32_t lv = *reinterpret_cast<uint32_t*>(g_logyMember + 4);
    if (id != 9 || lv == 0 || lv > 99) return;
    if (requireFlagOffset >= 0 && g_logyMember[requireFlagOffset] == 0) return;
    for (void** p = out->first; p != out->last; ++p) {
        if (*p == g_logyMember) return;
    }
    if (out->last == out->end) {
        auto reserveFn = reinterpret_cast<PFN_VecReserve>(g_exeBase + 0x00329db0);
        reserveFn(out, 1);
    }
    if (out->last) {
        *out->last = g_logyMember;
        out->last += 1;
    }
}

static void __fastcall Hook_GetJoinedMembers(GamePtrVec* out) {
    g_origGetJoinedMembers(out);
    AppendLogyToPartyVec(out, 0x3c1);
}

static void __fastcall Hook_GetAllMembers(GamePtrVec* out) {
    g_origGetAllMembers(out);
    AppendLogyToPartyVec(out, -1);
}

static void __fastcall Hook_GetAllMembers3c0(GamePtrVec* out) {
    g_origGetAllMembers3c0(out);
    AppendLogyToPartyVec(out, 0x3c0);
}

using PFN_GetEquippedWeaponModelNo = int(__fastcall*)(int partyId);
static PFN_GetEquippedWeaponModelNo g_origGetEquippedWeaponModelNo = nullptr;

static int __fastcall Hook_GetEquippedWeaponModelNo(int partyId) {
    if (partyId == 9) {
        int16_t wepId = *reinterpret_cast<int16_t*>(g_logyMember + 0x1be);
        if (wepId >= 621 && wepId <= 625) return static_cast<int>(wepId - 621); // 0..4 -> Sword1..Sword5
        return 0;
    }
    return g_origGetEquippedWeaponModelNo(partyId);
}

// ============================================================================
// Sidecar Save/Load Persistence for Isolated Logy (Mods\PlayableLogy\Saves\)
// Keeps vanilla SAVE DATA##.pcsave files 100% vanilla-clean (no partyId=9)!
// ============================================================================
#pragma pack(push, 1)
struct LogySidecarData {
    char     magic[4];       // "LOGY"
    uint32_t version;        // 2 (backwards-compatible with v1!)
    uint8_t  wasJoined;      // 1 if Logy was in joined[12]
    uint8_t  pad[3];
    int32_t  activeSlot;     // -1 if reserve, 0..3 if in active[4]
    uint32_t growPts;        // packed g_logyGrowPtsPair[2] (spent | avail<<16)
    int32_t  growExp;        // g_logyGrowExp (was reserved[0])
    uint64_t growViewed;    // Viewed-node bitset, zero in older sidecars
    uint8_t  member[0x3d0];  // exact g_logyMember[0x3d0] snapshot
    int8_t   growLevels[kLogyGrowNodeMax]; // v2: Logy's purchased GrowNode levels
};
#pragma pack(pop)
static constexpr size_t kSidecarV1Size = offsetof(LogySidecarData, growLevels);

static bool            g_inUserSave = false;
static void*           g_activeUserSaveObj = nullptr;
static bool            g_hasPreSaveRoster = false;
static int32_t         g_preSaveJoined[12] = {};
static int32_t         g_preSaveActive[4]  = {};
static LogySidecarData g_saveSnap = {};

static bool            g_inUserLoad = false;
static void*           g_activeUserLoadObj = nullptr;
static std::string     g_pendingLoadSlot;

static bool            g_wasInGameplay = false;
static bool            g_needsFreshInit = false;
static int32_t         g_pendingRestoreActiveSlot = -1;

static bool ExtractUserSaveSlotName(const std::string& path, std::string& outStem) {
    size_t slash = path.find_last_of("\\/");
    std::string base = (slash != std::string::npos) ? path.substr(slash + 1) : path;
    std::string up = ToUpperAscii(base);
    const std::string ext = ".PCSAVE";
    if (up.size() <= ext.size() || up.compare(up.size() - ext.size(), ext.size(), ext) != 0) return false;
    if (up == "SYSTEMDATA.PCSAVE") return false;
    outStem = base.substr(0, base.size() - ext.size());
    return !outStem.empty();
}

static std::wstring GetSidecarPathW(const std::string& slotStem) {
    std::wstring dir = g_exeDir + L"Mods\\PlayableLogy\\Saves";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring stemW;
    stemW.reserve(slotStem.size());
    for (char c : slotStem) stemW.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    return dir + L"\\" + stemW + L".logy.bin";
}

static void CaptureSidecarSnapshot(LogySidecarData& out) {
    memset(&out, 0, sizeof(out));
    memcpy(out.magic, "LOGY", 4);
    out.version = 2;
    out.wasJoined = 0;
    out.activeSlot = -1;
    memcpy(&out.growPts, g_logyGrowPtsPair, sizeof(out.growPts));
    out.growExp = g_logyGrowExp;
    memcpy(out.growLevels, g_logyGrowLevels, sizeof(out.growLevels));
    for (size_t i = 0; i < std::size(g_logyGrowViewed); ++i) {
        if (g_logyGrowViewed[i]) out.growViewed |= uint64_t{1} << i;
    }
    if (g_exeBase) {
        auto joined = reinterpret_cast<const int32_t*>(g_exeBase + 0x0118d2b8);
        auto active = reinterpret_cast<const int32_t*>(g_exeBase + 0x0118d2e8);
        for (int i = 0; i < 12; ++i) {
            if (joined[i] == 9) { out.wasJoined = 1; break; }
        }
        for (int i = 0; i < 4; ++i) {
            if (active[i] == 9) { out.activeSlot = i; break; }
        }
    }
    memcpy(out.member, g_logyMember, sizeof(g_logyMember));
}

static void WriteSidecarFile(const std::string& slotStem, const LogySidecarData& data) {
    std::wstring path = GetSidecarPathW(slotStem);
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) {
        Log("[Sidecar] ERROR: failed to write %s.logy.bin", slotStem.c_str());
        return;
    }
    size_t nw = fwrite(&data, 1, sizeof(data), f);
    fclose(f);
    Log("[Sidecar] Saved Logy -> %s.logy.bin (%zu/%zu bytes, lv=%u exp=%u hp=%u wepId=%d activeSlot=%d)",
        slotStem.c_str(), nw, sizeof(data),
        *reinterpret_cast<const uint32_t*>(data.member + 4),
        *reinterpret_cast<const uint32_t*>(data.member + 8),
        *reinterpret_cast<const uint32_t*>(data.member + 0x18),
        static_cast<int>(*reinterpret_cast<const int16_t*>(data.member + 0x1be)),
        data.activeSlot);
}

static void RestoreLogyActiveSlotIfPossible() {
    if (g_pendingRestoreActiveSlot < 0 || g_pendingRestoreActiveSlot >= 4 || !g_exeBase) return;
    auto joined = reinterpret_cast<int32_t*>(g_exeBase + 0x0118d2b8);
    auto active = reinterpret_cast<int32_t*>(g_exeBase + 0x0118d2e8);
    auto sophie = reinterpret_cast<const uint8_t*>(g_exeBase + 0x0121e150);
    uint32_t sophieLv = *reinterpret_cast<const uint32_t*>(sophie + 4);
    uint32_t sophieMaxHp = *reinterpret_cast<const uint32_t*>(sophie + 0x18);
    if (joined[0] != 0 || active[0] != 0 || sophieLv == 0 || sophieLv > 99 || sophieMaxHp == 0 || sophieMaxHp > 99999) {
        return; // gameplay not live yet; TryRecruitLogy will complete this once loaded
    }
    // Ensure Logy is in joined[]
    bool inJoined = false;
    for (int i = 0; i < 12; ++i) {
        if (joined[i] == 9) { inJoined = true; break; }
    }
    if (!inJoined) {
        for (int i = 0; i < 12; ++i) {
            if (joined[i] == -1) { joined[i] = 9; break; }
        }
    }
    // Insert Logy into active[] at g_pendingRestoreActiveSlot without clobbering any vanilla member
    bool inActive = false;
    for (int i = 0; i < 4; ++i) {
        if (active[i] == 9) { inActive = true; break; }
    }
    if (!inActive) {
        int freeIdx = -1;
        for (int i = 0; i < 4; ++i) {
            if (active[i] == -1) { freeIdx = i; break; }
        }
        if (freeIdx >= 0) {
            int want = g_pendingRestoreActiveSlot;
            if (want > freeIdx) want = freeIdx;
            if (want == 0 && active[0] == 0) want = freeIdx; // never displace Sophie from slot 0
            for (int i = freeIdx; i > want; --i) active[i] = active[i - 1];
            active[want] = 9;
            Log("[Sidecar] Restored Logy into active battle slot %d", want);
        }
    }
    g_pendingRestoreActiveSlot = -1;
}

static void ApplySidecarLoad(const std::string& slotStem) {
    std::wstring path = GetSidecarPathW(slotStem);
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) {
        memset(g_logyMember, 0, sizeof(g_logyMember));
        ResetLogyGrowState();
        g_pendingRestoreActiveSlot = -1;
        g_needsFreshInit = false;
        Log("[Sidecar] No sidecar for %s; reset Logy to default for this save", slotStem.c_str());
        return;
    }
    LogySidecarData data = {};
    size_t nr = fread(&data, 1, sizeof(data), f);
    fclose(f);
    int32_t memId = *reinterpret_cast<const int32_t*>(data.member);
    uint32_t memLv = *reinterpret_cast<const uint32_t*>(data.member + 4);
    bool validV1 = (nr == kSidecarV1Size && data.version == 1);
    bool validV2 = (nr == sizeof(data) && data.version == 2);
    if ((!validV1 && !validV2) || memcmp(data.magic, "LOGY", 4) != 0 ||
        memId != 9 || memLv == 0 || memLv > 99) {
        memset(g_logyMember, 0, sizeof(g_logyMember));
        ResetLogyGrowState();
        g_pendingRestoreActiveSlot = -1;
        g_needsFreshInit = false;
        Log("[Sidecar] Invalid sidecar %s.logy.bin (nr=%zu ver=%u id=%d lv=%u); reset Logy to default",
            slotStem.c_str(), nr, data.version, memId, memLv);
        return;
    }
    memcpy(g_logyMember, data.member, sizeof(g_logyMember));
    memcpy(g_logyGrowPtsPair, &data.growPts, sizeof(g_logyGrowPtsPair));
    g_logyGrowExp = validV2 ? static_cast<int16_t>(data.growExp) : 0;
    memcpy(g_logyGrowLevels, data.growLevels, sizeof(g_logyGrowLevels));
    for (size_t i = 0; i < std::size(g_logyGrowViewed); ++i) {
        g_logyGrowViewed[i] = (data.growViewed & (uint64_t{1} << i)) != 0;
    }
    // Use the same recalculation as a level-up so equipped and purchased bonuses
    // are included when an existing save picks up the base curve.
    EnsureRamItemDataPatched();
    using RecalculatePartyStats = void(__fastcall*)(void*);
    reinterpret_cast<RecalculatePartyStats>(g_exeBase + 0x002d6190)(g_logyMember);
    g_needsFreshInit = false;
    g_pendingRestoreActiveSlot = (data.activeSlot >= 0 && data.activeSlot < 4) ? data.activeSlot : -1;
    Log("[Sidecar] Loaded Logy v%u from %s.logy.bin (lv=%u exp=%u hp=%u wepId=%d growPts=%d growExp=%d activeSlot=%d)",
        data.version, slotStem.c_str(), memLv,
        *reinterpret_cast<const uint32_t*>(g_logyMember + 8),
        *reinterpret_cast<const uint32_t*>(g_logyMember + 0x18),
        static_cast<int>(*reinterpret_cast<const int16_t*>(g_logyMember + 0x1be)),
        (int)g_logyGrowPtsPair[1], (int)g_logyGrowExp,
        g_pendingRestoreActiveSlot);
    RestoreLogyActiveSlotIfPossible();
}

static void SidecarOnSaveFileOpen(const std::string& path, bool isWrite) {
    if (!g_slot10Mode || !g_exeBase) return;
    std::string slotStem;
    if (!ExtractUserSaveSlotName(path, slotStem)) return;

    EnterCriticalSection(&g_cs);
    if (isWrite) {
        LogySidecarData snap = {};
        if (g_inUserSave && g_hasPreSaveRoster) {
            snap = g_saveSnap;
        } else {
            CaptureSidecarSnapshot(snap);
        }
        int32_t memId = *reinterpret_cast<const int32_t*>(snap.member);
        uint32_t memLv = *reinterpret_cast<const uint32_t*>(snap.member + 4);
        LeaveCriticalSection(&g_cs);
        if (memId == 9 && memLv > 0 && memLv <= 99) {
            WriteSidecarFile(slotStem, snap);
        }
        return;
    } else if (g_inUserLoad) {
        g_pendingLoadSlot = slotStem;
        Log("[Sidecar] UserLoad reading %s.pcsave", slotStem.c_str());
    }
    LeaveCriticalSection(&g_cs);
}

using PFN_StateDtor   = void*(__fastcall*)(void* self, uint32_t flags);
using PFN_StateUpdate = uint64_t(__fastcall*)(void* self, uint64_t a2, uint64_t a3, uint64_t a4);
static PFN_StateDtor   g_origUserSaveDtor   = nullptr;
static PFN_StateUpdate g_origUserSaveUpdate = nullptr;
static PFN_StateDtor   g_origUserLoadDtor   = nullptr;
static PFN_StateUpdate g_origUserLoadUpdate = nullptr;

static uint64_t __fastcall Hook_UserSaveUpdate(void* self, uint64_t a2, uint64_t a3, uint64_t a4) {
    EnterCriticalSection(&g_cs);
    if (g_activeUserSaveObj != self) {
        g_activeUserSaveObj = self;
        g_inUserSave = true;
        CaptureSidecarSnapshot(g_saveSnap);
        auto joined = reinterpret_cast<int32_t*>(g_exeBase + 0x0118d2b8);
        auto active = reinterpret_cast<int32_t*>(g_exeBase + 0x0118d2e8);
        memcpy(g_preSaveJoined, joined, sizeof(g_preSaveJoined));
        memcpy(g_preSaveActive, active, sizeof(g_preSaveActive));
        g_hasPreSaveRoster = true;
        // Sanitize joined[] and active[] before vanilla serializes SAVE DATA##.pcsave
        int jw = 0;
        for (int i = 0; i < 12; ++i) {
            if (joined[i] != 9 && joined[i] != -1) joined[jw++] = joined[i];
        }
        while (jw < 12) joined[jw++] = -1;
        int aw = 0;
        for (int i = 0; i < 4; ++i) {
            if (active[i] != 9 && active[i] != -1) active[aw++] = active[i];
        }
        while (aw < 4) active[aw++] = -1;
        Log("[Sidecar] UserSave started (sanitized partyId=9 from vanilla roster; activeSlot=%d)", g_saveSnap.activeSlot);
    }
    LeaveCriticalSection(&g_cs);
    return g_origUserSaveUpdate(self, a2, a3, a4);
}

static void* __fastcall Hook_UserSaveDtor(void* self, uint32_t flags) {
    EnterCriticalSection(&g_cs);
    if (g_activeUserSaveObj == self) {
        if (g_hasPreSaveRoster) {
            auto joined = reinterpret_cast<int32_t*>(g_exeBase + 0x0118d2b8);
            auto active = reinterpret_cast<int32_t*>(g_exeBase + 0x0118d2e8);
            memcpy(joined, g_preSaveJoined, sizeof(g_preSaveJoined));
            memcpy(active, g_preSaveActive, sizeof(g_preSaveActive));
            g_hasPreSaveRoster = false;
        }
        g_activeUserSaveObj = nullptr;
        g_inUserSave = false;
        Log("[Sidecar] UserSave finished (restored Logy to live roster)");
    }
    LeaveCriticalSection(&g_cs);
    return g_origUserSaveDtor(self, flags);
}

static uint64_t __fastcall Hook_UserLoadUpdate(void* self, uint64_t a2, uint64_t a3, uint64_t a4) {
    EnterCriticalSection(&g_cs);
    if (g_activeUserLoadObj != self) {
        g_activeUserLoadObj = self;
        g_inUserLoad = true;
        g_pendingLoadSlot.clear();
        Log("[Sidecar] UserLoad started");
    }
    LeaveCriticalSection(&g_cs);
    return g_origUserLoadUpdate(self, a2, a3, a4);
}

static void* __fastcall Hook_UserLoadDtor(void* self, uint32_t flags) {
    void* ret = g_origUserLoadDtor(self, flags);
    std::string slotToLoad;
    EnterCriticalSection(&g_cs);
    if (g_activeUserLoadObj == self) {
        g_activeUserLoadObj = nullptr;
        g_inUserLoad = false;
        slotToLoad = g_pendingLoadSlot;
        g_pendingLoadSlot.clear();
    }
    LeaveCriticalSection(&g_cs);
    if (!slotToLoad.empty()) {
        ApplySidecarLoad(slotToLoad);
    }
    return ret;
}

static bool PatchVtableSlot(uint32_t vtableRva, size_t slotIdx, void* hookFn, void** outOrig, const char* label) {
    void** vt = reinterpret_cast<void**>(g_exeBase + vtableRva);
    DWORD oldProt = 0;
    if (!VirtualProtect(&vt[slotIdx], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        Log("[Slot10] FAILED vtable hook %s @ 0x%08x[%zu]", label, vtableRva, slotIdx);
        return false;
    }
    if (outOrig) *outOrig = vt[slotIdx];
    vt[slotIdx] = hookFn;
    VirtualProtect(&vt[slotIdx], sizeof(void*), oldProt, &oldProt);
    Log("[Slot10] Hooked vtable %s @ 0x%08x[%zu] (orig=%p)", label, vtableRva, slotIdx, outOrig ? *outOrig : nullptr);
    return true;
}

static bool TryRecruitLogy(bool manualTrigger) {
    if (g_inUserSave || g_inUserLoad) return false;
    auto joined = reinterpret_cast<int32_t*>(g_exeBase + 0x0118d2b8);
    auto active = reinterpret_cast<int32_t*>(g_exeBase + 0x0118d2e8);
    auto sophie = reinterpret_cast<uint8_t*>(g_exeBase + 0x0121e150);
    uint32_t sophieLv = *reinterpret_cast<uint32_t*>(sophie + 4);
    uint32_t sophieMaxHp = *reinterpret_cast<uint32_t*>(sophie + 0x18);

    // Only recruit once a real save/gameplay is loaded (NOT zeroed .bss at startup!)
    if (joined[0] != 0 || active[0] != 0 || sophieLv == 0 || sophieLv > 99 || sophieMaxHp == 0 || sophieMaxHp > 99999) {
        if (g_wasInGameplay) {
            g_wasInGameplay = false;
            g_needsFreshInit = true;
            g_pendingRestoreActiveSlot = -1;
        }
        if (manualTrigger) {
            Log("[Slot10] F9 ignored: save not loaded yet (joined0=%d active0=%d sophieLv=%u sophieHp=%u)",
                joined[0], active[0], sophieLv, sophieMaxHp);
        }
        return false;
    }

    g_wasInGameplay = true;
    EnsureRamItemDataPatched();

    if (g_needsFreshInit) {
        memset(g_logyMember, 0, sizeof(g_logyMember));
        ResetLogyGrowState();
        g_needsFreshInit = false;
        Log("[Sidecar] Fresh session / New Game detected; resetting Logy to Lv 5 default");
    }

    int32_t curId = *reinterpret_cast<int32_t*>(g_logyMember);
    uint32_t curLv = *reinterpret_cast<uint32_t*>(g_logyMember + 4);
    if (curId != 9 || curLv == 0 || curLv > 99) {
        using PFN_InitMember = void(*)(void* dst, int id);
        auto initMember = reinterpret_cast<PFN_InitMember>(g_exeBase + 0x002d5d00);
        initMember(g_logyMember, 9);
        int16_t wepId = *reinterpret_cast<int16_t*>(g_logyMember + 0x1be);
        Log("[Slot10] Initialized isolated g_logyMember at %p (id=%d lv=%u hp=%u wepItemId=%d)",
            (void*)g_logyMember,
            *reinterpret_cast<int32_t*>(g_logyMember),
            *reinterpret_cast<uint32_t*>(g_logyMember + 4),
            *reinterpret_cast<uint32_t*>(g_logyMember + 0x18),
            static_cast<int>(wepId));
    }

    RestoreLogyActiveSlotIfPossible();
    SyncLogyWeaponRecipesAndMigration();

    for (int i = 0; i < 12; ++i) {
        if (joined[i] == 9) {
            if (manualTrigger) Log("[Slot10] F9: Logy is already in party roster (slot %d)", i);
            return false;
        }
    }
    int freeSlot = -1;
    for (int i = 0; i < 12; ++i) {
        if (joined[i] == -1) { freeSlot = i; break; }
    }
    if (freeSlot < 0) return false;

    joined[freeSlot] = 9;
    Log("[Slot10] Recruited Logy (PARTY_LOGIX=9) into joined roster slot %d! (lv=%u maxHp=%u)",
        freeSlot, *reinterpret_cast<uint32_t*>(g_logyMember + 4), *reinterpret_cast<uint32_t*>(g_logyMember + 0x18));
    return true;
}

static LONG WINAPI CrashVehHandler(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION && code != EXCEPTION_INT_DIVIDE_BY_ZERO) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    static volatile LONG logged = 0;
    if (InterlockedCompareExchange(&logged, 1, 0) != 0) return EXCEPTION_CONTINUE_SEARCH;

    std::wstring crashPath = g_exeDir + L"Mods\\PlayableLogy_crash.log";
    FILE* cf = _wfopen(crashPath.c_str(), L"w");
    if (cf) {
        auto* ctx = ep->ContextRecord;
        uintptr_t rip = ctx->Rip;
        uintptr_t rva = (rip >= g_exeBase && rip < g_exeBase + 0x1400000) ? (rip - g_exeBase) : 0;
        fprintf(cf, "CRASH code=0x%08lx RIP=0x%llx (RVA=0x%08llx) FaultAddr=0x%llx\n",
                (unsigned long)code, (unsigned long long)rip, (unsigned long long)rva,
                (unsigned long long)ep->ExceptionRecord->ExceptionInformation[1]);
        fprintf(cf, "RAX=0x%llx RBX=0x%llx RCX=0x%llx RDX=0x%llx\n",
                (unsigned long long)ctx->Rax, (unsigned long long)ctx->Rbx,
                (unsigned long long)ctx->Rcx, (unsigned long long)ctx->Rdx);
        fprintf(cf, "RSI=0x%llx RDI=0x%llx RBP=0x%llx RSP=0x%llx\n",
                (unsigned long long)ctx->Rsi, (unsigned long long)ctx->Rdi,
                (unsigned long long)ctx->Rbp, (unsigned long long)ctx->Rsp);
        fprintf(cf, "R8 =0x%llx R9 =0x%llx R10=0x%llx R11=0x%llx\n",
                (unsigned long long)ctx->R8,  (unsigned long long)ctx->R9,
                (unsigned long long)ctx->R10, (unsigned long long)ctx->R11);
        fprintf(cf, "R12=0x%llx R13=0x%llx R14=0x%llx R15=0x%llx\n",
                (unsigned long long)ctx->R12, (unsigned long long)ctx->R13,
                (unsigned long long)ctx->R14, (unsigned long long)ctx->R15);

        if (rva >= 0x1000 && rva < 0x804000) {
            DWORD64 ib = 0;
            PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(rip, &ib, nullptr);
            fprintf(cf, "FUNC: 0x%08lx..0x%08lx\n",
                    rf ? (unsigned long)rf->BeginAddress : 0UL,
                    rf ? (unsigned long)rf->EndAddress : 0UL);
            uintptr_t start = (rip > g_exeBase + 0x1020) ? (rip - 32) : rip;
            fprintf(cf, "BYTES @ RVA 0x%08llx: ", (unsigned long long)(start - g_exeBase));
            const uint8_t* p = reinterpret_cast<const uint8_t*>(start);
            for (int i = 0; i < 96; ++i) fprintf(cf, "%02x", p[i]);
            fprintf(cf, "\n");
        }

        // Stack scan for return addresses inside Atelier_Sophie_DX.exe .text
        fprintf(cf, "STACK RET RVAS:\n");
        auto* sp = reinterpret_cast<const uint64_t*>(ctx->Rsp);
        int found = 0;
        for (int i = 0; i < 128 && found < 20; ++i) {
            uint64_t v = sp[i];
            if (v >= g_exeBase + 0x1000 && v < g_exeBase + 0x804000) {
                DWORD64 ib = 0;
                PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(v, &ib, nullptr);
                fprintf(cf, "  [rsp+0x%03x] RVA=0x%08llx (func 0x%08lx..0x%08lx)\n",
                        i * 8, (unsigned long long)(v - g_exeBase),
                        rf ? (unsigned long)rf->BeginAddress : 0UL,
                        rf ? (unsigned long)rf->EndAddress : 0UL);
                ++found;
            }
        }
        fflush(cf);
        fclose(cf);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static DWORD g_mainThreadId = 0;

static int ReadLegacyExpField(uintptr_t rva) {
    auto& value = *reinterpret_cast<int32_t*>(g_exeBase + rva);
    if (value == 0x01010101) {
        value = 0;
        Log("[EXP] Cleared legacy growth flags from field 0x%08llx",
            static_cast<unsigned long long>(rva));
    }
    return value;
}

static int __fastcall Hook_GetPendingAlchemyExp() {
    return ReadLegacyExpField(0x0119ccc8);
}

static int __fastcall Hook_GetGameBonus(int id) {
    const uintptr_t rva = 0x0119ccd0 + static_cast<ptrdiff_t>(id) * sizeof(int32_t);
    if (id == 1 || id == 3) return ReadLegacyExpField(rva);
    return *reinterpret_cast<const int32_t*>(g_exeBase + rva);
}

using PartyAddExp = void(__fastcall*)(void*, int);
static PartyAddExp g_origPartyAddExp = nullptr;

static void __fastcall Hook_PartyAddExp(void* member, int award) {
    const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    if (caller != g_exeBase + 0x00374dbb && caller != g_exeBase + 0x00374e81) {
        g_origPartyAddExp(member, award);
        return;
    }
    const auto* memberData = static_cast<const int32_t*>(member);
    const int partyId = memberData[0];
    const int before = memberData[2];
    const int growthBefore = g_logyGrowExp;
    const int pointsBefore = g_logyGrowPtsPair[1] - g_logyGrowPtsPair[0];
    g_origPartyAddExp(member, award);
    if (partyId == 9) {
        Log("[Logy Growth] enabled=%d progress=%d->%d points=%d->%d",
            g_logyGrowthEnabled, growthBefore, g_logyGrowExp, pointsBefore,
            g_logyGrowPtsPair[1] - g_logyGrowPtsPair[0]);
    }
    const auto* modifiers = reinterpret_cast<const int32_t*>(g_exeBase + 0x0119ccd0);
    Log("[Battle EXP] party=%d award=%d before=%d after=%d battleModifier=%d alchemyModifier=%d",
        partyId, award, before, memberData[2], modifiers[1], modifiers[3]);
}

static void InstallBattleExpTrace() {
    constexpr uint32_t rva = 0x002d3060;
    constexpr uint8_t signature[] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x57, 0x48, 0x83,
        0xec, 0x20, 0x01, 0x51, 0x08, 0x48, 0x8b, 0xd9
    };
    if (memcmp(reinterpret_cast<const void*>(g_exeBase + rva), signature, sizeof(signature)) == 0) {
        g_origPartyAddExp = reinterpret_cast<PartyAddExp>(
            InstallDetour(rva, reinterpret_cast<void*>(&Hook_PartyAddExp), sizeof(signature), "PartyMember::AddExp trace"));
    }
}

using MixResultUpdate = bool(__fastcall*)(void*, float);
static MixResultUpdate g_origMixResultUpdate = nullptr;
static MixResultUpdate g_origTutorialMixResultUpdate = nullptr;

static bool TraceMixResultUpdate(void* self, float delta, MixResultUpdate update,
                                 size_t stateOffset, const char* mode) {
    const auto* state = static_cast<const uint8_t*>(self) + stateOffset;
    const bool result = update(self, delta);
    int32_t step = 0;
    uint32_t frames = 0;
    int32_t nextStep = 0;
    memcpy(&step, state, sizeof(step));
    memcpy(&frames, state + 4, sizeof(frames));
    memcpy(&nextStep, state + 12, sizeof(nextStep));
    if (frames % 300 == 0 || !result) {
        Log("[Synthesis] %s result step=%d next=%d frames=%u update=%d",
            mode, step, nextStep, frames, result);
        if (stateOffset == 0x70 && (step == 0 || step == 1)) {
            const auto* bytes = static_cast<const uint8_t*>(self);
            int32_t earned = 0;
            int32_t counted = 0;
            memcpy(&earned, bytes + 0x38, sizeof(earned));
            memcpy(&counted, bytes + 0x3c, sizeof(counted));
            const auto totalExp = *reinterpret_cast<const int32_t*>(g_exeBase + 0x0119cf18);
            const auto level = *reinterpret_cast<const int32_t*>(g_exeBase + 0x0119cf10);
            Log("[Synthesis] Alchemy EXP counted=%d earned=%d total=%d level=%d",
                counted, earned, totalExp, level);
        }
    }
    return result;
}

static bool __fastcall Hook_MixResultUpdate(void* self, float delta) {
    return TraceMixResultUpdate(self, delta, g_origMixResultUpdate, 0x70, "Normal");
}

static bool __fastcall Hook_TutorialMixResultUpdate(void* self, float delta) {
    return TraceMixResultUpdate(self, delta, g_origTutorialMixResultUpdate, 0x710, "Tutorial");
}

static void InstallMixResultTrace() {
    constexpr size_t updateSlot = 5;
    constexpr uint32_t resultTable = 0x00a092e8;
    constexpr uint32_t tutorialResultTable = 0x008b9df8;
    const auto* normal = reinterpret_cast<const uintptr_t*>(g_exeBase + resultTable);
    const auto* tutorial = reinterpret_cast<const uintptr_t*>(g_exeBase + tutorialResultTable);
    if (normal[updateSlot] == g_exeBase + 0x002c4a10) {
        PatchVtableSlot(resultTable, updateSlot, reinterpret_cast<void*>(&Hook_MixResultUpdate),
                        reinterpret_cast<void**>(&g_origMixResultUpdate), "MixStateResult::Update");
    }
    if (tutorial[updateSlot] == g_exeBase + 0x000dbf10) {
        PatchVtableSlot(tutorialResultTable, updateSlot, reinterpret_cast<void*>(&Hook_TutorialMixResultUpdate),
                        reinterpret_cast<void**>(&g_origTutorialMixResultUpdate), "MixStateTResult::Update");
    }
}

static void DumpHangSnapshot() {
    std::wstring hangPath = g_exeDir + L"Mods\\PlayableLogy_hang.log";
    FILE* hf = _wfopen(hangPath.c_str(), L"w");
    if (!hf) return;

    HANDLE threads = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (threads == INVALID_HANDLE_VALUE) {
        fprintf(hf, "Thread enumeration failed: %lu\n", (unsigned long)GetLastError());
        fclose(hf);
        return;
    }

    constexpr uintptr_t codeStart = 0x1000;
    constexpr uintptr_t codeEnd = 0x804000;
    const DWORD processId = GetCurrentProcessId();
    const DWORD snapshotThreadId = GetCurrentThreadId();
    THREADENTRY32 entry = {};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Thread32First(threads, &entry); more;
         more = Thread32Next(threads, &entry)) {
        if (entry.th32OwnerProcessID != processId || entry.th32ThreadID == snapshotThreadId)
            continue;

        HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, entry.th32ThreadID);
        if (!thread) continue;
        CONTEXT context = {};
        context.ContextFlags = CONTEXT_FULL;
        uintptr_t stack[2048];
        SIZE_T bytesRead = 0;
        bool captured = false;
        if (SuspendThread(thread) != (DWORD)-1) {
            captured = GetThreadContext(thread, &context) != FALSE;
            if (captured) {
                MEMORY_BASIC_INFORMATION region = {};
                auto* stackStart = reinterpret_cast<const void*>(context.Rsp);
                if (VirtualQuery(stackStart, &region, sizeof(region)) && region.State == MEM_COMMIT &&
                    !(region.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                    const auto regionEnd = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
                    const auto bytes = std::min<SIZE_T>(sizeof(stack), regionEnd - context.Rsp);
                    ReadProcessMemory(GetCurrentProcess(), stackStart, stack, bytes, &bytesRead);
                }
            }
            ResumeThread(thread);
        }
        CloseHandle(thread);
        if (!captured) continue;

        const uintptr_t rip = context.Rip;
        const uintptr_t rva = rip >= g_exeBase + codeStart && rip < g_exeBase + codeEnd
            ? rip - g_exeBase : 0;
        fprintf(hf, "\nTHREAD %lu%s RIP=0x%llx (RVA=0x%08llx) RSP=0x%llx\n",
                (unsigned long)entry.th32ThreadID, entry.th32ThreadID == g_mainThreadId ? " (mod init)" : "",
                (unsigned long long)rip, (unsigned long long)rva, (unsigned long long)context.Rsp);
        fprintf(hf, "RAX=0x%llx RBX=0x%llx RCX=0x%llx RDX=0x%llx RSI=0x%llx RDI=0x%llx\n",
                (unsigned long long)context.Rax, (unsigned long long)context.Rbx,
                (unsigned long long)context.Rcx, (unsigned long long)context.Rdx,
                (unsigned long long)context.Rsi, (unsigned long long)context.Rdi);
        fprintf(hf, "POSSIBLE GAME RETURN ADDRESSES:\n");
        int found = 0;
        for (size_t i = 0; i < bytesRead / sizeof(stack[0]) && found < 32; ++i) {
            const uintptr_t address = stack[i];
            if (address < g_exeBase + codeStart || address >= g_exeBase + codeEnd) continue;
            DWORD64 imageBase = 0;
            const auto* function = RtlLookupFunctionEntry(address, &imageBase, nullptr);
            fprintf(hf, "  [rsp+0x%03zx] RVA=0x%08llx (func 0x%08lx..0x%08lx)\n",
                    i * sizeof(stack[0]), (unsigned long long)(address - g_exeBase),
                    function ? (unsigned long)function->BeginAddress : 0UL,
                    function ? (unsigned long)function->EndAddress : 0UL);
            ++found;
        }
    }
    CloseHandle(threads);
    fclose(hf);
    Log("[Slot10] F10 Hang Snapshot saved -> Mods\\PlayableLogy_hang.log");
}

// ============================================================================
// Fallen Ruins (Escha & Logy DX -> Sophie DX) Stage Registry + Fallen Palace World-Map Entry
// ============================================================================
#pragma pack(push, 1)
struct FieldMapTableEntry {
    const char* mapName;    // +0x00
    const char* skySphere;  // +0x08
    uint64_t    unk10[3];   // +0x10..+0x27
    float       fov;        // +0x28 (75.0f)
    float       posX;       // +0x2C
    float       posY;       // +0x30
    float       posZ;       // +0x34
    uint32_t    unk38;      // +0x38
    float       unk3C;      // +0x3C
    float       unk40;      // +0x40
    float       unk44;      // +0x44
    float       scale;      // +0x48 (1.0f)
    uint32_t    pad4C;      // +0x4C
};
#pragma pack(pop)
static_assert(sizeof(FieldMapTableEntry) == 0x50, "FieldMapTableEntry must be 0x50 bytes");

struct FallenRuinsDef {
    const char* mapName;
    const char* skySphere;
    float x, y, z;
};

static const FallenRuinsDef kFallenRuinsDefs[5] = {
    { "AREA_13_01", "set-a15_01_sphere.elixir.gz", 55.00f,  8.00f,  69.00f },
    { "AREA_13_02", "set-a15_01_sphere.elixir.gz", 63.42f, -0.68f,  86.13f },
    { "AREA_13_03", "set-black.elixir.gz", 100.00f,  8.00f, 120.00f },
    { "AREA_13_04", "set-black.elixir.gz", 100.50f, 20.00f, 128.50f },
    { "AREA_13_05", "set-a15_01_sphere.elixir.gz",125.00f, 23.00f,  99.00f },
};

// The world map already enters Sophie's Fallen Palace through field slot 77.
static constexpr int kFallenRuinsSlots[] = {77, 141, 142, 143, 144};
static_assert(std::size(kFallenRuinsSlots) == std::size(kFallenRuinsDefs));

struct FallenRuinsTransition {
    int source;
    int destination;
    float triggerYaw;
    float trigger[3];
    float triggerSize[3];
    float promptSize[3];
    float spawnYaw;
    float spawn[3];
};

#include "FallenRuinsTransitions.h"
static_assert(std::size(kFallenRuinsDisplayNames) == std::size(kFallenRuinsSlots));

struct NativeFieldChange {
    int slot;
    float yaw;
    float position[3];
    uint8_t extra[20];
};
static_assert(sizeof(NativeFieldChange) == 0x28);

struct NativeGimmick {
    int type;
    int event;
    float yaw;
    int activation;
    float position[3];
    float size[3];
    uint8_t options[0x0c];
    int sound;
    uint8_t extraOptions[0x18];
    const NativeFieldChange* change;
    const void* label;
    uint64_t extra;
};
static_assert(sizeof(NativeGimmick) == 0x68);
static_assert(offsetof(NativeGimmick, sound) == 0x34);
static_assert(offsetof(NativeGimmick, change) == 0x50);

struct NativeFieldInfo {
    int region;
    int bgm;
    int alternateBgm;
    uint8_t settings[0x04];
    int ambience;
    float ambienceFade;
    int alternateAmbience;
    float alternateAmbienceFade;
    uint8_t flags[0x04];
    int battleArena;
    const NativeGimmick* gimmicks;
    uint8_t extra[0x08];
    const char* displayName;
    const char* alternateDisplayName;
};
static_assert(sizeof(NativeFieldInfo) == 0x48);
static_assert(offsetof(NativeFieldInfo, bgm) == 0x04);
static_assert(offsetof(NativeFieldInfo, alternateBgm) == 0x08);
static_assert(offsetof(NativeFieldInfo, ambience) == 0x10);
static_assert(offsetof(NativeFieldInfo, alternateAmbience) == 0x18);
static_assert(offsetof(NativeFieldInfo, battleArena) == 0x24);
static_assert(offsetof(NativeFieldInfo, displayName) == 0x38);
static_assert(offsetof(NativeFieldInfo, alternateDisplayName) == 0x40);

struct NativeGimmickLabel {
    const char* name;
    uint8_t settings[0x48];
};

static NativeFieldChange g_ruinsDestinations[std::size(kFallenRuinsTransitions)];
static NativeGimmickLabel g_ruinsLabels[std::size(kFallenRuinsTransitions)];
static NativeGimmick g_ruinsDoors[std::size(kFallenRuinsDefs)][5];
static bool g_ruinsDoorsReady = false;

static void BuildFallenRuinsDoors() {
    const auto* prototype = reinterpret_cast<const NativeGimmick*>(g_exeBase + 0x00e0f1e0);
    if (prototype[0].type != 29 || prototype[1].type != 19 ||
        !prototype[0].change || !prototype[1].label) {
        Log("[FallenRuins] Native door template mismatch");
        return;
    }

    size_t rowCounts[std::size(kFallenRuinsDefs)] = {};
    for (size_t i = 0; i < std::size(kFallenRuinsTransitions); ++i) {
        const auto& link = kFallenRuinsTransitions[i];
        auto& destination = g_ruinsDestinations[i];
        destination.slot = kFallenRuinsSlots[link.destination];
        destination.yaw = link.spawnYaw;
        memcpy(destination.position, link.spawn, sizeof(destination.position));

        auto& label = g_ruinsLabels[i];
        label = *static_cast<const NativeGimmickLabel*>(prototype[1].label);
        label.name = link.destination > link.source ? "Proceed Ahead" : "Return";

        auto* rows = g_ruinsDoors[link.source];
        auto& count = rowCounts[link.source];
        for (int kind = 0; kind < 2; ++kind) {
            auto& row = rows[count++];
            row = prototype[kind];
            row.yaw = link.triggerYaw;
            row.sound = -1;
            memcpy(row.position, link.trigger, sizeof(row.position));
            memcpy(row.size, kind == 0 ? link.triggerSize : link.promptSize, sizeof(row.size));
            if (kind == 0) row.change = &destination;
            else row.label = &label;
        }
    }
    for (size_t i = 0; i < std::size(kFallenRuinsDefs); ++i) {
        g_ruinsDoors[i][rowCounts[i]].type = -1;
    }
    g_ruinsDoorsReady = true;
}

static bool RegisterFallenRuinsDoors() {
    if (!g_ruinsDoorsReady) return false;
    auto* manager = *reinterpret_cast<uint8_t**>(g_exeBase + 0x01174050);
    if (!manager) return false;
    auto* begin = *reinterpret_cast<NativeFieldInfo**>(manager + 0x40);
    auto* end = *reinterpret_cast<NativeFieldInfo**>(manager + 0x48);
    if (!begin || !end || end - begin < kFallenRuinsSlots[std::size(kFallenRuinsSlots) - 1] + 1) {
        return false;
    }
    const bool firstRegistration = begin[kFallenRuinsSlots[0]].gimmicks != g_ruinsDoors[0];
    // Sophie selects separate cues for normal and alternate field conditions.
    // Keep the entrance's region and a common cue throughout the imported maps.
    constexpr int fieldCue = 35;
    const int region = begin[kFallenRuinsSlots[0]].region;
    for (size_t i = 0; i < std::size(kFallenRuinsDefs); ++i) {
        auto& field = begin[kFallenRuinsSlots[i]];
        field.gimmicks = g_ruinsDoors[i];
        field.region = region;
        field.bgm = fieldCue;
        field.alternateBgm = fieldCue;
        field.displayName = kFallenRuinsDisplayNames[i][0];
        field.alternateDisplayName = kFallenRuinsDisplayNames[i][1];
    }
    if (firstRegistration) Log("[FallenRuins] Registered 8 native door transitions");
    return true;
}

static FieldMapTableEntry* GetLiveFieldMapEntry(int slotIdx) {
    uint8_t* mgr = *reinterpret_cast<uint8_t**>(g_exeBase + 0x01174050);
    if (!mgr) return nullptr;
    auto* begin = *reinterpret_cast<FieldMapTableEntry**>(mgr + 0x28);
    auto* end   = *reinterpret_cast<FieldMapTableEntry**>(mgr + 0x30);
    if (!begin || !end || end <= begin) return nullptr;
    size_t count = static_cast<size_t>(end - begin);
    if (slotIdx < 0 || static_cast<size_t>(slotIdx) >= count) return nullptr;
    return begin + slotIdx;
}

static void ApplyFieldMapDef(FieldMapTableEntry* e, const FallenRuinsDef& def) {
    if (!e) return;
    e->mapName   = def.mapName;
    e->skySphere = def.skySphere;
    e->fov       = 75.0f;
    e->posX      = def.x;
    e->posY      = def.y;
    e->posZ      = def.z;
    e->scale     = 1.0f;
}

static void WriteFieldMapEntry(int slotIdx, const FallenRuinsDef& def) {
    auto* entry = reinterpret_cast<FieldMapTableEntry*>(g_exeBase + 0x0094ab10 + static_cast<size_t>(slotIdx) * 0x50);
    DWORD oldProt = 0;
    if (VirtualProtect(entry, sizeof(FieldMapTableEntry), PAGE_READWRITE, &oldProt)) {
        ApplyFieldMapDef(entry, def);
        VirtualProtect(entry, sizeof(FieldMapTableEntry), oldProt, &oldProt);
    }
    if (auto* live = GetLiveFieldMapEntry(slotIdx)) {
        ApplyFieldMapDef(live, def);
    }
}

using PFN_FMStateEnter = void(__fastcall*)(void* self);
using PFN_FMStateDestroy = void*(__fastcall*)(void* self, unsigned flags);
using PFN_PlayNativeSound = int(__fastcall*)(int cue);
using PFN_PlayPositionalSound = int(__fastcall*)(int cue, const void* position, float range, float falloff);
static PFN_FMStateEnter g_origFMChangeFieldEnter = nullptr;
static PFN_FMStateEnter g_origFMChangeWorldMapEnter = nullptr;
static PFN_FMStateDestroy g_origFMChangeFieldDestroy = nullptr;
static PFN_PlayNativeSound g_origPlayNativeSound = nullptr;
static PFN_PlayPositionalSound g_origPlayPositionalSound = nullptr;
static std::atomic<void*> g_silentRuinsTransition{nullptr};

static int __fastcall Hook_PlayNativeSound(int cue) {
    if (cue < 0 || cue >= 0x335) return cue;
    const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0)) - g_exeBase;
    // This field-change callback can request its fixed effect outside the
    // lifetime of FMStateChangeFieldMap.
    const bool fieldFadeEffect = cue == 0x104 && caller == 0x0044c1a4 && g_inFallenRuins.load();
    // The native cue table maps IDs 0x100–0x334 to effects and ambience.
    // The field BGM cue 35 passes through unchanged.
    if (fieldFadeEffect || (cue >= 0x100 && g_silentRuinsTransition.load())) {
        Log("[FallenRuins] Muted door transition sound cue %#x", cue);
        return -1;
    }
    return g_origPlayNativeSound(cue);
}

static int __fastcall Hook_PlayPositionalSound(int cue, const void* position, float range, float falloff) {
    // The positional dispatcher has its own playback path. During an internal
    // field change, report that no effect was started so there is no handle to stop.
    if (g_silentRuinsTransition.load()) {
        if (cue >= 0 && cue < 0x180) {
            Log("[FallenRuins] Muted positional transition cue %#x", cue);
        }
        return -1;
    }
    return g_origPlayPositionalSound(cue, position, range, falloff);
}

static void InstallFallenRuinsPositionalMute() {
    constexpr uint32_t rva = 0x00129ff0;
    constexpr uint8_t expected[] = {
        0x48, 0x83, 0xec, 0x48, 0x4c, 0x63, 0xd1,
        0x4c, 0x8b, 0xca, 0x41, 0x83, 0xfa, 0xff,
    };
    if (memcmp(reinterpret_cast<const void*>(g_exeBase + rva), expected, sizeof(expected)) != 0) {
        Log("[FallenRuins] Positional sound signature mismatch");
        return;
    }
    g_origPlayPositionalSound = reinterpret_cast<PFN_PlayPositionalSound>(
        InstallDetour(rva, reinterpret_cast<void*>(&Hook_PlayPositionalSound),
                      sizeof(expected), "Fallen Ruins positional sound"));
}

static bool InstallFallenRuinsSoundMute() {
    constexpr uint32_t rva = 0x0012a080;
    const uint8_t expected[] = {
        0x40, 0x53, 0x48, 0x83, 0xec, 0x20, 0x48, 0x63, 0xd9,
        0x83, 0xfb, 0xff, 0x0f, 0x8e, 0xce, 0x00, 0x00, 0x00,
    };
    if (!g_trampPool || g_trampUsed + 32 > 65536) return false;
    uint8_t* stub = g_trampPool + g_trampUsed;
    g_trampUsed += 32;
    // The hook handles the cue range check. Recreate the stack frame and
    // resume at the start of the original function's valid-cue path.
    memcpy(stub, expected, 9);
    const uint8_t jump[] = {0xff, 0x25, 0, 0, 0, 0};
    memcpy(stub + 9, jump, sizeof(jump));
    const uintptr_t continuation = g_exeBase + rva + sizeof(expected);
    memcpy(stub + 15, &continuation, sizeof(continuation));
    FlushInstructionCache(GetCurrentProcess(), stub, 23);
    g_origPlayNativeSound = reinterpret_cast<PFN_PlayNativeSound>(stub);

    uint8_t replacement[sizeof(expected)];
    memset(replacement, 0x90, sizeof(replacement));
    memcpy(replacement, jump, sizeof(jump));
    const auto hook = reinterpret_cast<uintptr_t>(&Hook_PlayNativeSound);
    memcpy(replacement + sizeof(jump), &hook, sizeof(hook));
    return PatchBytesVerified(rva, expected, replacement, sizeof(replacement), "Fallen Ruins door sound");
}

static void* __fastcall Hook_FMChangeFieldDestroy(void* self, unsigned flags) {
    void* transition = self;
    g_silentRuinsTransition.compare_exchange_strong(transition, nullptr);
    return g_origFMChangeFieldDestroy(self, flags);
}

static NativeFieldInfo* GetFlameuFieldInfo(int slot) {
    auto* manager = *reinterpret_cast<uint8_t**>(g_exeBase + 0x01174050);
    if (!manager) return nullptr;
    auto* begin = *reinterpret_cast<NativeFieldInfo**>(manager + 0x40);
    auto* end = *reinterpret_cast<NativeFieldInfo**>(manager + 0x48);
    return begin && end && slot >= 0 && slot < end - begin ? begin + slot : nullptr;
}

static int g_flameuArenaField = -1;
static int g_flameuPreviousArena = -1;

static void RestoreFlameuArenaField() {
    if (auto* field = GetFlameuFieldInfo(g_flameuArenaField)) {
        if (field->battleArena == kFlameuBattleArena) field->battleArena = g_flameuPreviousArena;
    }
    g_flameuArenaField = -1;
}

static void __fastcall Hook_FMChangeWorldMapEnter(void* self) {
    RestoreFlameuArenaField();
    g_inFallenRuins.store(false);
    g_flameuBattleRequested.store(false);
    g_silentRuinsTransition.store(nullptr);
    g_origFMChangeWorldMapEnter(self);
}

static void __fastcall Hook_FMChangeFieldEnter(void* self) {
    RestoreFlameuArenaField();
    auto* change = reinterpret_cast<NativeFieldChange*>(static_cast<uint8_t*>(self) + 0x20);
    const auto* slot = std::find(std::begin(kFallenRuinsSlots), std::end(kFallenRuinsSlots), change->slot);
    const bool ruinsSlot = slot != std::end(kFallenRuinsSlots);
    const bool fromRuins = g_inFallenRuins.exchange(ruinsSlot);
    g_flameuSpawnRequested = false;
    g_flameuActorObserved = false;
    g_flameuInInteractionRange = false;
    g_flameuBattleRequested = false;
    g_silentRuinsTransition.store(fromRuins && ruinsSlot ? self : nullptr);
    if (ruinsSlot) {
        RegisterFallenRuinsDoors();
        const auto& def = kFallenRuinsDefs[slot - kFallenRuinsSlots];
        if (slot == kFallenRuinsSlots) {
            // Native doors pass their exact destination position. Preserve
            // that position when returning from section 2.
            const bool fromRuinsDoor = std::any_of(
                std::begin(kFallenRuinsTransitions), std::end(kFallenRuinsTransitions),
                [change](const FallenRuinsTransition& link) {
                    return link.destination == 0 &&
                           std::equal(std::begin(link.spawn), std::end(link.spawn), change->position);
                });
            if (!fromRuinsDoor) {
                change->position[0] = def.x;
                change->position[1] = def.y;
                change->position[2] = def.z;
            }
        }
        Log("[FallenRuins] Entering %s at (%.2f, %.2f, %.2f), yaw %.2f",
            def.mapName, change->position[0], change->position[1], change->position[2], change->yaw);
    }
    g_origFMChangeFieldEnter(self);
}

struct NativeEventWords {
    uint32_t* begin;
    uint32_t* end;
    uint32_t* capacity;
};

using PFN_FMNormalUpdate = bool(__fastcall*)(void*, float);
static PFN_FMNormalUpdate g_origFMNormalUpdate = nullptr;

static bool DispatchFlameuSpawn() {
    auto* dispatcher = *reinterpret_cast<void**>(g_exeBase + 0x00f02940);
    auto* allocator = *reinterpret_cast<void**>(g_exeBase + 0x00f028c0);
    if (!dispatcher || !allocator) return false;
    NativeEventWords eventWords = {};
    using MakeEventWords = void(__fastcall*)(NativeEventWords*, const uint32_t*, bool);
    using DispatchWords = void(__fastcall*)(void*, const NativeEventWords*);
    using FreeWords = void(__fastcall*)(void*, void*);
    auto makeWords = reinterpret_cast<MakeEventWords>(g_exeBase + 0x00178e00);
    auto command = g_flameuSpawnCommand;
    command.words[1] = static_cast<uint32_t>(g_probeCharacter);
    if (g_flameuTestInAtelier) {
        // T01_TOWN_01's interior marker T01_TOWN_018.
        command.words[5] = 440;
        command.words[6] = 0;
        command.words[7] = 1725;
        command.words[9] = 135;
    }
    makeWords(&eventWords, command.words, true);
    if (!eventWords.begin) return false;
    auto dispatch = reinterpret_cast<DispatchWords>((*reinterpret_cast<void***>(dispatcher))[5]);
    dispatch(dispatcher, &eventWords);
    auto release = reinterpret_cast<FreeWords>((*reinterpret_cast<void***>(allocator))[11]);
    release(allocator, eventWords.begin);
    return true;
}

static void UpdateFlameuBattleProbe() {
    using GetId = int(__fastcall*)();
    auto currentField = reinterpret_cast<GetId>(g_exeBase + 0x0039c850);
    const int probeSlot = g_flameuTestInAtelier ? kAtelierFieldSlot : kFallenRuinsSlots[4];
    if (currentField() != probeSlot) return;
    auto* actors = *reinterpret_cast<void**>(g_exeBase + 0x01173fe8);
    auto* fieldModes = *reinterpret_cast<void**>(g_exeBase + 0x01174020);
    if (!actors || !fieldModes) return;

    using FindActor = uint8_t*(__fastcall*)(void*, int);
    auto findCharacter = reinterpret_cast<FindActor>(g_exeBase + 0x00190380);
    auto findActor = reinterpret_cast<FindActor>(g_exeBase + 0x00190350);
    const int flameuCharacterId = g_probeCharacter;
    auto* flameu = findCharacter(actors, flameuCharacterId);
    if (!flameu) {
        if (!g_flameuSpawnRequested && !g_flameuBattleRequested) {
            g_flameuSpawnRequested = DispatchFlameuSpawn();
            if (g_flameuSpawnRequested) Log("[FlameuStage] Dispatched field actor addition in %s",
                                                   g_flameuTestInAtelier ? "T01_TOWN_01" : "AREA_13_05");
        }
        return;
    }

    if (g_flameuBattleRequested) return;

    auto* player = *reinterpret_cast<void**>(g_exeBase + 0x01174018);
    if (!player) return;
    using ActorPosition = const float*(__fastcall*)(void*);
    auto position = reinterpret_cast<ActorPosition>(g_exeBase + 0x0025ddd0);
    const float* a = position(player);
    const float* b = position(flameu);
    if (!g_flameuActorObserved) {
        g_flameuActorObserved = true;
        Log("[FlameuStage] Talk probe ready. Player (%.2f, %.2f, %.2f), Flameu (%.2f, %.2f, %.2f)",
            a[0], a[1], a[2], b[0], b[1], b[2]);
    }

    // Native field Talk measures horizontal distance. The imported actor's
    // vertical offset should not affect reach on the shared Core platform.
    const float dx = a[0] - b[0], dz = a[2] - b[2];
    // Actor transforms use hundredths of a field unit, like the spawn command.
    const float talkRadius = (g_flameuTestInAtelier ? 1.5f : 4.0f) * 100.0f;
    const bool inRange = dx * dx + dz * dz <= talkRadius * talkRadius;
    if (inRange && !g_flameuInInteractionRange) {
        Log("[FlameuStage] In Talk range at (%.2f, %.2f, %.2f)", a[0], a[1], a[2]);
    }
    g_flameuInInteractionRange = inRange;
    if (!inRange) return;

    auto* prompts = *reinterpret_cast<void**>(g_exeBase + 0x011740f0);
    using ShowPrompt = void(__fastcall*)(void*, int, int, int);
    auto showPrompt = reinterpret_cast<ShowPrompt>(g_exeBase + 0x0017f8a0);
    const int talkPrompt = *reinterpret_cast<const int*>(g_exeBase + 0x0096afe8);
    if (prompts) showPrompt(prompts, 999, talkPrompt, -1);

    using CheckAction = bool(__fastcall*)(int, int, const void*);
    auto checkAction = reinterpret_cast<CheckAction>(g_exeBase + 0x005ea1e0);
    const auto* talkContext = *reinterpret_cast<const void* const*>(g_exeBase + 0x011794a0);
    const int talkAction = *reinterpret_cast<const int*>(g_exeBase + 0x0096afe0);
    if (!checkAction(talkAction, 1, talkContext)) return;

    // Use the regular arena selector and restore the field's original
    // preset when the native battle intro begins.
    std::map<std::string, std::vector<uint8_t>> arenaFiles;
    CollectFlameuStageFiles("PACK00_00", arenaFiles);
    if (auto* field = GetFlameuFieldInfo(probeSlot); field && !arenaFiles.empty()) {
        g_flameuArenaField = probeSlot;
        g_flameuPreviousArena = field->battleArena;
        field->battleArena = kFlameuBattleArena;
        Log("[FlameuStage] Selected battle arena BF_POINT25");
    }

    // The visual actor is an NPC. Use the encounter's absent-target path unless
    // Sophie has also registered that exact actor in its field enemy list.
    const int actorId = *reinterpret_cast<const int*>(flameu + 0x50);
    const int enemyId = actorId >= 0 && findActor(actors, actorId) == flameu ? actorId : -1;
    using ForceEncounter = void(__fastcall*)(void*, int, int, int, int, int);
    auto forceEncounter = reinterpret_cast<ForceEncounter>(g_exeBase + 0x00466160);
    g_flameuBattleRequested = true;
    Log("[FlameuStage] Interaction requested group %d (field enemy %d)", g_probeGroup, enemyId);
    forceEncounter(fieldModes, -1, flameuCharacterId, enemyId, g_probeGroup, 0);
}

static bool __fastcall Hook_FMNormalUpdate(void* self, float delta) {
    const bool result = g_origFMNormalUpdate(self, delta);
    if (result && GetCurrentThreadId() == g_mainThreadId) UpdateFlameuBattleProbe();
    return result;
}

using LoadBattleEvent = bool(__fastcall*)(void*, int, const char*, int);
static LoadBattleEvent g_origLoadBattleEvent = nullptr;

struct CocoonBlend {
    uint8_t* battle = nullptr;
    void* actor = nullptr;
    float ratio = 0.0f;
    float start = 0.0f;
    float target = 0.0f;
    float elapsed = 0.0f;
    float duration = 0.0f;
};

struct BattleEventWords {
    const int* begin;
    const int* end;
};

using DispatchBattleCommand = bool(__fastcall*)(uint8_t*, const BattleEventWords*);
using UpdateBattleMode = bool(__fastcall*)(uint8_t*, float);
static DispatchBattleCommand g_origDispatchBattleCommand = nullptr;
static UpdateBattleMode g_origUpdateBattleMode = nullptr;
static CocoonBlend g_cocoonBlend;

static void SetCocoonRatio(float ratio) {
    using ResolveBattleActor = uint8_t*(__fastcall*)(void*, int);
    using SetModelFloat = void(__fastcall*)(void*, const char*, const float*);
    const auto resolveActor = reinterpret_cast<ResolveBattleActor>(g_exeBase + 0x00355800);
    const auto setFloat = reinterpret_cast<SetModelFloat>(g_exeBase + 0x005f2200);
    auto* actor = resolveActor(g_cocoonBlend.battle + 0x27e8, 10001);
    if (actor != g_cocoonBlend.actor) {
        g_cocoonBlend = {};
        return;
    }
    auto* model = *reinterpret_cast<void**>(actor + 0x10);
    if (model) setFloat(model, "texture2Ratio", &ratio);
    g_cocoonBlend.ratio = ratio;
}

static bool __fastcall Hook_DispatchCocoonCommand(uint8_t* battle, const BattleEventWords* words) {
    if (battle == g_cocoonBlend.battle && words && words->begin && words->end > words->begin) {
        const auto count = words->end - words->begin;
        const auto* command = words->begin;
        if (count == 2 && command[0] == 0x72000021) {
            g_cocoonBlend.duration = 0.0f;
            SetCocoonRatio(command[1] / 100.0f);
            Log("[FlameuStage] Cocoon texture blend set to %d%%", command[1]);
            return true;
        }
        if (count == 4 && command[0] == 0x72000022 && command[2] > 0 && command[3] == 0) {
            g_cocoonBlend.start = g_cocoonBlend.ratio;
            g_cocoonBlend.target = command[1] / 100.0f;
            g_cocoonBlend.elapsed = 0.0f;
            g_cocoonBlend.duration = command[2] / 100.0f;
            Log("[FlameuStage] Cocoon texture blend to %d%% over %.2f s",
                command[1], g_cocoonBlend.duration);
            return true;
        }
    }
    return g_origDispatchBattleCommand(battle, words);
}

static bool __fastcall Hook_UpdateCocoonBlend(uint8_t* battle, float delta) {
    auto& blend = g_cocoonBlend;
    if (battle == blend.battle && !g_flameuBattleRequested.load()) blend = {};
    if (battle == blend.battle && blend.duration > 0.0f && delta > 0.0f &&
        battle[0x30c1] == 0 && battle[0x30c2] == 0) {
        using GetTimeScale = float(__fastcall*)(int);
        const auto timeScale = reinterpret_cast<GetTimeScale>(g_exeBase + 0x0032e520);
        // GameModeBattle uses time domain 2 to advance its event interpreter.
        blend.elapsed = std::min(blend.elapsed + delta * timeScale(2), blend.duration);
        const float progress = blend.elapsed / blend.duration;
        SetCocoonRatio(blend.start + (blend.target - blend.start) * progress);
        if (progress >= 1.0f) blend = {};
    }
    return g_origUpdateBattleMode(battle, delta);
}

static bool __fastcall Hook_LoadFlameuBattleEvent(void* events, int slot, const char* path, int flags) {
    constexpr char normalPrefix[] = "skill/Skill_MONSTER_RESERVE_45_3";
    if (g_flameuMoveBankReady && g_flameuBattleRequested.load() && path &&
        strncmp(path, normalPrefix, sizeof(normalPrefix) - 1) == 0) {
        const char* variant = path + sizeof(normalPrefix) - 1;
        // Sophie's ATTACK00 lookup has four presentation suffixes for this action.
        if (variant[0] >= '0' && variant[0] <= '3' && strcmp(variant + 1, ".ebd") == 0)
            path = kFlameuMoves[0].script;
    }
    if (g_flameuBattleRequested.load() && path &&
        strcmp(path, "skill/SKILL_COMMON_SYSTEM_BATTLE_START_01_B.ebd") == 0) {
        RestoreFlameuArenaField();
        // The probe's appear script binds actors in the probe's Chara.xml rows.
        // Imported encounters keep Sophie's native intro until theirs is staged.
        if (g_duskStage) return g_origLoadBattleEvent(events, slot, path, flags);
        const auto intro = g_exeDir +
            L"Mods\\PlayableLogy\\FlameuStage\\sophie_skill_scripts\\SKILL_DXPLUS_FLAMEU_APPEAR.ebd";
        using GetEventOwner = uint8_t*(__fastcall*)();
        using FindMode = uint8_t*(__fastcall*)(void*, int, int);
        const auto getEventOwner = reinterpret_cast<GetEventOwner>(g_exeBase + 0x00018960);
        const auto findMode = reinterpret_cast<FindMode>(g_exeBase + 0x0027b540);
        auto* owner = getEventOwner();
        if (owner && *reinterpret_cast<void**>(owner + 0x78) == events &&
            GetFileAttributesW(intro.c_str()) != INVALID_FILE_ATTRIBUTES) {
            // The event owner also hosts the field event loader. Its mode
            // lookup returns the separate battle state and actor registry.
            auto* battle = findMode(owner, 1, 2);
            uint8_t* boss = nullptr;
            if (battle) {
                auto** begin = *reinterpret_cast<uint8_t***>(battle + 0x27f8);
                auto** end = *reinterpret_cast<uint8_t***>(battle + 0x2800);
                const auto first = reinterpret_cast<uintptr_t>(begin);
                const auto last = reinterpret_cast<uintptr_t>(end);
                if (first && last >= first && (last - first) % sizeof(*begin) == 0 &&
                    last - first <= 92 * sizeof(*begin)) {
                    for (auto** entry = begin; entry != end; ++entry) {
                        if (!*entry) continue;
                        // BtlCharaMonster stores the monster record on the battle
                        // actor. The model's identifier belongs to another namespace.
                        const auto vtable = *reinterpret_cast<const uintptr_t*>(*entry);
                        if (vtable == g_exeBase + 0x00a4fa80 &&
                            *reinterpret_cast<const int*>(*entry + 0x78) == 176) {
                            boss = *entry;
                            break;
                        }
                    }
                }
            }
            if (boss) {
                // The battle event resolver reads actor 10001 from this target slot.
                auto*& target = *reinterpret_cast<void**>(battle + 0x2850);
                auto* previousTarget = target;
                target = boss;
                if (g_origDispatchBattleCommand && g_origUpdateBattleMode) {
                    g_cocoonBlend = {battle, boss};
                }
                const bool loaded = g_origLoadBattleEvent(
                    events, slot, "skill/SKILL_DXPLUS_FLAMEU_APPEAR.ebd", flags);
                if (loaded) {
                    Log("[FlameuStage] Intro bound cocoon actor 10001 to monster 176");
                    return true;
                }
                target = previousTarget;
                g_cocoonBlend = {};
                Log("[FlameuStage] Cocoon intro script load failed");
            } else {
                Log("[FlameuStage] Cocoon actor lookup failed (battle mode=%p)", battle);
            }
        }
        Log("[FlameuStage] Cocoon intro could not bind; using the native battle start");
    }
    if (g_flameuBattleRequested.load() && path && strncmp(path, "skill/", 6) == 0)
        Log("[FlameuStage] Battle event %s (slot %d, flags %d)", path, slot, flags);
    return g_origLoadBattleEvent(events, slot, path, flags);
}

static void InstallFlameuBattleProbe() {
    if (!g_flameuBattleProbe) return;
    const std::wstring path = g_exeDir + L"Mods\\PlayableLogy\\FlameuStage\\sophie_field_spawn.bin";
    std::vector<uint8_t> spawn;
    if (!ReadDiskFile(path, spawn) || spawn.size() != sizeof(g_flameuSpawnCommand)) {
        Log("[FlameuStage] Missing or invalid field actor command");
        return;
    }
    constexpr FlameuProbeCommand expected = {
        {0x71000004, 191, 0, 0, 0, 12133, 2388, 9907, 0, 261, 0, 0, 0, 1, 0, 0x7f000000}
    };
    constexpr uintptr_t normalTableRva = 0x00a9c4a8;
    const auto* table = reinterpret_cast<const uintptr_t*>(g_exeBase + normalTableRva);
    constexpr uint8_t actorPositionSignature[] = {0x48, 0x8b, 0x41, 0x48, 0x48, 0x05, 0x78, 0x01, 0, 0, 0xc3};
    if (memcmp(spawn.data(), &expected, sizeof(expected)) != 0 ||
        memcmp(reinterpret_cast<const void*>(g_exeBase + 0x0025ddd0),
               actorPositionSignature, sizeof(actorPositionSignature)) != 0 ||
        table[1] != g_exeBase + 0x0044bcb0) {
        Log("[FlameuStage] Field actor command or normal field update signature mismatch");
        return;
    }
    constexpr uint32_t eventLoaderRva = 0x00173f00;
    constexpr uint8_t eventLoaderSignature[] = {
        0x48, 0x89, 0x5c, 0x24, 0x08, 0x48, 0x89, 0x6c, 0x24, 0x10,
        0x48, 0x89, 0x74, 0x24, 0x18
    };
    if (memcmp(reinterpret_cast<const void*>(g_exeBase + eventLoaderRva),
               eventLoaderSignature, sizeof(eventLoaderSignature)) == 0) {
        g_origLoadBattleEvent = reinterpret_cast<LoadBattleEvent>(
            InstallDetour(eventLoaderRva, reinterpret_cast<void*>(&Hook_LoadFlameuBattleEvent),
                          sizeof(eventLoaderSignature), "Flameu battle event trace"));
    }
    const auto shaderRegistry = g_exeDir + L"Mods\\PlayableLogy\\FlameuStage\\sophie_shader.xml";
    if (GetFileAttributesW(shaderRegistry.c_str()) != INVALID_FILE_ATTRIBUTES) {
        constexpr uint32_t commandRva = 0x00407340;
        constexpr uint8_t commandSignature[] = {
            0x48, 0x8b, 0xc4, 0x55, 0x53, 0x56, 0x57, 0x41, 0x54, 0x41, 0x56, 0x41, 0x57,
            0x48, 0x8d, 0x68, 0xa1,
        };
        const auto* battleVtable = reinterpret_cast<const uintptr_t*>(g_exeBase + 0x00a8fd00);
        if (battleVtable[3] == g_exeBase + 0x004036f0 &&
            memcmp(reinterpret_cast<const void*>(g_exeBase + commandRva),
                   commandSignature, sizeof(commandSignature)) == 0) {
            g_origDispatchBattleCommand = reinterpret_cast<DispatchBattleCommand>(
                InstallDetour(commandRva, reinterpret_cast<void*>(&Hook_DispatchCocoonCommand),
                              sizeof(commandSignature), "Flameu cocoon blend cues"));
            if (g_origDispatchBattleCommand) {
                PatchVtableSlot(0x00a8fd00, 3, reinterpret_cast<void*>(&Hook_UpdateCocoonBlend),
                                reinterpret_cast<void**>(&g_origUpdateBattleMode), "Flameu cocoon blend update");
            }
        }
    }
    g_flameuSpawnCommand = expected;
    PatchVtableSlot(normalTableRva, 1, reinterpret_cast<void*>(&Hook_FMNormalUpdate),
                    reinterpret_cast<void**>(&g_origFMNormalUpdate), "Flameu field probe");
}

struct NativeFieldXmlPath {
    union {
        char inlinePath[16];
        const char* externalPath;
    };
    size_t length;
    size_t capacity;
};

struct NativeFieldXmlBuffer {
    const char* data;
    uint32_t unknown;
    uint32_t length;
};

static_assert(offsetof(NativeFieldXmlPath, capacity) == 0x18);
static_assert(offsetof(NativeFieldXmlBuffer, length) == 0x0c);

static bool __fastcall LoadAndParseFieldXml(const NativeFieldXmlPath* name,
                                            NativeFieldXmlBuffer* buffer, void* document) {
    using Load = bool(__fastcall*)(const char*, NativeFieldXmlBuffer*, unsigned);
    using Parse = int(__fastcall*)(void*, const char*, size_t);
    const auto load = reinterpret_cast<Load>(g_exeBase + 0x0017cac0);
    const auto parse = reinterpret_cast<Parse>(g_exeBase + 0x006481a0);
    const char* path = name->capacity >= 16 ? name->externalPath : name->inlinePath;
    if (g_flameuBattleRequested.load()) Log("[FlameuStage] Field settings request %s", path);

    constexpr char prefix[] = "ROOT:Saves/field/";
    if (strncmp(path, prefix, sizeof(prefix) - 1) == 0) {
        // Keep the input alive while the native loader consumes the parsed document.
        static std::vector<uint8_t> fieldXml[5];
        for (size_t i = 0; i < std::size(kFallenRuinsDefs); ++i) {
            const std::string filename = std::string(kFallenRuinsDefs[i].mapName) + ".xml";
            if (filename != path + sizeof(prefix) - 1) continue;

            auto& bytes = fieldXml[i];
            if (bytes.empty()) {
                const std::wstring diskPath = g_vfsRoot + L"PACK01\\Saves\\field\\"
                    + std::wstring(filename.begin(), filename.end());
                if (!ReadDiskFile(diskPath, bytes) || bytes.size() > 0x40000) bytes.clear();
            }
            if (!bytes.empty()) {
                const int result = parse(document, reinterpret_cast<const char*>(bytes.data()), bytes.size());
                Log("[FallenRuins] Field XML %s: parser result %d", filename.c_str(), result);
                return result == 0;
            }
            Log("[FallenRuins] Field XML missing or unreadable: %s", filename.c_str());
            break;
        }
    }
    return load(path, buffer, 0x40000) && parse(document, buffer->data, buffer->length) == 0;
}

static bool __fastcall LoadAndParseBattleArenaXml(const char* path,
                                                  NativeFieldXmlBuffer* buffer, void* document) {
    using Load = bool(__fastcall*)(const char*, NativeFieldXmlBuffer*, unsigned);
    using Parse = int(__fastcall*)(void*, const char*, size_t);
    const auto load = reinterpret_cast<Load>(g_exeBase + 0x0017cac0);
    const auto parse = reinterpret_cast<Parse>(g_exeBase + 0x006481a0);
    if (g_flameuBattleRequested.load() && strcmp(path, "ROOT:Saves/field/BF_POINT25.xml") == 0) {
        static std::vector<uint8_t> settings;
        if (settings.empty()) {
            const auto file = g_exeDir +
                L"Mods\\PlayableLogy\\FlameuStage\\sophie_battle_arena\\BF_POINT25\\BF_POINT25.xml";
            if (!ReadDiskFile(file, settings) || settings.size() > 0x40000) settings.clear();
        }
        if (!settings.empty()) {
            const int result = parse(document, reinterpret_cast<const char*>(settings.data()), settings.size());
            Log("[FlameuStage] BF_POINT25 battle settings parser result %d", result);
            return result == 0;
        }
    }
    return load(path, buffer, 0x40000) && parse(document, buffer->data, buffer->length) == 0;
}

static bool __fastcall SetFlameuTargetCamera(const uint8_t* targetState) {
    auto* battle = *reinterpret_cast<uint8_t* const*>(targetState + 0x08);
    using SetNativeTargetCamera = bool(__fastcall*)(void*);
    const auto setNative = reinterpret_cast<SetNativeTargetCamera>(g_exeBase + 0x0041ca10);
    if (!g_flameuBattleRequested.load()) return setNative(battle + 0x3058);

    // The enemy-target state calls here only when the selected target is an
    // enemy. Anchor the eye to the active party member and aim at the target,
    // as the source boss-target camera does. Camera units are hundredths.
    constexpr int camera[] = {
        0x7500000d, -1, 0, 25, 3,
        0x74000001, 1,
        0x74000003, 5, 10000, 2, -120, 350, -700,
        0x74000006, 5, 10001, 8, 0, 370, 0,
        0x7f000000
    };
    using DispatchCamera = void(__fastcall*)(const int*, float, bool);
    const auto dispatch = reinterpret_cast<DispatchCamera>(g_exeBase + 0x00280660);
    dispatch(camera, 0.0f, true);
    Log("[FlameuStage] Applied raised enemy-target camera");
    return true;
}

static void InstallFlameuTargetCamera() {
    if (!g_flameuBattleProbe) return;
    constexpr uint32_t rva = 0x0037906a;
    constexpr uint8_t expected[] = {
        0x48, 0x8b, 0x4e, 0x08, 0x48, 0x81, 0xc1, 0x58, 0x30, 0x00,
        0x00, 0xe8, 0x96, 0x39, 0x0a, 0x00, 0x84, 0xc0, 0x75, 0x1b,
    };
    uint8_t replacement[] = {
        0x48, 0x89, 0xf1,                    // mov rcx, rsi
        0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, SetFlameuTargetCamera
        0xff, 0xd0,                          // call rax
        0x84, 0xc0,                          // test al, al
        0x75, 0x1c,                          // jnz native success path
        0x90,
    };
    static_assert(sizeof(replacement) == sizeof(expected));
    const auto hook = reinterpret_cast<uintptr_t>(&SetFlameuTargetCamera);
    memcpy(replacement + 5, &hook, sizeof(hook));
    PatchBytesVerified(rva, expected, replacement, sizeof(replacement), "Flameu enemy-target camera");
}

static void InstallFlameuArenaSettings() {
    if (!g_flameuBattleProbe) return;
    constexpr uint32_t rva = 0x0040ef12;
    constexpr uint32_t failure = 0x004103ae;
    constexpr uint8_t expected[] = {
        0xe8, 0xa9, 0xdb, 0xd6, 0xff, 0x84, 0xc0, 0x0f, 0x84, 0x8f, 0x14, 0x00,
        0x00, 0x44, 0x8b, 0x85, 0xe4, 0x00, 0x00, 0x00, 0x48, 0x8d, 0x8d, 0x50,
        0x01, 0x00, 0x00, 0x48, 0x8b, 0x95, 0xd8, 0x00, 0x00, 0x00, 0xe8, 0x67,
        0x92, 0x23, 0x00, 0x85, 0xc0, 0x0f, 0x85, 0x6d, 0x14, 0x00, 0x00,
    };
    const uint8_t instructions[] = {
        0x4c, 0x8d, 0x85, 0x50, 0x01, 0x00, 0x00, // lea r8, [rbp+0x150]
        0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0,      // mov rax, LoadAndParseBattleArenaXml
        0xff, 0xd0,                               // call rax
        0x84, 0xc0,                               // test al, al
        0x0f, 0x84, 0, 0, 0, 0,                   // jz failure
    };
    uint8_t replacement[sizeof(expected)];
    memset(replacement, 0x90, sizeof(replacement));
    memcpy(replacement, instructions, sizeof(instructions));
    const auto hook = reinterpret_cast<uintptr_t>(&LoadAndParseBattleArenaXml);
    memcpy(replacement + 9, &hook, sizeof(hook));
    const int32_t displacement = failure - (rva + sizeof(instructions));
    memcpy(replacement + sizeof(instructions) - sizeof(displacement), &displacement, sizeof(displacement));
    PatchBytesVerified(rva, expected, replacement, sizeof(replacement), "Flameu battle arena settings");
}

static void InstallFallenRuinsFieldXml() {
    // Replace the load/parse block in the field-settings loader. The native
    // success continuation and failure cleanup both keep their original stack.
    constexpr uint32_t rva = 0x00186839;
    constexpr uint32_t failureRva = 0x00188e1a;
    const uint8_t expected[] = {
        0x41, 0xb8, 0x00, 0x00, 0x04, 0x00, 0x48, 0x8d, 0x95, 0xb8, 0x01, 0x00,
        0x00, 0x48, 0x0f, 0x43, 0x8d, 0xd8, 0x00, 0x00, 0x00, 0xe8, 0x6d, 0x62,
        0xff, 0xff, 0x84, 0xc0, 0x0f, 0x84, 0xbf, 0x25, 0x00, 0x00, 0x44, 0x8b,
        0x85, 0xc4, 0x01, 0x00, 0x00, 0x48, 0x8d, 0x8d, 0xd0, 0x01, 0x00, 0x00,
        0x48, 0x8b, 0x95, 0xb8, 0x01, 0x00, 0x00, 0xe8, 0x2b, 0x19, 0x4c, 0x00,
        0x85, 0xc0, 0x0f, 0x85, 0x9d, 0x25, 0x00, 0x00,
    };
    const uint8_t instructions[] = {
        0x48, 0x8d, 0x95, 0xb8, 0x01, 0x00, 0x00,  // lea rdx, [rbp+0x1b8]
        0x4c, 0x8d, 0x85, 0xd0, 0x01, 0x00, 0x00,  // lea r8, [rbp+0x1d0]
        0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0,       // mov rax, LoadAndParseFieldXml
        0xff, 0xd0,                                // call rax
        0x84, 0xc0,                                // test al, al
        0x0f, 0x84, 0, 0, 0, 0,                    // jz failure
    };
    uint8_t replacement[sizeof(expected)];
    memset(replacement, 0x90, sizeof(replacement));
    memcpy(replacement, instructions, sizeof(instructions));
    const auto hook = reinterpret_cast<uintptr_t>(&LoadAndParseFieldXml);
    memcpy(replacement + 16, &hook, sizeof(hook));
    const int32_t fail = failureRva - (rva + sizeof(instructions));
    memcpy(replacement + sizeof(instructions) - sizeof(fail), &fail, sizeof(fail));
    PatchBytesVerified(rva, expected, replacement, sizeof(replacement), "Fallen Ruins field XML");
}

using PFN_FieldRaycast = void*(__fastcall*)(void*, void*, const void*, float, uint32_t);
static PFN_FieldRaycast g_origFieldRaycast = nullptr;

static void* __fastcall Hook_FallenRuinsCameraRaycast(
    void* scene, void* result, const void* ray, float distance, uint32_t mask) {
    const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0)) - g_exeBase;
    // These three call sites are the field camera's obstruction and height probes.
    if (g_inFallenRuins.load() &&
        (caller == 0x0037caff || caller == 0x003851ec || caller == 0x003855f4)) {
        // Each camera caller reads the hit flag before using the coordinates.
        static_cast<uint8_t*>(result)[0x28] = 0;
        return result;
    }
    return g_origFieldRaycast(scene, result, ray, distance, mask);
}

static void InstallFallenRuinsCameraRaycast() {
    constexpr uint32_t rva = 0x006070f0;
    constexpr uint8_t expected[] = {
        0x48, 0x89, 0x5c, 0x24, 0x08,
        0x48, 0x89, 0x74, 0x24, 0x10,
        0x48, 0x89, 0x7c, 0x24, 0x18,
    };
    if (memcmp(reinterpret_cast<const void*>(g_exeBase + rva), expected, sizeof(expected)) != 0) {
        Log("[FallenRuins] Camera raycast signature mismatch");
        return;
    }
    g_origFieldRaycast = reinterpret_cast<PFN_FieldRaycast>(
        InstallDetour(rva, reinterpret_cast<void*>(&Hook_FallenRuinsCameraRaycast),
                      sizeof(expected), "Fallen Ruins camera raycast"));
}

static void InstallFallenRuinsStage() {
    const auto* palace = reinterpret_cast<const FieldMapTableEntry*>(
        g_exeBase + 0x0094ab10 + kFallenRuinsSlots[0] * sizeof(FieldMapTableEntry));
    if (!palace->mapName || strcmp(palace->mapName, "L06_FALLENPALACE_01") != 0) {
        Log("[FallenRuins] Missing expected Fallen Palace world-map slot");
        return;
    }

    InstallFallenRuinsFieldXml();
    InstallFlameuArenaSettings();
    InstallFlameuTargetCamera();
    InstallFallenRuinsCameraRaycast();
    // The temporary world-map entrance now leads to the Escha & Logy region.
    const char* originalName = reinterpret_cast<const char*>(g_exeBase + 0x008d1b20);
    const char* expectedNames[] = {originalName, originalName};
    static constexpr char regionName[] = "Fallen Garden(Floating City Core)";
    const char* replacementNames[] = {regionName, regionName};
    PatchBytesVerified(0x00ed4a40, reinterpret_cast<const uint8_t*>(expectedNames),
                       reinterpret_cast<const uint8_t*>(replacementNames), sizeof(expectedNames),
                       "Fallen Ruins world-map name");
    BuildFallenRuinsDoors();
    for (size_t i = 0; i < std::size(kFallenRuinsDefs); ++i) {
        WriteFieldMapEntry(kFallenRuinsSlots[i], kFallenRuinsDefs[i]);
    }
    RegisterFallenRuinsDoors();
    PatchVtableSlot(0x00a9c4d8, 4, reinterpret_cast<void*>(&Hook_FMChangeFieldEnter), reinterpret_cast<void**>(&g_origFMChangeFieldEnter), "FMStateChangeFieldMap::Enter");
    if (PatchVtableSlot(0x00a9c4d8, 0, reinterpret_cast<void*>(&Hook_FMChangeFieldDestroy),
                        reinterpret_cast<void**>(&g_origFMChangeFieldDestroy), "FMStateChangeFieldMap::Destroy")) {
        InstallFallenRuinsSoundMute();
        InstallFallenRuinsPositionalMute();
    }
    PatchVtableSlot(0x00a9c508, 4, reinterpret_cast<void*>(&Hook_FMChangeWorldMapEnter), reinterpret_cast<void**>(&g_origFMChangeWorldMapEnter), "FMStateChangeWorldMap::Enter");
    Log("[FallenRuins] Fallen Palace world-map entry (field slot 77) loads AREA_13_01.");
}

static DWORD WINAPI Slot10MonitorThread(LPVOID) {
    bool prevF9 = false;
    bool prevF10 = false;
    while (true) {
        Sleep(250);
        bool f9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        if (f9 && !prevF9) {
            TryRecruitLogy(true);
        }
        prevF9 = f9;
        bool f10 = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
        if (f10 && !prevF10) {
            DumpHangSnapshot();
        }
        prevF10 = f10;
        if (g_autoRecruit) {
            TryRecruitLogy(false);
        }
    }
    return 0;
}

// Isolated Battle & Skill Voice Tables for Logy (PARTY_LOGIX = 9)
// Leaving ALL 10 vanilla slots (0..9, where slot 9 is Sophie's 1st-outfit voice set!) 100% untouched!
static int32_t g_logyVoiceT1[23][2] = {
    { 15649, -1 }, { 15651, -1 }, { 15653, -1 }, { 15655, -1 }, { 15657, -1 },
    { 15659, -1 }, { 15661, -1 }, { 15663, -1 }, { 15665, -1 }, { 15667, -1 },
    { 15669, -1 }, { 15671, -1 }, { 15673, -1 }, { 15675, -1 },
    { 15697, -1 }, { 15698, -1 }, // Sophie-specific [14..15]
    { 15677, -1 }, { 15679, -1 }, { 15681, -1 }, { 15683, -1 }, { 15685, -1 }, { 15687, -1 },
    { -1, -1 }
};

static int32_t g_logyVoiceT2[22][2] = {
    { 15691, -1 }, { 15692, -1 }, { 15693, -1 },
    { 15697, -1 }, { 15698, -1 }, { 15699, -1 },
    { 15703, -1 }, { 15704, -1 }, { 15705, -1 },
    { 15709, -1 }, { 15710, -1 }, { 15711, -1 },
    { 15715, -1 }, { 15716, -1 }, { 15717, -1 },
    { 15721, -1 }, { 15722, -1 }, { 15723, -1 },
    { -1, -1 },
    { 15727, -1 }, { 15728, -1 }, { 15729, -1 },
};

static int32_t  g_logySkillTriplets[31][6] = {};
static int32_t* g_logySkillPtrs[31] = {};

static void InitIsolatedLogyVoiceTables() {
    static const int32_t kSkillTriplets[7][3] = {
        { 15733, 15734, 15735 }, // Skill 1 (Skill_PARTY_LOGY_1)
        { 15739, 15740, 15741 }, // Skill 2 (Skill_PARTY_LOGY_2)
        { 15751, 15752, 15753 }, // Skill 3 (Skill_PARTY_LOGY_4 buff)
        { 15745, 15746, 15747 }, // Skill 4 (Skill_PARTY_LOGY_3 6-hit combo)
        { 15757, 15758, 15759 }, // Support / Skill 5
        { 15763, 15764, 15765 }, // Support / Skill 6
        { 15769, 15770, 15771 }, // Special Attack (Skill_PARTY_LOGY_30)
    };
    for (int s = 0; s < 31; ++s) {
        int grp = 0;
        if      (s == 0 || s == 1) grp = 0;
        else if (s == 2 || s == 3) grp = 0; // Skill 1
        else if (s == 4 || s == 5) grp = 1; // Skill 2
        else if (s == 6 || s == 7) grp = 2; // Skill 3
        else if (s == 8 || s == 9) grp = 3; // Skill 4
        else if (s >= 24 && s <= 25) grp = 6; // Special
        else grp = 4 + (s % 2);
        g_logySkillTriplets[s][0] = kSkillTriplets[grp][0]; g_logySkillTriplets[s][1] = -1;
        g_logySkillTriplets[s][2] = kSkillTriplets[grp][1]; g_logySkillTriplets[s][3] = -1;
        g_logySkillTriplets[s][4] = kSkillTriplets[grp][2]; g_logySkillTriplets[s][5] = -1;
        g_logySkillPtrs[s] = g_logySkillTriplets[s];
    }
}

static bool IsLogyBattleActor(void* actor) {
    if (!actor) return false;
    uintptr_t logyPm = reinterpret_cast<uintptr_t>(g_logyMember);
    const uintptr_t* q = reinterpret_cast<const uintptr_t*>(actor);
    for (int i = 0; i < 64; ++i) { // scan first 512 bytes of BattleActor for &g_logyMember
        if (q[i] == logyPm) return true;
    }
    return false;
}

typedef void (__fastcall* PFN_PlayBattleSkillVoice)(void* actor, int32_t slot);
static PFN_PlayBattleSkillVoice g_origPlayBattleSkillVoice = nullptr;

static void __fastcall Hook_PlayBattleSkillVoice(void* actor, int32_t slot) {
    int32_t field78 = actor ? *reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(actor) + 0x78) : -999;
    bool isLogy = (field78 == 9);
    Log("[VoiceTrace] PlayBattleSkillVoice(actor=%p, field78=%d, isLogy=%d, slot=%d)",
        actor, field78, isLogy ? 1 : 0, slot);
    if (isLogy && g_origPlayBattleSkillVoice) {
        auto master = reinterpret_cast<int32_t***>(g_exeBase + 0x00edd160);
        int32_t** saved = master[9];
        master[9] = g_logySkillPtrs;
        g_origPlayBattleSkillVoice(actor, slot);
        master[9] = saved;
        return;
    }
    if (g_origPlayBattleSkillVoice) g_origPlayBattleSkillVoice(actor, slot);
}

// Helper called from our 0x0041e912 assembly stub ONLY when partyId (r8d) == 9 (Logy!)
static int32_t* __fastcall LookupLogyBattleVoicePair(int32_t tableType, int32_t eventIdx) {
    int32_t* res = nullptr;
    if (tableType == 0 && eventIdx >= 0 && eventIdx < 23) {
        res = g_logyVoiceT1[eventIdx];
    } else if (tableType == 1 && eventIdx >= 22 && eventIdx < 44) {
        res = g_logyVoiceT2[eventIdx - 22];
    }
    Log("[VoiceTrace] LogyBattleVoice(T%d, event=%d) -> vid=%d",
        tableType + 1, eventIdx, res ? res[0] : -1);
    return res;
}

static int32_t __fastcall Hook_GetBattleSkillVoice(int32_t charaIdx, int32_t slot) {
    auto master = reinterpret_cast<int32_t***>(g_exeBase + 0x00edd160);
    if (charaIdx < 0 || charaIdx > 9 || slot < 0 || slot > 36) return -1;
    int32_t** tbl = master[charaIdx];
    if (!tbl) return -1;
    int32_t* triplet = tbl[slot];
    if (!triplet) return -1;
    typedef int32_t (__fastcall* PFN_Rand)();
    auto fnRand = reinterpret_cast<PFN_Rand>(g_exeBase + 0x005d8a10);
    int32_t r = fnRand() % 3;
    int32_t vid = triplet[r * 2];
    uintptr_t caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0)) - g_exeBase;
    Log("[VoiceTrace] GetBattleSkillVoice(charaIdx=%d, slot=%d) -> vid=%d (caller=0x%08x)",
        charaIdx, slot, vid, static_cast<unsigned>(caller));
    return vid;
}

using NativeCharaPoseUpdate = void(__fastcall*)(uint8_t*);
static NativeCharaPoseUpdate g_origCharaPoseUpdate = nullptr;

static void __fastcall Hook_CharaPoseUpdate(uint8_t* model) {
    const bool logyPose = *reinterpret_cast<const uint32_t*>(model + 0x83c) == 9 &&
        *reinterpret_cast<const uint32_t*>(model + 0x844) == 24 && model[0x5a9] != 0;
    g_origCharaPoseUpdate(model);
    if (!logyPose || model[0x5a9] != 0 ||
        !*reinterpret_cast<const void* const*>(model + 0x550)) return;

    static std::atomic<unsigned> sampleCount{0};
    const unsigned sample = sampleCount.fetch_add(1, std::memory_order_relaxed);
    if (sample > 1200 || sample % 12 != 0) return;

    using ReadBoneMatrix = const float*(__fastcall*)(const void*, int);
    const auto read = reinterpret_cast<ReadBoneMatrix>(g_exeBase + 0x005f48e0);
    constexpr int pairs[][2] = {{107, 113}, {121, 127}, {128, 134}, {142, 148}, {149, 151}};
    Log("[NativeClothPose] sample=%u model=%p", sample, model);
    for (const auto& pair : pairs) {
        const auto* root = read(model, pair[0]);
        const auto* tip = read(model, pair[1]);
        Log("[NativeClothPose] bones=%d..%d delta=(%.2f,%.2f,%.2f) scale=(%.2f,%.2f,%.2f)",
            pair[0], pair[1], tip[12] - root[12], tip[13] - root[13], tip[14] - root[14],
            std::hypot(tip[0], tip[1], tip[2]), std::hypot(tip[4], tip[5], tip[6]),
            std::hypot(tip[8], tip[9], tip[10]));
    }
}

static void InstallNativeClothPoseTrace() {
    constexpr uint32_t tableRva = 0x00a976d8;
    constexpr size_t poseSlot = 12;
    const auto* table = reinterpret_cast<const uintptr_t*>(g_exeBase + tableRva);
    if (table[poseSlot] == g_exeBase + 0x0042e5a0) {
        PatchVtableSlot(tableRva, poseSlot, reinterpret_cast<void*>(&Hook_CharaPoseUpdate),
                        reinterpret_cast<void**>(&g_origCharaPoseUpdate), "Logy native cloth pose trace");
    }
}

using PFN_WeaponCtrlInit = void(*)(void* wc);
static PFN_WeaponCtrlInit g_origWeaponCtrlInit = nullptr;
static void Hook_WeaponCtrlInit(void* wc) {
    g_origWeaponCtrlInit(wc);
    auto u = reinterpret_cast<uint8_t*>(wc);
    uint8_t* model = *reinterpret_cast<uint8_t**>(u);
    uint32_t charaId   = model ? *reinterpret_cast<uint32_t*>(model + 0x83c) : 0xffffffffu;
    uint32_t baseTagId = model ? *reinterpret_cast<uint32_t*>(model + 0x844) : 0;
    uint8_t* wBegin = *reinterpret_cast<uint8_t**>(u + 0x10);
    uint8_t* wEnd   = *reinterpret_cast<uint8_t**>(u + 0x18);
    size_t nWeps = (wEnd >= wBegin) ? static_cast<size_t>(wEnd - wBegin) / 0x24 : 0;
    int32_t node0 = (nWeps > 0 && wBegin) ? *reinterpret_cast<int32_t*>(wBegin + 4) : -1;
    uint8_t wepNo = u[0x28];
    uint8_t vis   = u[0x29];
    if (charaId == 9 || charaId == 1) {
        Log("[WeaponTrace] WeaponCtrlInit wc=%p charaId=%u baseTagId=%u nWeps=%zu node0=%d wepNo=%u vis=0x%02x",
            wc, charaId, baseTagId, nWeps, node0, wepNo, vis);
    }
    if (model && (charaId == 9 || baseTagId == 24 || charaId == 1)) {
        const auto* const* parts = *reinterpret_cast<const uint8_t* const* const*>(model + 0x30);
        const auto* const* end = *reinterpret_cast<const uint8_t* const* const*>(model + 0x38);
        const auto* modelPart = parts && end != parts ? *parts : nullptr;
        Log("[NativeCloth] chara=%u baseTag=%u model=%p resource=%p instance=%p attachment=%p",
            charaId, baseTagId, model,
            *reinterpret_cast<void* const*>(model + 0x558),
            *reinterpret_cast<void* const*>(model + 0x550),
            modelPart ? *reinterpret_cast<void* const*>(modelPart + 0x58) : nullptr);
    }
    if (charaId == 9 && node0 > 0 && model) {
        using PFN_WepUpd = void(*)(void*);
        using PFN_SetNodeVis = void(*)(void*, uint8_t, int32_t);
        reinterpret_cast<PFN_WepUpd>(g_exeBase + 0x00049c00)(wc);
        reinterpret_cast<PFN_SetNodeVis>(g_exeBase + 0x005f54a0)(model, 1, node0);
        Log("[WeaponTrace] Forced WeaponCtrlUpdate + SetNodeVisible(model=%p, 1, node=%d) for Logy!", model, node0);
    }
}

static void Hook_SetWeaponVisible(void* wc, uint8_t vis) {
    auto u = reinterpret_cast<uint8_t*>(wc);
    uint8_t* model = *reinterpret_cast<uint8_t**>(u);
    uint32_t charaId = model ? *reinterpret_cast<uint32_t*>(model + 0x83c) : 0xffffffffu;
    if (charaId == 9) {
        Log("[WeaponTrace] SetWeaponVisible(Logy wc=%p, vis=%u) -> forcing 1", wc, vis);
        vis = 1;
    }
    u[0x29] = vis ? 0xFF : 0x00;
}

static void Hook_SetWeaponVisibleBit(void* wc, uint8_t vis, uint8_t bit) {
    auto u = reinterpret_cast<uint8_t*>(wc);
    uint8_t* model = *reinterpret_cast<uint8_t**>(u);
    uint32_t charaId = model ? *reinterpret_cast<uint32_t*>(model + 0x83c) : 0xffffffffu;
    if (charaId == 9) {
        Log("[WeaponTrace] SetWeaponVisibleBit(Logy wc=%p, vis=%u, bit=%u) -> forcing 1", wc, vis, bit);
        vis = 1;
    }
    uint8_t mask = static_cast<uint8_t>(1u << bit);
    if (vis) u[0x29] |= mask;
    else     u[0x29] &= static_cast<uint8_t>(~mask);
}

using PFN_WeaponCtrlUpdate = void(*)(void* wc);
static PFN_WeaponCtrlUpdate g_origWeaponCtrlUpdate = nullptr;
static void* g_lastLoggedLogyWc = nullptr;
static void Hook_WeaponCtrlUpdate(void* wc) {
    auto u = reinterpret_cast<uint8_t*>(wc);
    uint8_t* model = *reinterpret_cast<uint8_t**>(u);
    uint32_t charaId = model ? *reinterpret_cast<uint32_t*>(model + 0x83c) : 0xffffffffu;
    if (charaId == 9 && wc != g_lastLoggedLogyWc) {
        g_lastLoggedLogyWc = wc;
        int32_t f8 = *reinterpret_cast<int32_t*>(u + 8);
        uint8_t* wBegin = *reinterpret_cast<uint8_t**>(u + 0x10);
        uint8_t* wEnd   = *reinterpret_cast<uint8_t**>(u + 0x18);
        size_t nWeps = (wEnd >= wBegin) ? static_cast<size_t>(wEnd - wBegin) / 0x24 : 0;
        int32_t node0 = (nWeps > 0 && wBegin) ? *reinterpret_cast<int32_t*>(wBegin + 4) : -1;
        Log("[WeaponTrace] WeaponCtrlUpdate(Logy wc=%p) f8=%d nWeps=%zu node0=%d wepNo=%d vis=0x%02x",
            wc, f8, nWeps, node0, static_cast<int>(static_cast<int8_t>(u[0x28])), u[0x29]);
    }
    g_origWeaponCtrlUpdate(wc);
}

static void InstallSlot10Patches() {
    g_exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
    g_mainThreadId = GetCurrentThreadId();
    Log("[Slot10] Installing 10th Party Member (PARTY_LOGIX) patches (base=0x%llx, mainTid=%lu)...",
        static_cast<unsigned long long>(g_exeBase), static_cast<unsigned long>(g_mainThreadId));

    // Populate Logy's 104-byte initial party info
    g_logyInitInfo.gender        = 0;   // Male
    g_logyInitInfo.initLv        = 5;
    g_logyInitInfo.initExp       = 145;
    g_logyInitInfo.hp            = 78;
    g_logyInitInfo.mp            = 34;
    g_logyInitInfo.lp            = 32;
    g_logyInitInfo.atk           = 28;
    g_logyInitInfo.def           = 18;
    g_logyInitInfo.spd           = 16;
    g_logyInitInfo.dmgMin        = 7;
    g_logyInitInfo.dmgMax        = 12;
    g_logyInitInfo.breakHp       = 420;
    g_logyInitInfo.breakRec      = 4;
    g_logyInitInfo.breakAutoHeal = 1;
    g_logyInitInfo.equip[0]      = 596; // Knight Blade (PC04/PC09) -> renders Logy's Shallie Alchemic Sword!
    g_logyInitInfo.equip[1]      = 687; // Traveler's Coat
    for (int i = 2; i < 9; ++i) g_logyInitInfo.equip[i] = -1;
    g_logyInitInfo.pad5c         = 0;
    // The battle actor expects Julio's sentinel-terminated setup records here.
    const auto* nativePartyInfo = reinterpret_cast<const PartyInitInfo*>(g_exeBase + 0x00e71c40);
    g_logyInitInfo.growthPtr     = nativePartyInfo[4].growthPtr;

    // 1. Verified cmp reg, 8 -> cmp reg, 9 byte patches
    const uint8_t cmpEax8[] = { 0x83, 0xF8, 0x08 }, cmpEax9[] = { 0x83, 0xF8, 0x09 };
    const uint8_t cmpEcx8[] = { 0x83, 0xF9, 0x08 }, cmpEcx9[] = { 0x83, 0xF9, 0x09 };
    const uint8_t cmpEdx8[] = { 0x83, 0xFA, 0x08 }, cmpEdx9[] = { 0x83, 0xFA, 0x09 };
    const uint8_t cmpEbx8[] = { 0x83, 0xFB, 0x08 }, cmpEbx9[] = { 0x83, 0xFB, 0x09 };
    const uint8_t cmpEbp8[] = { 0x83, 0xFD, 0x08 }, cmpEbp9[] = { 0x83, 0xFD, 0x09 };
    const uint8_t cmpEsi8[] = { 0x83, 0xFE, 0x08 }, cmpEsi9[] = { 0x83, 0xFE, 0x09 };
    const uint8_t cmpEdi8[] = { 0x83, 0xFF, 0x08 }, cmpEdi9[] = { 0x83, 0xFF, 0x09 };
    const uint8_t cmpRax30_8[] = { 0x83, 0x78, 0x30, 0x08 }, cmpRax30_9[] = { 0x83, 0x78, 0x30, 0x09 };

    PatchBytesVerified(0x002d4f97, cmpEcx8,    cmpEcx9,    3, "PartyMember::ValidateId_2d4f90");
    PatchBytesVerified(0x002d5155, cmpEax8,    cmpEax9,    3, "PartyMember::GetCharaId");
    PatchBytesVerified(0x002d5165, cmpEcx8,    cmpEcx9,    3, "CharaIdToPartyId");
    PatchBytesVerified(0x002d53db, cmpEcx8,    cmpEcx9,    3, "PartyMember::SkillList_2d53db");
    // These callers delegate to growth hooks that handle Logy separately.
    PatchBytesVerified(0x002d3092, cmpEcx8, cmpEcx9, 3, "PartyMember::AddExp growth overflow");
    PatchBytesVerified(0x002d5416, cmpEcx8, cmpEcx9, 3, "PartyMember::SkillList growth lookup");
    PatchBytesVerified(0x002d581d, cmpEcx8, cmpEcx9, 3, "PartyMember::Skill growth lookup 2d581d");
    PatchBytesVerified(0x002d5b40, cmpEcx8, cmpEcx9, 3, "PartyMember::Skill growth lookup 2d5b40");
    PatchBytesVerified(0x002d615b, cmpEcx8, cmpEcx9, 3, "PartyMember::LevelUp Growth Points");
    PatchBytesVerified(0x002d5436, cmpEcx8,    cmpEcx9,    3, "PartyMember::SkillList_2d5436");
    PatchBytesVerified(0x002d552f, cmpEcx8,    cmpEcx9,    3, "PartyMember::Skill_2d552f");
    PatchBytesVerified(0x002d556f, cmpEcx8,    cmpEcx9,    3, "PartyMember::Skill_2d556f");
    PatchBytesVerified(0x002d55b9, cmpEcx8,    cmpEcx9,    3, "PartyMember::Skill_2d55b9");
    PatchBytesVerified(0x002d5606, cmpEax8,    cmpEax9,    3, "PartyMember::Skill_2d5606");
    PatchBytesVerified(0x002d560c, cmpEcx8,    cmpEcx9,    3, "PartyMember::Skill_2d560c");
    PatchBytesVerified(0x002d5670, cmpEsi8,    cmpEsi9,    3, "PartyMember::Skill_2d5670");
    PatchBytesVerified(0x002d56e4, cmpEcx8,    cmpEcx9,    3, "PartyMember::Skill_2d56e4");
    PatchBytesVerified(0x002d57f1, cmpEsi8,    cmpEsi9,    3, "PartyMember::Skill_2d57f1");
    PatchBytesVerified(0x002d583a, cmpEcx8,    cmpEcx9,    3, "PartyMember::Skill_2d583a");
    PatchBytesVerified(0x002d5a0b, cmpEcx8,    cmpEcx9,    3, "PartyMember::Skill_2d5a0b");
    PatchBytesVerified(0x002d5ab1, cmpEdi8,    cmpEdi9,    3, "PartyMember::Skill_2d5ab1");
    PatchBytesVerified(0x002d5b5e, cmpEcx8,    cmpEcx9,    3, "PartyMember::Skill_2d5b5e");
    PatchBytesVerified(0x002d5c9e, cmpEbp8,    cmpEbp9,    3, "PartyMember::Skill_2d5c9e");
    PatchBytesVerified(0x002d61c8, cmpEcx8,    cmpEcx9,    3, "PartyMember::RecalcStats_2d61c8");
    PatchBytesVerified(0x002d6250, cmpEcx8,    cmpEcx9,    3, "IsValidPartyId");
    PatchBytesVerified(0x0032a082, cmpEcx8,    cmpEcx9,    3, "PartyRoster::AddBattle");
    PatchBytesVerified(0x0032a0c0, cmpEcx8,    cmpEcx9,    3, "PartyRoster::RemoveBattle");
    PatchBytesVerified(0x0032a102, cmpEcx8,    cmpEcx9,    3, "PartyRoster::SetBattleSlot");
    PatchBytesVerified(0x0032a29a, cmpEbx8,    cmpEbx9,    3, "PartyRoster::CheckJoined");
    PatchBytesVerified(0x0032aa62, cmpEcx8,    cmpEcx9,    3, "PartyRoster::FindRosterSlot");
    PatchBytesVerified(0x0032aa90, cmpEcx8,    cmpEcx9,    3, "PartyRoster::CanJoin");
    PatchBytesVerified(0x003aea3f, cmpRax30_8, cmpRax30_9, 4, "PartySelect::EnableGridSlot");
    PatchBytesVerified(0x003b4242, cmpEdx8,    cmpEdx9,    3, "PartyIcon::SetPortrait");
    PatchBytesVerified(0x003b4a1b, cmpEdi8,    cmpEdi9,    3, "Formation::SetDiamondSlots");
    PatchBytesVerified(0x003b519f, cmpEdx8,    cmpEdx9,    3, "Formation::SetSingleDiamondSlot");
    PatchBytesVerified(0x003a3314, cmpEdx8,    cmpEdx9,    3, "Equip::GetUsedItemPoints");
    PatchBytesVerified(0x003a3494, cmpEdx8,    cmpEdx9,    3, "Equip::GetMaxItemPoints");
    PatchBytesVerified(0x000cbb92, cmpEdx8,    cmpEdx9,    3, "EquipSlotList::RefreshBattleTab");
    PatchBytesVerified(0x000cbdef, cmpEdx8,    cmpEdx9,    3, "EquipSlotList::SetPartyId");
    PatchBytesVerified(0x000cbeed, cmpEdx8,    cmpEdx9,    3, "EquipSlotList::RefreshItemTab");

    // 1c. Guard ALL GrowManager (0x3f9770..0x3f99de) functions against partyId > 8 (or < 0)
    g_origAddGrowExp = reinterpret_cast<PFN_AddGrowExp>(
        InstallDetour(0x003f9770, reinterpret_cast<void*>(&Hook_AddGrowExp), 16, "GrowMgr::AddGrowExp"));
    WriteAbsJmp(0x003f9830, reinterpret_cast<void*>(&Hook_AddGrowPts),    "GrowMgr::AddGrowPts");
    WriteAbsJmp(0x003f9840, reinterpret_cast<void*>(&Hook_AddGrowField2), "GrowMgr::AddGrowField2");
    g_origCheckSkillGrowState = reinterpret_cast<PFN_CheckSkillGrowState>(
        InstallDetour(0x003f9850, reinterpret_cast<void*>(&Hook_CheckSkillGrowState), 15, "GrowMgr::CheckSkillGrowState"));
    WriteAbsJmp(0x003f9910, reinterpret_cast<void*>(&Hook_UpdateGrowExp),  "GrowMgr::UpdateGrowExp");
    WriteAbsJmp(0x003f9980, reinterpret_cast<void*>(&Hook_GetGrowExp),     "GrowMgr::GetGrowExp");
    WriteAbsJmp(0x003f9990, reinterpret_cast<void*>(&Hook_GetGrowNodeVec), "GrowMgr::GetGrowNodeVec");
    WriteAbsJmp(0x003f99d0, reinterpret_cast<void*>(&Hook_GetGrowPtsPtr),  "GrowMgr::GetGrowPtsPtr");
    InstallLogyGrowStorage();
    if (!g_logyGrowthEnabled) {
        Log("[Slot10] Logy's growth menu is read-only (LogyGrowth=0)");
    }
    constexpr uint8_t pendingExpSignature[] = {0x8b, 0x05, 0xc2, 0xdd, 0xdc, 0x00, 0xc3};
    constexpr uint8_t bonusSignature[] = {
        0x48, 0x63, 0xc1, 0x48, 0x8d, 0x0d, 0x46, 0xfd, 0x15, 0x01, 0x8b, 0x04, 0x81, 0xc3
    };
    if (memcmp(reinterpret_cast<const void*>(g_exeBase + 0x003cef00),
               pendingExpSignature, sizeof(pendingExpSignature)) == 0) {
        WriteAbsJmp(0x003cef00, reinterpret_cast<void*>(&Hook_GetPendingAlchemyExp), "Pending alchemy EXP recovery");
    }
    if (memcmp(reinterpret_cast<const void*>(g_exeBase + 0x0003cf80),
               bonusSignature, sizeof(bonusSignature)) == 0) {
        WriteAbsJmp(0x0003cf80, reinterpret_cast<void*>(&Hook_GetGameBonus), "EXP bonus recovery");
    }

    // 1b. Redirect GetPartyMemberById & PartyRoster accessors to isolated g_logyMember for partyId==9
    //     (so we NEVER write past g_partyMembers[8] into 0x1412203a0 World Map state!)
    WriteAbsJmp(0x003cea50, reinterpret_cast<void*>(&Hook_GetPartyMemberById),        "GetPartyMemberById_3cea50");
    WriteAbsJmp(0x003cea80, reinterpret_cast<void*>(&Hook_GetPartyMemberById),        "GetPartyMemberById_3cea80");
    WriteAbsJmp(0x0032a4e0, reinterpret_cast<void*>(&Hook_FillActiveBattlePartyPtrs), "PartyRoster::FillActivePtrs");
    WriteAbsJmp(0x0032a7f0, reinterpret_cast<void*>(&Hook_GetJoinedPartyMember),      "PartyRoster::GetJoinedMember");
    WriteAbsJmp(0x0032a950, reinterpret_cast<void*>(&Hook_FillJoinedPartyMemberPtrs), "PartyRoster::FillJoinedPtrs");

    // Patch inside PartyRoster::GetAllJoinedPartyMembers (0x0032a88f..0x0032a8a0, 17 bytes)
    {
        if (!g_trampPool) {
            g_trampPool = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        }
        uint8_t* stub = g_trampPool + g_trampUsed;
        g_trampUsed = (g_trampUsed + 64 + 15) & ~size_t(15);
        uint8_t* p = stub;
        *p++ = 0x83; *p++ = 0xF8; *p++ = 0x09;             // cmp eax, 9
        *p++ = 0x75; *p++ = 0x18;                           // jne +24
        *p++ = 0x48; *p++ = 0xBE;                           // movabs rsi, &g_logyMember
        uint64_t logyAddr = reinterpret_cast<uint64_t>(g_logyMember);
        memcpy(p, &logyAddr, 8); p += 8;
        uint64_t contAddr = g_exeBase + 0x0032a8a0;
        *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
        memcpy(p, &contAddr, 8); p += 8;
        memcpy(p, reinterpret_cast<void*>(g_exeBase + 0x0032a88f), 17); p += 17;
        *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
        memcpy(p, &contAddr, 8); p += 8;
        FlushInstructionCache(GetCurrentProcess(), stub, static_cast<size_t>(p - stub));
        WriteAbsJmp(0x0032a88f, stub, "PartyRoster::GetAllJoined_LogyPtr");
    }

    // 1b1. Hoisted-base inlined g_partyMembers(0x3d0) sites for Battle Items (0x3d0e7c, 0x3ce54a, 0x3d85e7)
    //      These loops hoisted `lea baseReg, [rip+g_partyMembers]` above the loop so the 17-byte scanner skips them.
    {
        if (!g_trampPool) {
            g_trampPool = static_cast<uint8_t*>(VirtualAlloc(nullptr, 65536, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        }
        auto emitAbsJmp = [](uint8_t*& p, uint64_t addr) {
            *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
            memcpy(p, &addr, 8); p += 8;
        };

        // (A) Battle Item Menu (0x003d0e7c..0x003d0e91, 21 bytes):
        //     orig: cmp eax,8; ja 0x3d1005; cdqe; imul rcx,rax,0x3d0; add rcx,rdi
        {
            uint8_t* stub = g_trampPool + g_trampUsed;
            g_trampUsed = (g_trampUsed + 96 + 15) & ~size_t(15);
            uint8_t* p = stub;
            *p++ = 0x83; *p++ = 0xF8; *p++ = 0x09;          // cmp eax, 9
            *p++ = 0x75; *p++ = 0x18;                       // jne +24
            *p++ = 0x48; *p++ = 0xB9;                       // movabs rcx, &g_logyMember
            uint64_t logyAddr = reinterpret_cast<uint64_t>(g_logyMember);
            memcpy(p, &logyAddr, 8); p += 8;
            emitAbsJmp(p, g_exeBase + 0x003d0e97);          // jump past `je` directly to slot loop!
            *p++ = 0x83; *p++ = 0xF8; *p++ = 0x08;          // cmp eax, 8
            *p++ = 0x76; *p++ = 0x0E;                       // jbe +14
            emitAbsJmp(p, g_exeBase + 0x003d1005);          // invalid -> skip
            *p++ = 0x48; *p++ = 0x98;                       // cdqe
            *p++ = 0x48; *p++ = 0x69; *p++ = 0xC8;          // imul rcx, rax, 0x3d0
            uint32_t s3d0 = 0x3d0; memcpy(p, &s3d0, 4); p += 4;
            *p++ = 0x48; *p++ = 0x03; *p++ = 0xCF;          // add rcx, rdi
            emitAbsJmp(p, g_exeBase + 0x003d0e91);
            FlushInstructionCache(GetCurrentProcess(), stub, static_cast<size_t>(p - stub));
            WriteAbsJmp(0x003d0e7c, stub, "BattleItemMenu::GetMember_3d0e7c");
        }

        // (B) CollectAllBattleItems (0x003ce54a..0x003ce55b, 17 bytes) + loop limit 0x003ce5cb (sil < 10)
        //     orig: cmp eax,8; ja 0x3ce5c8; imul rdi,rax,0x3d0; add rdi,r13; je 0x3ce5c8
        {
            uint8_t* stub = g_trampPool + g_trampUsed;
            g_trampUsed = (g_trampUsed + 96 + 15) & ~size_t(15);
            uint8_t* p = stub;
            *p++ = 0x83; *p++ = 0xF8; *p++ = 0x09;          // cmp eax, 9
            *p++ = 0x75; *p++ = 0x18;                       // jne +24
            *p++ = 0x48; *p++ = 0xBF;                       // movabs rdi, &g_logyMember
            uint64_t logyAddr = reinterpret_cast<uint64_t>(g_logyMember);
            memcpy(p, &logyAddr, 8); p += 8;
            emitAbsJmp(p, g_exeBase + 0x003ce55b);
            *p++ = 0x83; *p++ = 0xF8; *p++ = 0x08;          // cmp eax, 8
            *p++ = 0x76; *p++ = 0x0E;                       // jbe +14
            emitAbsJmp(p, g_exeBase + 0x003ce5c8);
            *p++ = 0x48; *p++ = 0x69; *p++ = 0xF8;          // imul rdi, rax, 0x3d0
            uint32_t s3d0 = 0x3d0; memcpy(p, &s3d0, 4); p += 4;
            *p++ = 0x49; *p++ = 0x03; *p++ = 0xFD;          // add rdi, r13
            emitAbsJmp(p, g_exeBase + 0x003ce55b);
            FlushInstructionCache(GetCurrentProcess(), stub, static_cast<size_t>(p - stub));
            WriteAbsJmp(0x003ce54a, stub, "BattleItems::CollectAll_3ce54a");
            const uint8_t cmpSil9[] = { 0x40, 0x80, 0xFE, 0x09 };
            const uint8_t cmpSil10[] = { 0x40, 0x80, 0xFE, 0x0A };
            PatchBytesVerified(0x003ce5cb, cmpSil9, cmpSil10, 4, "BattleItems::CollectAll_Loop10");
        }

        // (C) SyncUsedBattleItem (0x003d85e7..0x003d85f8, 17 bytes) + loop limit 0x003d864c (bpl < 10)
        //     orig: cmp eax,8; ja 0x3d8649; imul rsi,rax,0x3d0; add rsi,r15; je 0x3d8649
        {
            uint8_t* stub = g_trampPool + g_trampUsed;
            g_trampUsed = (g_trampUsed + 96 + 15) & ~size_t(15);
            uint8_t* p = stub;
            *p++ = 0x83; *p++ = 0xF8; *p++ = 0x09;          // cmp eax, 9
            *p++ = 0x75; *p++ = 0x18;                       // jne +24
            *p++ = 0x48; *p++ = 0xBE;                       // movabs rsi, &g_logyMember
            uint64_t logyAddr = reinterpret_cast<uint64_t>(g_logyMember);
            memcpy(p, &logyAddr, 8); p += 8;
            emitAbsJmp(p, g_exeBase + 0x003d85f8);
            *p++ = 0x83; *p++ = 0xF8; *p++ = 0x08;          // cmp eax, 8
            *p++ = 0x76; *p++ = 0x0E;                       // jbe +14
            emitAbsJmp(p, g_exeBase + 0x003d8649);
            *p++ = 0x48; *p++ = 0x69; *p++ = 0xF0;          // imul rsi, rax, 0x3d0
            uint32_t s3d0 = 0x3d0; memcpy(p, &s3d0, 4); p += 4;
            *p++ = 0x49; *p++ = 0x03; *p++ = 0xF7;          // add rsi, r15
            emitAbsJmp(p, g_exeBase + 0x003d85f8);
            FlushInstructionCache(GetCurrentProcess(), stub, static_cast<size_t>(p - stub));
            WriteAbsJmp(0x003d85e7, stub, "BattleItems::SyncUsed_3d85e7");
            const uint8_t cmpBpl9[] = { 0x40, 0x80, 0xFD, 0x09 };
            const uint8_t cmpBpl10[] = { 0x40, 0x80, 0xFD, 0x0A };
            PatchBytesVerified(0x003d864c, cmpBpl9, cmpBpl10, 4, "BattleItems::SyncUsed_Loop10");
        }

        // (D) Battle Item-Use EBD Script Selector (0x0040e2f3..0x0040e303, 16 bytes):
        //     orig: movsxd rax, [rcx+0x83c]; cmp eax, 8; ja 0x40e429
        //     Maps partyId == 9 (Logy) -> case 4 (PC04A THROW/HOIST/ORDER .ebd scripts, which run on ACTOR_SELF
        //     and play Logy's own PC09A B_ITEM_01/02/03 animations from CharaBase.xml!).
        {
            uint8_t* stub = g_trampPool + g_trampUsed;
            g_trampUsed = (g_trampUsed + 96 + 15) & ~size_t(15);
            uint8_t* p = stub;
            // movsxd rax, DWORD PTR [rcx+0x83c]
            *p++ = 0x48; *p++ = 0x63; *p++ = 0x81; *p++ = 0x3C; *p++ = 0x08; *p++ = 0x00; *p++ = 0x00;
            // cmp eax, 9; jne +5; mov eax, 4
            *p++ = 0x83; *p++ = 0xF8; *p++ = 0x09;
            *p++ = 0x75; *p++ = 0x05;
            *p++ = 0xB8; *p++ = 0x04; *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;
            // cmp eax, 8; jbe +14; jmp 0x14040e429
            *p++ = 0x83; *p++ = 0xF8; *p++ = 0x08;
            *p++ = 0x76; *p++ = 0x0E;
            emitAbsJmp(p, g_exeBase + 0x0040e429);
            emitAbsJmp(p, g_exeBase + 0x0040e303);
            FlushInstructionCache(GetCurrentProcess(), stub, static_cast<size_t>(p - stub));
            WriteAbsJmp(0x0040e2f3, stub, "BattleItemUse::SelectScript_40e2f3");
        }
    }

    // 1b2. Universal .text scanner for ALL inlined `imul dst, src, 0x3d0; lea base, [rip+g_partyMembers]; add res, other`
    //      sequences (17 bytes each) in SaveData/Battle/Equip (e.g. 0x3ce142 GetEquippedWeaponModelNo!).
    //      Patches preceding `cmp reg, 8 -> 9` AND redirects `src == 9` directly to `&g_logyMember`!
    {
        auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_exeBase);
        auto nt  = reinterpret_cast<IMAGE_NT_HEADERS*>(g_exeBase + dos->e_lfanew);
        auto sec = IMAGE_FIRST_SECTION(nt);
        uint32_t textRva = sec[0].VirtualAddress;
        size_t textSize  = sec[0].Misc.VirtualSize;
        uint8_t* code    = reinterpret_cast<uint8_t*>(g_exeBase + textRva);
        uintptr_t pmVa   = g_exeBase + 0x0121e150;
        int redirCount   = 0;

        for (size_t i = 0; i + 17 < textSize; ++i) {
            // Check 7-byte `imul r64, r64, 0x3d0`: (48|49|4c|4d) 69 modrm(11xxxxxx) d0 03 00 00
            if ((code[i] != 0x48 && code[i] != 0x49 && code[i] != 0x4C && code[i] != 0x4D) ||
                code[i + 1] != 0x69 || (code[i + 2] & 0xC0) != 0xC0 ||
                code[i + 3] != 0xD0 || code[i + 4] != 0x03 || code[i + 5] != 0x00 || code[i + 6] != 0x00) {
                continue;
            }
            // Check 7-byte `lea base, [rip + disp32]` -> pmVa at i+7
            if ((code[i + 7] != 0x48 && code[i + 7] != 0x4C) ||
                code[i + 8] != 0x8D || (code[i + 9] & 0xC7) != 0x05) {
                continue;
            }
            int32_t disp = 0;
            memcpy(&disp, code + i + 10, 4);
            if (g_exeBase + textRva + i + 14 + disp != pmVa) continue;

            // Check 3-byte `add res, other` at i+14: (48|49|4c|4d) 03 modrm(11xxxxxx)
            if ((code[i + 14] != 0x48 && code[i + 14] != 0x49 && code[i + 14] != 0x4C && code[i + 14] != 0x4D) ||
                code[i + 15] != 0x03 || (code[i + 16] & 0xC0) != 0xC0) {
                continue;
            }

            // Decode srcReg (index), baseReg (pmVa), resReg (destination of final `add`)
            uint8_t srcReg  = (code[i + 2] & 7) | ((code[i] & 1) ? 8 : 0);
            uint8_t baseReg = ((code[i + 9] >> 3) & 7) | ((code[i + 7] & 4) ? 8 : 0);
            uint8_t resReg  = ((code[i + 16] >> 3) & 7) | ((code[i + 14] & 4) ? 8 : 0);

            // Patch preceding `cmp reg, 8 -> 9` within 40 bytes before i (stopping at CC CC)
            size_t scanStart = (i > 40) ? (i - 40) : 0;
            for (size_t j = i; j > scanStart; --j) {
                if (j >= 2 && code[j - 1] == 0xCC && code[j - 2] == 0xCC) break;
                if (j >= 3 && code[j - 3] == 0x83 && code[j - 2] >= 0xF8 && code[j - 1] == 0x08) {
                    uint8_t nxt = code[j];
                    if (nxt == 0x77 || nxt == 0x76 || nxt == 0x0F || nxt == 0x41 || nxt == 0x44 || nxt == 0x48 || nxt == 0x8B) {
                        uint8_t exp[3] = { 0x83, code[j - 2], 0x08 };
                        uint8_t rep[3] = { 0x83, code[j - 2], 0x09 };
                        char clbl[64];
                        snprintf(clbl, sizeof(clbl), "InlPM_cmp8_%06x", static_cast<unsigned>(textRva + j - 3));
                        PatchBytesVerified(static_cast<uint32_t>(textRva + j - 3), exp, rep, 3, clbl);
                        break;
                    }
                }
            }

            // Build 64-byte redirect stub in g_trampPool:
            //   cmp srcReg_32, 9
            //   jne normal
            //   movabs resReg, &g_logyMember
            //   jmp cont (i + 17)
            // normal:
            //   <original 7-byte imul>
            //   movabs baseReg, pmVa
            //   <original 3-byte add>
            //   jmp cont (i + 17)
            uint8_t* stub = g_trampPool + g_trampUsed;
            g_trampUsed = (g_trampUsed + 96 + 15) & ~size_t(15);
            uint8_t* p = stub;

            if (srcReg >= 8) *p++ = 0x41;
            *p++ = 0x83; *p++ = static_cast<uint8_t>(0xF8 + (srcReg & 7)); *p++ = 0x09; // cmp srcReg, 9
            *p++ = 0x75; *p++ = 0x1B; // jne +27 (10-byte movabs + 3-byte test + 14-byte jmp)
            *p++ = static_cast<uint8_t>(0x48 | (resReg >= 8 ? 1 : 0));
            *p++ = static_cast<uint8_t>(0xB8 + (resReg & 7));
            uint64_t logyAddr = reinterpret_cast<uint64_t>(g_logyMember);
            memcpy(p, &logyAddr, 8); p += 8;
            // CRITICAL: clear ZF (set ZF=0 since g_logyMember != nullptr) so any following `je` (e.g. 0x3ce632!) does NOT branch!
            *p++ = static_cast<uint8_t>(0x48 | (resReg >= 8 ? 5 : 0));
            *p++ = 0x85;
            *p++ = static_cast<uint8_t>(0xC0 | ((resReg & 7) << 3) | (resReg & 7)); // test resReg, resReg
            uint64_t contAddr = g_exeBase + textRva + i + 17;
            *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
            memcpy(p, &contAddr, 8); p += 8;

            // normal path
            memcpy(p, code + i, 7); p += 7; // original imul
            *p++ = static_cast<uint8_t>(0x48 | (baseReg >= 8 ? 1 : 0));
            *p++ = static_cast<uint8_t>(0xB8 + (baseReg & 7));
            uint64_t pmAddr64 = static_cast<uint64_t>(pmVa);
            memcpy(p, &pmAddr64, 8); p += 8;
            memcpy(p, code + i + 14, 3); p += 3; // original add
            *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
            memcpy(p, &contAddr, 8); p += 8;

            FlushInstructionCache(GetCurrentProcess(), stub, static_cast<size_t>(p - stub));
            char slbl[64];
            snprintf(slbl, sizeof(slbl), "InlPM_redir_%06x", static_cast<unsigned>(textRva + i));
            WriteAbsJmp(static_cast<uint32_t>(textRva + i), stub, slbl);
            ++redirCount;
        }
        Log("[Slot10] Redirected %d inlined g_partyMembers(0x3d0) sites -> isolated g_logyMember!", redirCount);
    }

    AddVectoredExceptionHandler(1, CrashVehHandler);

    // 2. Clean C++ replacements for pure party static-data getters
    WriteAbsJmp(0x002d6300, reinterpret_cast<void*>(&Hook_GetLevelStat),        "GetLevelStat");
    WriteAbsJmp(0x002d6340, reinterpret_cast<void*>(&Hook_GetInitialPartyInfo), "GetInitialPartyInfo");
    WriteAbsJmp(0x002d63f0, reinterpret_cast<void*>(&Hook_GetShortJpName),      "GetShortJpName");
    WriteAbsJmp(0x002d6410, reinterpret_cast<void*>(&Hook_GetGender),           "GetGender");
    WriteAbsJmp(0x002d6430, reinterpret_cast<void*>(&Hook_GetLocalizedName),    "GetLocalizedName");
    WriteAbsJmp(0x002d64c0, reinterpret_cast<void*>(&Hook_GetGrowthRatesPtr),   "GetGrowthRatesPtr");
    WriteAbsJmp(0x002d64e0, reinterpret_cast<void*>(&Hook_GetSkillTablePtr),    "GetSkillTablePtr");
    WriteAbsJmp(0x002d6750, reinterpret_cast<void*>(&Hook_GetPartyTagName),     "GetPartyTagName");

    // 3. Skill-table helpers (remap partyId 9 -> 4 cleanly)
    InstallId9ToId4SkillWrapper(0x002d6260, "SkillHelper_2d6260");
    InstallId9ToId4SkillWrapper(0x002d62b0, "SkillHelper_2d62b0");
    InstallId9ToId4SkillWrapper(0x002d6500, "SkillHelper_2d6500");
    InstallId9ToId4SkillWrapper(0x002d6550, "SkillHelper_2d6550");
    InstallId9ToId4SkillWrapper(0x002d65a0, "SkillHelper_2d65a0");
    InstallId9ToId4SkillWrapper(0x002d6600, "SkillHelper_2d6600");
    InstallId9ToId4SkillWrapper(0x002d6660, "SkillHelper_2d6660");
    InstallId9ToId4SkillWrapper(0x002d6690, "SkillHelper_2d6690");
    InstallId9ToId4SkillWrapper(0x002d66f0, "SkillHelper_2d66f0");

    // 4. Detour InitPartyMemberData (0x002d6770): first 20 bytes have NO RIP-relative instructions:
    //    83 f9 08 (3) + 0f 87 bc 01 00 00 (6 -> WAIT: rel32 jump!)
    //    So steal 0x002d6779.. (after the ja!) OR simply make InitPartyMemberData jump to Hook_InitPartyMemberData
    //    and have g_origInitPartyMemberData point to a trampoline that checks `cmp ecx, 8; jbe +1; ret;` + target+9!
    {
        uint8_t* target = reinterpret_cast<uint8_t*>(g_exeBase + 0x002d6770);
        // target+0..+9: 83 f9 08 0f 87 bc 01 00 00
        // target+9..+20: 4c 8b dc (3) 56 (1) 48 81 ec d0 00 00 00 (7) -> ends at +20 (NO RIP-rel!)
        uint8_t* tramp = g_trampPool + g_trampUsed;
        g_trampUsed = (g_trampUsed + 64 + 15) & ~size_t(15);
        uint8_t* p = tramp;
        *p++ = 0x83; *p++ = 0xF9; *p++ = 0x08; // cmp ecx, 8
        *p++ = 0x76; *p++ = 0x01;              // jbe +1
        *p++ = 0xC3;                           // ret
        memcpy(p, target + 9, 11); p += 11;    // original prologue (mov r11,rsp; push rsi; sub rsp,0xd0)
        uint64_t cont = reinterpret_cast<uint64_t>(target + 20);
        *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
        memcpy(p, &cont, 8); p += 8;
        FlushInstructionCache(GetCurrentProcess(), tramp, static_cast<size_t>(p - tramp));
        g_origInitPartyMemberData = reinterpret_cast<PFN_InitPartyMemberData>(tramp);
        WriteAbsJmp(0x002d6770, reinterpret_cast<void*>(&Hook_InitPartyMemberData), "InitPartyMemberData");
    }

    // 5. Install ISOLATED Logy Battle & Skill Voice hooks (leaving Sophie's vanilla Slot 9 100% untouched!)
    g_origWeaponCtrlInit = reinterpret_cast<PFN_WeaponCtrlInit>(
        InstallDetour(0x00049de0, reinterpret_cast<void*>(&Hook_WeaponCtrlInit), 15, "WeaponCtrl::Init_Trace"));
    WriteAbsJmp(0x00049fb0, reinterpret_cast<void*>(&Hook_SetWeaponVisible),    "WeaponCtrl::SetVisible");
    WriteAbsJmp(0x00049fc0, reinterpret_cast<void*>(&Hook_SetWeaponVisibleBit), "WeaponCtrl::SetVisibleBit");
    InitIsolatedLogyVoiceTables();
    WriteAbsJmp(0x0040c620, reinterpret_cast<void*>(&Hook_GetBattleSkillVoice), "GetBattleSkillVoice_Trace");
    {
        // Detour PlayBattleSkillVoice (0x00410fd0): isolates Logy via IsLogyBattleActor()
        uint8_t* target = reinterpret_cast<uint8_t*>(g_exeBase + 0x00410fd0);
        uint8_t* tramp = g_trampPool + g_trampUsed;
        g_trampUsed = (g_trampUsed + 64 + 15) & ~size_t(15);
        memcpy(tramp, target, 16); // mov [rsp+10],rsi; mov [rsp+18],rdi; push r14; sub rsp,20
        uint64_t cont = reinterpret_cast<uint64_t>(target + 16);
        tramp[16] = 0xFF; tramp[17] = 0x25; memset(tramp + 18, 0, 4);
        memcpy(tramp + 22, &cont, 8);
        FlushInstructionCache(GetCurrentProcess(), tramp, 30);
        g_origPlayBattleSkillVoice = reinterpret_cast<PFN_PlayBattleSkillVoice>(tramp);
        WriteAbsJmp(0x00410fd0, reinterpret_cast<void*>(&Hook_PlayBattleSkillVoice), "PlayBattleSkillVoice_Isolated");
    }
    {
        // Intercept PlayBattleVoice (0x0041e912):
        //   At 0x0041e912: r8d = original partyId (0=Sophie, 9=Logy), ebx = tableType (0/1), r14d = eventIdx.
        //   First 16 bytes at 0x0041e912..0x0041e922:
        //     48 89 7c 24 30       mov [rsp+0x30], rdi
        //     41 8b f8             mov edi, r8d
        //     45 85 c0             test r8d, r8d
        //     75 11                jne 0x0041e930
        //     33 c9                xor ecx, ecx
        //     e8 9a ec c3 ff       call 0x0005d5c0 (ends at 0x0041e926!)
        //   If r8d == 9: call LookupLogyBattleVoicePair(ebx, r14d) -> rbx, set r8 = g_exeBase, jmp 0x0041e96e!
        //   Else: run original 0x0041e912 logic untouched (Sophie r8d==0 keeps her untouched Slot 9!).
        uint8_t* stub = g_trampPool + g_trampUsed;
        g_trampUsed = (g_trampUsed + 128 + 15) & ~size_t(15);
        uint8_t* p = stub;
        // mov [rsp+0x30], rdi (5 bytes)
        *p++ = 0x48; *p++ = 0x89; *p++ = 0x7C; *p++ = 0x24; *p++ = 0x30;
        // cmp r8d, 9 (4 bytes); jne normal
        *p++ = 0x41; *p++ = 0x83; *p++ = 0xF8; *p++ = 0x09;
        *p++ = 0x75; uint8_t* jneOff = p++; // patch rel8 below
        // Logy path: call LookupLogyBattleVoicePair(ecx=ebx, edx=r14d)
        *p++ = 0x8B; *p++ = 0xCB;                   // mov ecx, ebx
        *p++ = 0x44; *p++ = 0x89; *p++ = 0xF2;      // mov edx, r14d
        *p++ = 0x48; *p++ = 0xB8;                   // movabs rax, &LookupLogyBattleVoicePair
        uint64_t fnAddr = reinterpret_cast<uint64_t>(&LookupLogyBattleVoicePair);
        memcpy(p, &fnAddr, 8); p += 8;
        *p++ = 0xFF; *p++ = 0xD0;                   // call rax (rsp is 16B-aligned + 0x20 shadow space already in caller!)
        *p++ = 0x48; *p++ = 0x89; *p++ = 0xC3;      // mov rbx, rax
        *p++ = 0x49; *p++ = 0xB8;                   // movabs r8, g_exeBase
        uint64_t baseAddr = static_cast<uint64_t>(g_exeBase);
        memcpy(p, &baseAddr, 8); p += 8;
        uint64_t contLogy = g_exeBase + 0x0041e96e;
        *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
        memcpy(p, &contLogy, 8); p += 8;

        // Normal path (non-Logy: Sophie 0..Harol 8):
        *jneOff = static_cast<uint8_t>(p - (jneOff + 1));
        *p++ = 0x41; *p++ = 0x8B; *p++ = 0xF8;      // mov edi, r8d
        *p++ = 0x45; *p++ = 0x85; *p++ = 0xC0;      // test r8d, r8d
        *p++ = 0x75; uint8_t* jneNot0 = p++;
        *p++ = 0x33; *p++ = 0xC9;                   // xor ecx, ecx
        *p++ = 0x48; *p++ = 0xB8;                   // movabs rax, g_exeBase + 0x0005d5c0
        uint64_t fnCos = g_exeBase + 0x0005d5c0;
        memcpy(p, &fnCos, 8); p += 8;
        *p++ = 0xFF; *p++ = 0xD0;                   // call rax
        uint64_t cont0 = g_exeBase + 0x0041e926;
        *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
        memcpy(p, &cont0, 8); p += 8;

        *jneNot0 = static_cast<uint8_t>(p - (jneNot0 + 1));
        uint64_t contNon0 = g_exeBase + 0x0041e930;
        *p++ = 0xFF; *p++ = 0x25; memset(p, 0, 4); p += 4;
        memcpy(p, &contNon0, 8); p += 8;

        FlushInstructionCache(GetCurrentProcess(), stub, static_cast<size_t>(p - stub));
        WriteAbsJmp(0x0041e912, stub, "PlayBattleVoice_Isolated");
    }

    // 6. Hook SaveLoadStateUserSave & SaveLoadStateUserLoad vtables for Sidecar Save/Load persistence
    PatchVtableSlot(0x008d3ef0, 0, reinterpret_cast<void*>(&Hook_UserSaveDtor),   reinterpret_cast<void**>(&g_origUserSaveDtor),   "UserSave::Dtor");
    PatchVtableSlot(0x008d3ef0, 1, reinterpret_cast<void*>(&Hook_UserSaveUpdate), reinterpret_cast<void**>(&g_origUserSaveUpdate), "UserSave::Update");
    PatchVtableSlot(0x008d3e28, 0, reinterpret_cast<void*>(&Hook_UserLoadDtor),   reinterpret_cast<void**>(&g_origUserLoadDtor),   "UserLoad::Dtor");
    PatchVtableSlot(0x008d3e28, 1, reinterpret_cast<void*>(&Hook_UserLoadUpdate), reinterpret_cast<void**>(&g_origUserLoadUpdate), "UserLoad::Update");

    // 7. Hook party-wide member collectors (Weapon Strengthening, Auto-Replenish, Blacksmith checks)
    //    and GetEquippedWeaponModelNo (map Logy's 5 Alchemic Swords 621..625 -> Sword1..Sword5)
    g_origGetJoinedMembers = reinterpret_cast<PFN_PartyVecFn>(
        InstallDetour(0x003ceb20, reinterpret_cast<void*>(&Hook_GetJoinedMembers), 18, "Party::GetJoinedMembers"));
    g_origGetAllMembers = reinterpret_cast<PFN_PartyVecFn>(
        InstallDetour(0x003cec10, reinterpret_cast<void*>(&Hook_GetAllMembers), 18, "Party::GetAllMembers"));
    g_origGetAllMembers3c0 = reinterpret_cast<PFN_PartyVecFn>(
        InstallDetour(0x003cee10, reinterpret_cast<void*>(&Hook_GetAllMembers3c0), 18, "Party::GetAllMembers3c0"));
    g_origGetEquippedWeaponModelNo = reinterpret_cast<PFN_GetEquippedWeaponModelNo>(
        InstallDetour(0x003ce130, reinterpret_cast<void*>(&Hook_GetEquippedWeaponModelNo), 16, "Party::GetEquippedWeaponModelNo"));

    // 8. Field Map LP HUD (FMSquadStatus): allow partyId == 9 so chibi Logy + LP appear on screen!
    {
        const uint8_t e1[] = { 0x83, 0xF8, 0x08 }, r1[] = { 0x83, 0xF8, 0x09 };
        PatchBytesVerified(0x0008f002, e1, r1, sizeof(e1), "FMSquadStatus::Refresh(cmp eax,8->9)");
        const uint8_t e2[] = { 0x83, 0x79, 0x20, 0x08 }, r2[] = { 0x83, 0x79, 0x20, 0x09 };
        PatchBytesVerified(0x0008f07a, e2, r2, sizeof(e2), "FMSquadStatusRow::Update(cmp [rcx+20],8->9)");
    }

    // 9. Logy's own Alchemic Sword skill names (isolated from Julio via g_lastSkillQueryPartyId)
    g_origGetSkillName = reinterpret_cast<PFN_GetSkillName>(
        InstallDetour(0x003297c0, reinterpret_cast<void*>(&Hook_GetSkillName), 15, "Skill::GetSkillName"));

    // 10. Fallen Ruins (AREA_13_01..05) FieldMap registration + world-map entry
    InstallFallenRuinsStage();
    if (g_duskStage) {
        // The additive tables replace the reserve-slot registration and move routing.
        if (g_flameuBattleProbe) InstallFlameuBattleProbe();
    } else if (RegisterFlameuTestEncounter()) {
        InstallFlameuMoveBank();
        InstallFlameuBattleProbe();
    }

    InstallMixResultTrace();
    InstallBattleExpTrace();
    InstallNativeClothPoseTrace();
    CreateThread(nullptr, 0, Slot10MonitorThread, nullptr, 0, nullptr);
    Log("[Slot10] All 10th Party Member patches installed! Press F9 (or AutoRecruit=%d) in-game.",
        g_autoRecruit ? 1 : 0);
}

static void RunDuskActivation() {
    const std::wstring root = g_exeDir + L"Mods\\PlayableLogy\\DuskStage\\";
    std::vector<uint8_t> plan, monsters, skills;
    if (!ReadDiskFile(root + L"BattleTablePlan.bin", plan) || !ReadDiskFile(root + L"BattleMonsterImage.bin", monsters)
            || !ReadDiskFile(root + L"BattleSkillImage.bin", skills)) {
        Log("[DuskStage] Missing BattleTablePlan.bin, BattleMonsterImage.bin, or BattleSkillImage.bin");
        return;
    }
    auto* image = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    BattleTableActivation::Notes notes;
    const char* error = BattleTableActivation::Run(plan, image, nt->OptionalHeader.SizeOfImage, monsters, skills,
                                                   g_duskActivate, notes);
    for (const auto& line : notes.lines) Log("[DuskStage] %s", line.c_str());
    if (error) {
        Log("[DuskStage] Activation stopped: %s (game memory unchanged)", error);
        return;
    }
    Log("[DuskStage] %s", g_duskActivate ? "Additive battle tables are active"
                                         : "Verification only; set DuskActivate = 1 to activate");
}

extern "C" __declspec(dllexport) void WINAPI ModOnGameReady() {
    if (g_duskStage) {
        RunDuskActivation();
    }
    if (g_battleTablePreflight) {
        RunBattleTablePreflight();
    }
    if (g_battleTableScan) {
        RunBattleTableScan();
    }
    if (g_dumpDecryptedText) {
        DumpDecryptedText();
    }
    if (g_diagScan) {
        RunDiagScan();
    }
    if (g_enabled && g_slot10Mode) {
        InstallSlot10Patches();
    }
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (g_log) {
            fclose(g_log);
            g_log = nullptr;
        }
    }
    return TRUE;
}
