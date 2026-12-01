// Atelier Sophie DX - Lightweight dinput8.dll Mod Loader (Windows & Linux/Proton)
// - Forwards all DirectInput8 exports to system dinput8.dll
// - Installs a loader-lock-safe IAT bootstrap on CreateFileW/CreateFileA so
//   Mods\*.dll and Mods\*.asi load cleanly BEFORE the game opens its first PAK file.

#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include <string>

typedef HRESULT(WINAPI* PFN_DirectInput8Create)(
    HINSTANCE hinst,
    DWORD dwVersion,
    REFIID riidltf,
    LPVOID* ppvOut,
    LPUNKNOWN punkOuter);

typedef HRESULT(WINAPI* PFN_DllCanUnloadNow)();
typedef HRESULT(WINAPI* PFN_DllGetClassObject)(REFCLSID, REFIID, LPVOID*);
typedef HRESULT(WINAPI* PFN_DllRegisterServer)();
typedef HRESULT(WINAPI* PFN_DllUnregisterServer)();

static HMODULE g_realDInput8 = nullptr;
static PFN_DirectInput8Create g_realDirectInput8Create = nullptr;
static INIT_ONCE g_modsInitOnce = INIT_ONCE_STATIC_INIT;
static INIT_ONCE g_gameReadyOnce = INIT_ONCE_STATIC_INIT;
static FILE* g_logFile = nullptr;
static HMODULE g_loadedMods[64] = {};
static int g_loadedModCount = 0;

using PFN_CreateFileW = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using PFN_CreateFileA = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static PFN_CreateFileW g_origCreateFileW = nullptr;
static PFN_CreateFileA g_origCreateFileA = nullptr;
static void** g_iatSlotCreateFileW = nullptr;
static void** g_iatSlotCreateFileA = nullptr;

static std::wstring GetExeDir() {
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    wchar_t* slash = wcsrchr(buf, L'\\');
    if (slash) *(slash + 1) = L'\0';
    return std::wstring(buf);
}

static void LogMsg(const char* fmt, ...) {
    if (!g_logFile) {
        std::wstring logPath = GetExeDir() + L"Mods\\ModLoader.log";
        g_logFile = _wfopen(logPath.c_str(), L"w");
    }
    if (!g_logFile) return;
    va_list args;
    va_start(args, fmt);
    vfprintf(g_logFile, fmt, args);
    fprintf(g_logFile, "\n");
    fflush(g_logFile);
    va_end(args);
}

static bool EnsureRealDInput8() {
    if (g_realDInput8) return g_realDirectInput8Create != nullptr;
    wchar_t sysDir[MAX_PATH] = {};
    GetSystemDirectoryW(sysDir, MAX_PATH);
    std::wstring dllPath = std::wstring(sysDir) + L"\\dinput8.dll";
    g_realDInput8 = LoadLibraryW(dllPath.c_str());
    if (!g_realDInput8) {
        LogMsg("[ModLoader] Failed to load system dinput8.dll (err=%lu)", GetLastError());
        return false;
    }
    g_realDirectInput8Create = reinterpret_cast<PFN_DirectInput8Create>(
        GetProcAddress(g_realDInput8, "DirectInput8Create"));
    return g_realDirectInput8Create != nullptr;
}

static void** FindIatSlot(HMODULE hMod, const char* dllName, const char* funcName) {
    if (!hMod) return nullptr;
    auto base = reinterpret_cast<BYTE*>(hMod);
    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;

    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return nullptr;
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
                return reinterpret_cast<void**>(&iatThunk->u1.Function);
            }
        }
    }
    return nullptr;
}

static void WriteSlot(void** slot, void* val) {
    if (!slot) return;
    DWORD oldProt = 0;
    if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        *slot = val;
        VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
    }
}

static void LoadModsFromPattern(const std::wstring& modsDir, const wchar_t* pattern) {
    WIN32_FIND_DATAW fd = {};
    std::wstring search = modsDir + pattern;
    HANDLE hFind = FindFirstFileW(search.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring fullPath = modsDir + fd.cFileName;
        HMODULE hMod = LoadLibraryW(fullPath.c_str());
        if (hMod) {
            if (g_loadedModCount < 64) g_loadedMods[g_loadedModCount++] = hMod;
            LogMsg("[ModLoader] Loaded mod: %ls (base=%p)", fd.cFileName, (void*)hMod);
            using PFN_ModPostLoad = void(WINAPI*)();
            if (auto post = reinterpret_cast<PFN_ModPostLoad>(GetProcAddress(hMod, "ModPostLoad"))) {
                post();
                LogMsg("[ModLoader]   ModPostLoad() complete for %ls", fd.cFileName);
            }
        } else {
            LogMsg("[ModLoader] Failed to load mod: %ls (err=%lu)", fd.cFileName, GetLastError());
        }
    } while (FindNextFileW(hFind, &fd));
    FindClose(hFind);
}

static BOOL CALLBACK InitModsCallback(PINIT_ONCE, PVOID, PVOID*) {
    // Restore bootstrap IAT slots FIRST so loaded mods see the real KERNEL32 pointers!
    if (g_iatSlotCreateFileW && g_origCreateFileW) WriteSlot(g_iatSlotCreateFileW, reinterpret_cast<void*>(g_origCreateFileW));
    if (g_iatSlotCreateFileA && g_origCreateFileA) WriteSlot(g_iatSlotCreateFileA, reinterpret_cast<void*>(g_origCreateFileA));

    std::wstring modsDir = GetExeDir() + L"Mods\\";
    LogMsg("[ModLoader] Scanning %ls", modsDir.c_str());
    LoadModsFromPattern(modsDir, L"*.dll");
    LoadModsFromPattern(modsDir, L"*.asi");
    return TRUE;
}

static HANDLE WINAPI Bootstrap_CreateFileW(
    LPCWSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes, HANDLE hTemplateFile)
{
    InitOnceExecuteOnce(&g_modsInitOnce, InitModsCallback, nullptr, nullptr);
    // Call through the current IAT slot (which a loaded mod may have hooked!)
    PFN_CreateFileW target = g_iatSlotCreateFileW
        ? reinterpret_cast<PFN_CreateFileW>(*g_iatSlotCreateFileW)
        : g_origCreateFileW;
    return target(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                  dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

static HANDLE WINAPI Bootstrap_CreateFileA(
    LPCSTR lpFileName, DWORD dwDesiredAccess, DWORD dwShareMode,
    LPSECURITY_ATTRIBUTES lpSecurityAttributes, DWORD dwCreationDisposition,
    DWORD dwFlagsAndAttributes, HANDLE hTemplateFile)
{
    InitOnceExecuteOnce(&g_modsInitOnce, InitModsCallback, nullptr, nullptr);
    PFN_CreateFileA target = g_iatSlotCreateFileA
        ? reinterpret_cast<PFN_CreateFileA>(*g_iatSlotCreateFileA)
        : g_origCreateFileA;
    return target(lpFileName, dwDesiredAccess, dwShareMode, lpSecurityAttributes,
                  dwCreationDisposition, dwFlagsAndAttributes, hTemplateFile);
}

static BOOL CALLBACK GameReadyCallback(PINIT_ONCE, PVOID, PVOID*) {
    using PFN_ModOnGameReady = void(WINAPI*)();
    for (int i = 0; i < g_loadedModCount; ++i) {
        if (auto fn = reinterpret_cast<PFN_ModOnGameReady>(GetProcAddress(g_loadedMods[i], "ModOnGameReady"))) {
            LogMsg("[ModLoader] Calling ModOnGameReady() for mod #%d", i);
            fn();
        }
    }
    return TRUE;
}

extern "C" {

HRESULT WINAPI DirectInput8Create(
    HINSTANCE hinst, DWORD dwVersion, REFIID riidltf, LPVOID* ppvOut, LPUNKNOWN punkOuter)
{
    InitOnceExecuteOnce(&g_modsInitOnce, InitModsCallback, nullptr, nullptr);
    InitOnceExecuteOnce(&g_gameReadyOnce, GameReadyCallback, nullptr, nullptr);
    if (!EnsureRealDInput8()) return E_FAIL;
    return g_realDirectInput8Create(hinst, dwVersion, riidltf, ppvOut, punkOuter);
}

HRESULT WINAPI DllCanUnloadNow() {
    if (!EnsureRealDInput8()) return S_FALSE;
    auto fn = reinterpret_cast<PFN_DllCanUnloadNow>(GetProcAddress(g_realDInput8, "DllCanUnloadNow"));
    return fn ? fn() : S_FALSE;
}

HRESULT WINAPI DllGetClassObject(REFCLSID rclsid, REFIID riid, LPVOID* ppv) {
    if (!EnsureRealDInput8()) return CLASS_E_CLASSNOTAVAILABLE;
    auto fn = reinterpret_cast<PFN_DllGetClassObject>(GetProcAddress(g_realDInput8, "DllGetClassObject"));
    return fn ? fn(rclsid, riid, ppv) : CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI DllRegisterServer() {
    if (!EnsureRealDInput8()) return E_FAIL;
    auto fn = reinterpret_cast<PFN_DllRegisterServer>(GetProcAddress(g_realDInput8, "DllRegisterServer"));
    return fn ? fn() : E_FAIL;
}

HRESULT WINAPI DllUnregisterServer() {
    if (!EnsureRealDInput8()) return E_FAIL;
    auto fn = reinterpret_cast<PFN_DllUnregisterServer>(GetProcAddress(g_realDInput8, "DllUnregisterServer"));
    return fn ? fn() : E_FAIL;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        // Install loader-lock-safe IAT bootstrap on the main executable so mods load
        // on the very first CreateFile call (before PAK archives are opened).
        HMODULE exe = GetModuleHandleW(nullptr);
        g_iatSlotCreateFileW = FindIatSlot(exe, "KERNEL32.dll", "CreateFileW");
        g_iatSlotCreateFileA = FindIatSlot(exe, "KERNEL32.dll", "CreateFileA");
        if (g_iatSlotCreateFileW) {
            g_origCreateFileW = reinterpret_cast<PFN_CreateFileW>(*g_iatSlotCreateFileW);
            WriteSlot(g_iatSlotCreateFileW, reinterpret_cast<void*>(&Bootstrap_CreateFileW));
        }
        if (g_iatSlotCreateFileA) {
            g_origCreateFileA = reinterpret_cast<PFN_CreateFileA>(*g_iatSlotCreateFileA);
            WriteSlot(g_iatSlotCreateFileA, reinterpret_cast<void*>(&Bootstrap_CreateFileA));
        }
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (g_logFile) {
            fclose(g_logFile);
            g_logFile = nullptr;
        }
    }
    return TRUE;
}
