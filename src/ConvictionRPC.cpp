// ConvictionRPC — Discord Rich Presence for Splinter Cell: Conviction (PC, Conviction_game.exe 1.04).
// Loaded as an .asi plugin by Ultimate ASI Loader (scripts\ConvictionRPC.asi).
//
// Data sources:
//   Map        : IAT hook on CreateFileA/W — the game opens UMDS\<map>.umd when a level loads.
//   Game mode  : SinglePlayer maps (01_..11_) are Story. Otherwise the session-settings
//                object at [0x0142DFB8], property #3 (EGameMode) — the same value the game
//                puts into its "open <map>?#id?GameMode=<mode>" travel URL (sub_7C5C22).
//   Difficulty : [GameInfo + 0x68C], GameInfo = sub_592735(). This is what the pause menu's
//                difficulty label and the SP difficulty page read (sub_D83xxx / sub_DAF44F).
// Game functions are only called on the game's window thread (via a subclassed WndProc),
// guarded by SEH, after verifying their code bytes match the expected build.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "scc.h"  // scc::GameBuild only

#include "scc.h"
#include "text.h"

// ---------------------------------------------------------------------------------------------
// Config / logging
// ---------------------------------------------------------------------------------------------
static char g_dir[MAX_PATH];        // folder containing the .asi
static char g_iniPath[MAX_PATH];
static char g_logPath[MAX_PATH];
static bool g_debug = false;
// Your own Discord application, named "Splinter Cell: Conviction" (Discord shows "Playing <app name>").
static char g_clientId[64] = "1570262964869664853";
static const char* const kDiffDefault[3] = {"Rookie", "Normal", "Realistic"};
static char g_diffName[3][32] = {"Rookie", "Normal", "Realistic"};

// Image asset keys: the art is uploaded to the Discord application (Rich Presence > Art Assets),
// each file named after its key (the art is kept outside the repo). Every entry can be overridden
// in [Images] of the ini with another asset key or an https URL.
struct ImageEntry { const char* key; const char* def; char url[512]; };
static ImageEntry g_images[] = {
    {"menu", "conviction", ""},
    {"archer", "archer", ""},
    {"kestrel", "kestrel", ""},
    {"difficulty0", "rookie", ""},
    {"difficulty1", "normal", ""},
    {"difficulty2", "realistic", ""},
    {"map_01_market", "map_01_market", ""},
    {"map_02_museum", "map_02_museum", ""},
    {"map_03_airfield", "map_03_airfield", ""},
    {"map_04_fbcoste", "map_04_fbcoste", ""},
    {"map_05_washington", "map_05_washington", ""},
    {"map_06_whitebox", "map_06_whitebox", ""},
    {"map_07_lincoln", "map_07_lincoln", ""},
    {"map_08_thirdechelon", "map_08_thirdechelon", ""},
    {"map_09_reservoir", "map_09_reservoir", ""},
    {"map_10_downtown", "map_10_downtown", ""},
    {"map_11_whitehouse", "map_11_whitehouse", ""},
    {"map_c01_banya", "map_c01_banya", ""},
    {"map_c02_embassy", "map_c02_embassy", ""},
    {"map_c03_yastreb", "map_c03_yastreb", ""},
    {"map_c04_mozdok", "map_c04_mozdok", ""},
    {"map_c05_antonov", "map_c05_antonov", ""},
};

static const char* Img(const char* key) {
    if (!key) return "";
    for (auto& e : g_images) if (_stricmp(e.key, key) == 0) return e.url;
    return "";
}
static bool g_showElapsed = true;
static bool g_showDifficultyInVersus = false;
static int g_fakeMode = -1, g_fakeDifficulty = -1, g_fakeCharacter = -1;
static volatile bool g_enabled = true;  // [Discord] Enabled; off = no connection, presence cleared
static CRITICAL_SECTION g_logLock;
// Held while the settings are (re)written and while the worker builds a presence from them, so an
// INI reload on the game thread never hands the worker a half-copied string.
static CRITICAL_SECTION g_cfgLock;

static void Log(const char* fmt, ...) {
    if (!g_debug) return;
    EnterCriticalSection(&g_logLock);
    FILE* f = nullptr;
    if (fopen_s(&f, g_logPath, "a") == 0 && f) {
        SYSTEMTIME st; GetLocalTime(&st);
        fprintf(f, "[%02d:%02d:%02d.%03d] ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
        va_list ap; va_start(ap, fmt); vfprintf(f, fmt, ap); va_end(ap);
        fputc('\n', f);
        fclose(f);
    }
    LeaveCriticalSection(&g_logLock);
}

// startup = false (ConvictionReload) leaves ClientId alone: it is only used when connecting.
static void LoadConfig(bool startup) {
    EnterCriticalSection(&g_cfgLock);
    g_enabled = GetPrivateProfileIntA("Discord", "Enabled", 1, g_iniPath) != 0;
    g_debug = GetPrivateProfileIntA("Debug", "Log", 0, g_iniPath) != 0;
    g_fakeMode = (int)GetPrivateProfileIntA("Debug", "FakeMode", -1, g_iniPath);
    g_fakeDifficulty = (int)GetPrivateProfileIntA("Debug", "FakeDifficulty", -1, g_iniPath);
    g_fakeCharacter = (int)GetPrivateProfileIntA("Debug", "FakeCharacter", -1, g_iniPath);
    if (g_fakeMode > 5) g_fakeMode = -1;
    if (g_fakeDifficulty > 2) g_fakeDifficulty = -1;
    if (g_fakeCharacter > 1) g_fakeCharacter = -1;
    if (startup) GetPrivateProfileStringA("Discord", "ClientId", g_clientId, g_clientId, sizeof(g_clientId), g_iniPath);
    for (auto& e : g_images)
        GetPrivateProfileStringA("Images", e.key, e.def, e.url, sizeof(e.url), g_iniPath);
    g_showElapsed = GetPrivateProfileIntA("Display", "ShowElapsedTime", 1, g_iniPath) != 0;
    g_showDifficultyInVersus = GetPrivateProfileIntA("Display", "ShowDifficultyInFaceOff", 0, g_iniPath) != 0;
    for (int i = 0; i < 3; i++) {
        char key[16]; sprintf_s(key, "Difficulty%d", i);
        GetPrivateProfileStringA("Display", key, kDiffDefault[i], g_diffName[i], sizeof(g_diffName[i]), g_iniPath);
        if (!g_diffName[i][0]) strcpy_s(g_diffName[i], kDiffDefault[i]);  // empty = the game's name
    }
    LeaveCriticalSection(&g_cfgLock);
}

// ---------------------------------------------------------------------------------------------
// Shared state
// ---------------------------------------------------------------------------------------------
struct GameState {
    char map[64] = "";          // UMD base name, e.g. "03_Airfield"; "menu" for main menu; "" = booting
    __int64 mapSince = 0;       // unix seconds when map changed
    int mode = -1;              // EGameMode from session settings, -1 = unknown
    int difficulty = -1;        // 0..2, -1 = unknown
    int character = -1;         // 0 = Archer (Third Echelon), 1 = Kestrel (Voron), -1 = unknown
    bool engineOk = false;      // last poll managed to read GameInfo
};
static CRITICAL_SECTION g_stateLock;
static GameState g_state;
static HANDLE g_wakeEvent;      // signalled whenever something changed

static __int64 UnixNow() {
    FILETIME ft; GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER u; u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime;
    return (__int64)((u.QuadPart - 116444736000000000ULL) / 10000000ULL);
}

// ---------------------------------------------------------------------------------------------
// Map detection via CreateFile IAT hooks
// ---------------------------------------------------------------------------------------------
using CreateFileA_t = HANDLE(WINAPI*)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
using CreateFileW_t = HANDLE(WINAPI*)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static CreateFileA_t g_origCreateFileA = nullptr;
static CreateFileW_t g_origCreateFileW = nullptr;

static bool StartsWithI(const char* s, const char* prefix) { return _strnicmp(s, prefix, strlen(prefix)) == 0; }

// Called with any path the game opens. Picks out level packages.
static void OnFileOpened(const char* path) {
    const char* slash = strrchr(path, '\\');
    const char* slash2 = strrchr(path, '/');
    if (slash2 > slash) slash = slash2;
    const char* name = slash ? slash + 1 : path;
    size_t len = strlen(name);
    if (len < 5 || _stricmp(name + len - 4, ".umd") != 0) return;
    // Only level packages live under UMDS\ (loc-*.umd and dynamicxbox.umd are in system\).
    if (!slash) return;
    {
        char dir[MAX_PATH]; size_t dl = (size_t)(slash - path);
        if (dl >= sizeof(dir)) return;
        memcpy(dir, path, dl); dir[dl] = 0;
        const char* d = strrchr(dir, '\\'); const char* d2 = strrchr(dir, '/');
        if (d2 > d) d = d2;
        if (_stricmp(d ? d + 1 : dir, "UMDS") != 0) return;
    }
    char base[64];
    size_t bl = len - 4; if (bl >= sizeof(base)) return;
    memcpy(base, name, bl); base[bl] = 0;
    const char* b = base;
    if (StartsWithI(b, "Sparse.")) b += 7;
    if (_stricmp(b, "Sparse") == 0 || _stricmp(b, "Conviction") == 0 || StartsWithI(b, "PEC-") ||
        StartsWithI(b, "loc-") || _stricmp(b, "dynamicxbox") == 0)
        return;

    bool changed = false;
    EnterCriticalSection(&g_stateLock);
    if (_stricmp(g_state.map, b) != 0) {
        strcpy_s(g_state.map, b);
        g_state.mapSince = UnixNow();
        g_state.difficulty = -1;   // re-read for the new level
        g_state.mode = -1;
        g_state.character = -1;
        changed = true;
    }
    LeaveCriticalSection(&g_stateLock);
    if (changed) {
        Log("Level package opened: %s  (%s)", b, path);
        SetEvent(g_wakeEvent);
    }
}

static HANDLE WINAPI Hook_CreateFileA(LPCSTR fn, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = g_origCreateFileA(fn, acc, share, sa, disp, flags, tmpl);
    if (h != INVALID_HANDLE_VALUE && fn) { __try { OnFileOpened(fn); } __except (EXCEPTION_EXECUTE_HANDLER) {} }
    return h;
}

static HANDLE WINAPI Hook_CreateFileW(LPCWSTR fn, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD flags, HANDLE tmpl) {
    HANDLE h = g_origCreateFileW(fn, acc, share, sa, disp, flags, tmpl);
    if (h != INVALID_HANDLE_VALUE && fn) {
        __try {
            char a[MAX_PATH * 2];
            if (WideCharToMultiByte(CP_ACP, 0, fn, -1, a, sizeof(a), nullptr, nullptr) > 0) OnFileOpened(a);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
    }
    return h;
}

// Patch one module's import table entries for kernel32!CreateFileA/W.
static int PatchIAT(HMODULE mod) {
    auto base = (BYTE*)mod;
    auto dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
    auto nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    auto& dirEnt = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dirEnt.VirtualAddress) return 0;
    int patched = 0;
    for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dirEnt.VirtualAddress); imp->Name; ++imp) {
        const char* dll = (const char*)(base + imp->Name);
        if (_stricmp(dll, "kernel32.dll") != 0 && _stricmp(dll, "kernelbase.dll") != 0) continue;
        if (!imp->OriginalFirstThunk) continue;
        auto names = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
        auto funcs = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; ++names, ++funcs) {
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData);
            void* repl = nullptr;
            if (strcmp((char*)ibn->Name, "CreateFileA") == 0) {
                if (!g_origCreateFileA && (void*)funcs->u1.Function != (void*)&Hook_CreateFileA)
                    g_origCreateFileA = (CreateFileA_t)funcs->u1.Function;
                repl = (void*)&Hook_CreateFileA;
            } else if (strcmp((char*)ibn->Name, "CreateFileW") == 0) {
                if (!g_origCreateFileW && (void*)funcs->u1.Function != (void*)&Hook_CreateFileW)
                    g_origCreateFileW = (CreateFileW_t)funcs->u1.Function;
                repl = (void*)&Hook_CreateFileW;
            }
            if (!repl || (void*)funcs->u1.Function == repl) continue;
            DWORD old;
            if (VirtualProtect(&funcs->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) {
                funcs->u1.Function = (ULONG_PTR)repl;
                VirtualProtect(&funcs->u1.Function, sizeof(void*), old, &old);
                patched++;
            }
        }
    }
    return patched;
}

static void InstallFileHooks() {
    // Chain to whatever the exe's import table already holds (another plugin's hook, if it
    // loaded earlier), not straight to kernel32, so earlier hooks keep working.
    // The exe owns the UMD reader; the Lead engine DLLs are patched too in case they open packages.
    const char* mods[] = {nullptr, "Lead3DEngine.dll", "Lead3DOffline.dll", "LeadD3DRender.dll", "LeadD3DRenderR.dll"};
    for (const char* m : mods) {
        HMODULE h = m ? GetModuleHandleA(m) : GetModuleHandleA(nullptr);
        if (h) Log("IAT hook %s: %d entries", m ? m : "Conviction_game.exe", PatchIAT(h));
    }
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (!g_origCreateFileA) g_origCreateFileA = (CreateFileA_t)GetProcAddress(k32, "CreateFileA");
    if (!g_origCreateFileW) g_origCreateFileW = (CreateFileW_t)GetProcAddress(k32, "CreateFileW");
}

// ---------------------------------------------------------------------------------------------
// Game memory access (main thread only)
// ---------------------------------------------------------------------------------------------
// Addresses for Conviction_game.exe 1.04 (image base 0x400000, no ASLR): retail here, the Ubisoft
// Connect 2015 rebuild's in VerifySignatures. Any other build: no game-memory reads (map only).
static DWORD VA_GetGameInfo     = 0x00592735;  // GameInfo* __cdecl ()
static DWORD VA_SessionGetInt   = 0x00845154;  // int __thiscall Session::GetInt(int idx)
static DWORD VA_SessionGlobal   = 0x0142DFB8;  // Session* g_pSession
static DWORD VA_GetPlayerInfo   = 0x00D79BD1;  // PlayerInfo* __thiscall(?, int primary) — ecx unused
static DWORD VA_TravelUrlLoad   = 0x007C5C25;  // mov ecx,[g_pSession] in the travel-URL builder
static DWORD VA_CharByteRead    = 0x004F14EA;  // mov al,[ecx+101h]
static const char* SIG_TravelUrlLoad = "8B 0D B8 DF 42 01";
static const DWORD OFF_Difficulty     = 0x68C;
static const DWORD OFF_Character      = 0x101;       // byte: 0 = US (Archer), 1 = RU (Kestrel)
static const DWORD OFF_CharClassName  = 0x30;        // FString[2] {data,num,max,..} stride 0x14, indexed by character
static const int   SESSION_GAMEMODE   = 3;

static bool g_sigGameInfo = false, g_sigSession = false, g_sigPlayer = false;

static bool CheckBytes(DWORD va, const char* hex) {
    hex = scc::SteamPattern(va, hex);
    auto p = (const BYTE*)va;
    __try {
        for (const char* h = hex; *h; ) {
            while (*h == ' ') h++;
            if (!*h) break;
            if (h[0] == '?') { p++; h += (h[1] == '?') ? 2 : 1; continue; }
            unsigned v; if (sscanf_s(h, "%2x", &v) != 1) return false;
            if (*p++ != (BYTE)v) return false;
            h += 2;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void VerifySignatures() {
    if (GetModuleHandleA(nullptr) != (HMODULE)0x400000) { Log("Unexpected image base; game-memory reads disabled"); return; }
    const int build = scc::GameBuild();
    Log("Game build: %s", scc::BuildName(build));
    if (build == scc::BUILD_UNKNOWN) { Log("Unknown game build; game-memory reads disabled"); return; }
    if (scc::UbiLayout(build)) {
        VA_GetGameInfo = scc::VA(0, 0x00592CA9);
        VA_SessionGetInt = scc::VA(0, 0x00845338);
        VA_SessionGlobal = scc::VA(0, 0x0142F078);
        VA_GetPlayerInfo = scc::VA(0, 0x00D79886);
        VA_TravelUrlLoad = scc::VA(0, 0x007C6100);
        VA_CharByteRead = scc::VA(0, 0x004F18DF);
        SIG_TravelUrlLoad = "8B 0D 78 F0 42 01";
    }
    // sub_592735: call GetEngine; test eax,eax; je; mov edx,[eax]; mov ecx,eax; call [edx+104h]
    g_sigGameInfo = CheckBytes(VA_GetGameInfo, "E8 ?? ?? ?? ?? 85 C0 74 0C 8B 10 8B C8 FF 92 04 01 00 00");
    // sub_845154: mov eax,[ecx+28h]; test eax,eax; je; mov eax,[eax+5Ch]; mov ecx,[esp+4]
    g_sigSession = CheckBytes(VA_SessionGetInt, "8B 41 28 85 C0 74 18 8B 40 5C 8B 4C 24 04") &&
                   CheckBytes(VA_TravelUrlLoad, SIG_TravelUrlLoad);   // mov ecx,[g_pSession] in the travel-URL builder
    // sub_D79BD1: push esi; push edi; call GetEngine; mov esi,eax; mov eax,[esi]; mov ecx,esi; call [eax+1F0h]
    // sub_4F14EA: mov al,[ecx+101h] — confirms the character byte offset
    g_sigPlayer = CheckBytes(VA_GetPlayerInfo, "56 57 E8 ?? ?? ?? ?? 8B F0 8B 06 8B CE FF 90 F0 01 00 00") &&
                  CheckBytes(VA_CharByteRead, "8A 81 01 01 00 00 33 D2 3A C2");
    Log("Signatures: GameInfo=%d Session=%d Player=%d", g_sigGameInfo, g_sigSession, g_sigPlayer);
}

using GetGameInfo_t = BYTE*(__cdecl*)();
using SessionGetInt_t = int(__fastcall*)(void* thisptr, void* edx, int idx);  // __thiscall via __fastcall

static int ReadDifficulty() {
    if (!g_sigGameInfo) return -1;
    __try {
        BYTE* gi = ((GetGameInfo_t)VA_GetGameInfo)();
        if (!gi) return -1;
        int d = *(int*)(gi + OFF_Difficulty);
        return (d >= 0 && d <= 2) ? d : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

static int ReadGameMode() {
    if (!g_sigSession) return -1;
    __try {
        void* sess = *(void**)VA_SessionGlobal;
        if (!sess || !*(void**)((BYTE*)sess + 0x28)) return -1;
        int m = ((SessionGetInt_t)VA_SessionGetInt)(sess, nullptr, SESSION_GAMEMODE);
        return (m >= 0 && m <= 5) ? m : -1;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
}

using GetPlayerInfo_t = BYTE*(__fastcall*)(void* ecx, void* edx, int primary);

// Copies the character's class-name FString (ANSI or UTF-16) for logging / sanity-checking.
static void ReadClassName(BYTE* info, int c, char* out, size_t outLen) {
    out[0] = 0;
    __try {
        BYTE* fs = info + OFF_CharClassName + c * 0x14;
        const BYTE* p = *(const BYTE**)fs;
        int n = *(int*)(fs + 4);
        if (!p || n <= 0 || n > 256) return;
        bool wide = n > 1 && p[1] == 0;
        size_t j = 0;
        for (int i = 0; i < n && j + 1 < outLen; i++) {
            char ch = wide ? (char)((const wchar_t*)p)[i] : (char)p[i];
            if (!ch) break;
            out[j++] = ch;
        }
        out[j] = 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; }
}

static int ReadCharacter() {
    if (!g_sigPlayer) return -1;
    for (int primary = 1; primary >= 0; --primary) {
        BYTE* info = nullptr;
        int c = -1;
        __try {
            info = ((GetPlayerInfo_t)VA_GetPlayerInfo)(nullptr, nullptr, primary);
            if (info) c = *(BYTE*)(info + OFF_Character);
        } __except (EXCEPTION_EXECUTE_HANDLER) { info = nullptr; }
        if (!info || (c != 0 && c != 1)) continue;

        // The class name the game spawns for this choice tells US from RU independently of the enum.
        char cls[128]; ReadClassName(info, c, cls, sizeof(cls));
        bool ru = strstr(cls, "RU") || strstr(cls, "Russ") || strstr(cls, "russ") || strstr(cls, "Voron");
        bool us = strstr(cls, "US") || strstr(cls, "Ameri") || strstr(cls, "ameri") || strstr(cls, "Archer");
        int byName = (ru && !us) ? 1 : (us && !ru) ? 0 : -1;
        static char lastLogged[160];
        char line[160]; sprintf_s(line, "slot%d byte=%d class='%s'", primary, c, cls);
        if (strcmp(line, lastLogged) != 0) { Log("Character: %s", line); strcpy_s(lastLogged, line); }
        return byName >= 0 ? byName : c;
    }
    return -1;
}

// ---------------------------------------------------------------------------------------------
// Main-thread polling via subclassed game window
// ---------------------------------------------------------------------------------------------
static HWND g_hwnd = nullptr;
static WNDPROC g_origWndProc = nullptr;
static bool g_wndUnicode = false;
static UINT g_pollMsg = 0;

static void PollOnMainThread() {
    int diff = ReadDifficulty();
    int mode = ReadGameMode();
    int chr = ReadCharacter();
    bool changed = false;
    EnterCriticalSection(&g_stateLock);
    if (diff != g_state.difficulty || mode != g_state.mode || chr != g_state.character) {
        Log("Poll: map=%s difficulty=%d mode=%d character=%d", g_state.map, diff, mode, chr);
        g_state.difficulty = diff;
        g_state.mode = mode;
        g_state.character = chr;
        changed = true;
    }
    g_state.engineOk = diff >= 0;
    LeaveCriticalSection(&g_stateLock);
    if (changed) SetEvent(g_wakeEvent);
}

static LRESULT CALLBACK SubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == g_pollMsg && g_pollMsg) { PollOnMainThread(); return 0; }
    WNDPROC orig = g_origWndProc;
    if (!orig) return g_wndUnicode ? DefWindowProcW(hwnd, msg, wp, lp) : DefWindowProcA(hwnd, msg, wp, lp);
    return g_wndUnicode ? CallWindowProcW(orig, hwnd, msg, wp, lp)
                        : CallWindowProcA(orig, hwnd, msg, wp, lp);
}

static BOOL CALLBACK FindWindowCb(HWND hwnd, LPARAM lp) {
    DWORD pid; DWORD tid = GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER)) return TRUE;
    RECT r; GetClientRect(hwnd, &r);
    auto best = (std::pair<HWND, LONG>*)lp;
    LONG area = (r.right - r.left) * (r.bottom - r.top);
    if (area > best->second && area >= 320 * 200) { best->first = hwnd; best->second = area; }
    (void)tid;
    return TRUE;
}

static void EnsureSubclassed() {
    if (g_hwnd && IsWindow(g_hwnd)) return;
    if (g_hwnd) { Log("Game window went away; searching again"); g_hwnd = nullptr; g_origWndProc = nullptr; }
    std::pair<HWND, LONG> best{nullptr, 0};
    EnumWindows(FindWindowCb, (LPARAM)&best);
    if (!best.first) return;
    g_wndUnicode = IsWindowUnicode(best.first) != FALSE;
    // The game thread may deliver a message the moment the new procedure is in, so the previous one
    // must already be stored: read it first, then swap. If another mod
    // subclassed in between, the swap returns its procedure instead and we chain to that.
    WNDPROC cur = g_wndUnicode ? (WNDPROC)GetWindowLongPtrW(best.first, GWLP_WNDPROC)
                               : (WNDPROC)GetWindowLongPtrA(best.first, GWLP_WNDPROC);
    if (!cur) { Log("Subclass failed (%lu)", GetLastError()); return; }
    g_origWndProc = cur;
    WNDPROC prev = g_wndUnicode
        ? (WNDPROC)SetWindowLongPtrW(best.first, GWLP_WNDPROC, (LONG_PTR)SubclassProc)
        : (WNDPROC)SetWindowLongPtrA(best.first, GWLP_WNDPROC, (LONG_PTR)SubclassProc);
    if (!prev) { Log("Subclass failed (%lu)", GetLastError()); g_origWndProc = nullptr; return; }
    if (prev != cur) g_origWndProc = prev;
    g_hwnd = best.first;
    char cls[128] = ""; GetClassNameA(g_hwnd, cls, sizeof(cls));
    Log("Subclassed game window %p class='%s' unicode=%d", (void*)g_hwnd, cls, g_wndUnicode);
}

// ---------------------------------------------------------------------------------------------
// Presentation
// ---------------------------------------------------------------------------------------------
// Names are the game's own (loc-int.umd [SINGLEMISSIONS] / [GameModeOthers]); text.h has them in
// every language the mod manager offers (scc::Language()).
struct MapInfo { const char* file; Text name; char kind; const char* image; };  // kind: S=story, C=co-op, D=deniable ops, M=menu
static const MapInfo kMaps[] = {
    {"menu", T_MainMenuName, 'M', "menu"},
    {"01_Market", T_Market, 'S', "map_01_market"},
    {"02_Museum", T_Museum, 'S', "map_02_museum"},
    {"03_Airfield", T_Airfield, 'S', "map_03_airfield"},
    {"04_FB-Coste", T_Diwaniya, 'S', "map_04_fbcoste"},
    {"05_WashingtonMonument", T_Washington, 'S', "map_05_washington"},
    {"06_WindowlessBuilding", T_WhiteBox, 'S', "map_06_whitebox"},
    {"07_LincolnMemorial", T_Lincoln, 'S', "map_07_lincoln"},
    {"08_ThirdEchelon_A", T_ThirdEchelonHQ, 'S', "map_08_thirdechelon"},
    {"08_ThirdEchelon_B", T_ThirdEchelonHQ, 'S', "map_08_thirdechelon"},
    {"09_AbandonedReservoir_A", T_Reservoir, 'S', "map_09_reservoir"},
    {"09_AbandonedReservoir_B", T_Reservoir, 'S', "map_09_reservoir"},
    {"10_StreetsAndGarden_A", T_Downtown, 'S', "map_10_downtown"},
    {"10_StreetsAndGarden_B", T_Downtown, 'S', "map_10_downtown"},
    {"11_WhiteHouse_A", T_WhiteHouse, 'S', "map_11_whitehouse"},
    {"11_WhiteHouse_B", T_WhiteHouse, 'S', "map_11_whitehouse"},
    {"C01_MafiaClub", T_Banya, 'C', "map_c01_banya"},
    {"C02_Embassy", T_Embassy, 'C', "map_c02_embassy"},
    {"C03_Bunker", T_Yastreb, 'C', "map_c03_yastreb"},
    {"C04_ResearchBase", T_Mozdok, 'C', "map_c04_mozdok"},
    {"C05_Antonov", T_Mozdok, 'C', "map_c05_antonov"},
    {"T01_LumberMill", T_LumberMill, 'D', nullptr},
    {"T03_PrintingPress", T_PrintingPress, 'D', nullptr},
    {"T04_ThirdEchelon", T_ThirdEchelon, 'D', nullptr},
    {"T05_Docks", T_SanFrancisco, 'D', nullptr},
    {"T06_Cemetery", T_NewOrleans, 'D', nullptr},
    {"T07_Jail", T_Portland, 'D', nullptr},
    {"T08_SecretLabs", T_SaltLake, 'D', nullptr},
};

static const MapInfo* FindMap(const char* file) {
    for (auto& m : kMaps) if (_stricmp(m.file, file) == 0) return &m;
    return nullptr;
}

// EGameMode: SinglePlayer, Hunter, CoopStory, LastStand, FaceOff, PureStealth
static const Text kModeNames[] = {T_Story, T_Hunter, T_CoopStory, T_LastStand, T_FaceOff, T_Infiltration};

static const char* Say(Text t) { return scc::Pick(kText[t]); }

// A difficulty name: the INI's, translated when it is still the English default.
static std::string DiffName(int d);

static void JsonEscape(std::string& out, const char* s) {
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { out += '\\'; out += (char)c; }
        else if (c < 0x20) { char b[8]; sprintf_s(b, "\\u%04x", c); out += b; }
        else out += (char)c;
    }
}

// Converts a CP_ACP string to UTF-8 (map names are ASCII, but ini overrides might not be).
static std::string ToUtf8(const char* s) {
    wchar_t w[512]; char u[1024];
    if (!MultiByteToWideChar(CP_ACP, 0, s, -1, w, 512)) return s;
    if (!WideCharToMultiByte(CP_UTF8, 0, w, -1, u, sizeof(u), nullptr, nullptr)) return s;
    return u;
}

static const char* kCharacterName[] = {"Archer", "Kestrel"};
static const char* kCharacterFaction[] = {"Third Echelon", "Voron"};

static std::string DiffName(int d) {
    static const Text kDiff[3] = {T_Rookie, T_Normal, T_Realistic};
    if (_stricmp(g_diffName[d], kDiffDefault[d]) == 0) return Say(kDiff[d]);
    return ToUtf8(g_diffName[d]);
}

static std::string BuildActivity(const GameState& st) {
    std::string details, state, largeImage, largeText, smallImage, smallText;
    const MapInfo* mi = st.map[0] ? FindMap(st.map) : nullptr;
    char kind = mi ? mi->kind : (st.map[0] ? '?' : 'B');

    if (kind == 'B' || kind == 'M') {
        details = Say(kind == 'B' ? T_StartingUp : T_MainMenu);
        largeImage = Img("menu");
        largeText = "Splinter Cell: Conviction";
    } else {
        details = mi ? Say(mi->name) : st.map;
        int mode = st.mode;
        if (kind == 'S') mode = 0;                                       // SP maps are always the story campaign
        else if (mode == 0 || mode < 0) mode = (kind == 'C') ? 2 : -1;   // session says SP/unknown on a co-op map
        bool deniableOps = mode == 1 || mode >= 3 || (mode < 0 && kind == 'D');

        std::string modeStr;
        if (deniableOps) modeStr = mode > 0 ? std::string(Say(T_DeniableOps)) + ": " + Say(kModeNames[mode]) : Say(T_DeniableOps);
        else if (mode >= 0) modeStr = Say(kModeNames[mode]);

        bool showDiff = st.difficulty >= 0 && (mode != 4 || g_showDifficultyInVersus);
        state = modeStr;
        if (showDiff) {
            if (!state.empty()) state += " - ";
            state += DiffName(st.difficulty);
            char key[16]; sprintf_s(key, "difficulty%d", st.difficulty);
            smallImage = Img(key);
            smallText = DiffName(st.difficulty);
        }

        bool coop = kind != 'S';
        std::string who;
        if (coop && st.character >= 0) {  // "Playing as {0} ({1})"
            who = Say(T_PlayingAs);
            for (auto [tag, v] : {std::pair{"{0}", kCharacterName[st.character]}, std::pair{"{1}", kCharacterFaction[st.character]}})
                if (size_t at = who.find(tag); at != std::string::npos) who.replace(at, 3, v);
        }

        // Deniable Ops has no map art: show the operative. Story maps use their loading-screen art.
        if (deniableOps && st.character >= 0) largeImage = Img(st.character ? "kestrel" : "archer");
        else if (mi && mi->image) largeImage = Img(mi->image);
        else largeImage = Img("menu");
        largeText = who.empty() ? details : (deniableOps ? who + " - " + details : details + " - " + who);
    }

    // type 0 = "Playing"; status_display_type 0 = the member list shows the application name.
    std::string j = "{\"type\":0,\"status_display_type\":0,";
    j += "\"details\":\""; JsonEscape(j, details.c_str()); j += "\"";
    if (!state.empty()) { j += ",\"state\":\""; JsonEscape(j, state.c_str()); j += "\""; }
    if (g_showElapsed && st.mapSince) { j += ",\"timestamps\":{\"start\":" + std::to_string(st.mapSince) + "}"; }
    if (!largeImage.empty() || !smallImage.empty()) {
        j += ",\"assets\":{";
        bool first = true;
        auto field = [&](const char* k, const std::string& v) {
            if (v.empty()) return;
            if (!first) j += ",";
            first = false;
            j += "\""; j += k; j += "\":\""; JsonEscape(j, v.c_str()); j += "\"";
        };
        field("large_image", largeImage.empty() ? "" : ToUtf8(largeImage.c_str()));
        if (!largeImage.empty()) field("large_text", largeText);
        field("small_image", smallImage.empty() ? "" : ToUtf8(smallImage.c_str()));
        if (!smallImage.empty()) field("small_text", smallText);
        j += "}";
    }
    j += "}";
    return j;
}

// ---------------------------------------------------------------------------------------------
// Discord IPC (named pipe, framed JSON: [u32 opcode][u32 len][payload])
// ---------------------------------------------------------------------------------------------
static HANDLE g_pipe = INVALID_HANDLE_VALUE;

static void PipeClose() {
    if (g_pipe != INVALID_HANDLE_VALUE) { CloseHandle(g_pipe); g_pipe = INVALID_HANDLE_VALUE; }
}

static bool PipeWrite(int op, const std::string& payload) {
    std::string buf(8 + payload.size(), '\0');
    DWORD hdr[2] = {(DWORD)op, (DWORD)payload.size()};
    memcpy(&buf[0], hdr, 8);
    memcpy(&buf[8], payload.data(), payload.size());
    DWORD w = 0;
    if (!WriteFile(g_pipe, buf.data(), (DWORD)buf.size(), &w, nullptr) || w != buf.size()) return false;
    return true;
}

// Drains any pending frames without blocking. Returns false if the pipe broke or Discord closed it.
static bool PipeDrain(bool logIt) {
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(g_pipe, nullptr, 0, nullptr, &avail, nullptr)) return false;
        if (avail < 8) return true;
        DWORD hdr[2], r;
        if (!ReadFile(g_pipe, hdr, 8, &r, nullptr) || r != 8) return false;
        // Discord's frames are small JSON; a huge length means a broken stream. Drop the connection
        // (every caller then closes the pipe) instead of trying to allocate it.
        if (hdr[1] > 64 * 1024) { Log("Discord <- bad frame (op%u, %u bytes); reconnecting", hdr[0], hdr[1]); return false; }
        std::string body(hdr[1], '\0');
        DWORD got = 0;
        while (got < hdr[1]) {
            if (!ReadFile(g_pipe, &body[got], hdr[1] - got, &r, nullptr) || !r) return false;
            got += r;
        }
        if (body.find("\"evt\":\"READY\"") != std::string::npos) { if (logIt) Log("Discord <- READY"); }
        else if (logIt || hdr[0] != 1 || body.find("\"evt\":\"ERROR\"") != std::string::npos)
            Log("Discord <- op%u %.300s", hdr[0], body.c_str());
        if (hdr[0] == 2) return false;           // CLOSE
        if (hdr[0] == 3) PipeWrite(4, body);     // PING -> PONG
    }
}

static bool PipeConnect() {
    for (int i = 0; i < 10; i++) {
        char name[64]; sprintf_s(name, "\\\\.\\pipe\\discord-ipc-%d", i);
        HANDLE h = g_origCreateFileA(name, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        g_pipe = h;
        std::string hs = std::string("{\"v\":1,\"client_id\":\"") + g_clientId + "\"}";
        if (!PipeWrite(0, hs)) { PipeClose(); continue; }
        // Wait briefly for READY.
        for (int t = 0; t < 50; t++) {
            DWORD avail = 0;
            if (!PeekNamedPipe(g_pipe, nullptr, 0, nullptr, &avail, nullptr)) break;
            if (avail >= 8) break;
            Sleep(20);
        }
        if (!PipeDrain(true)) { PipeClose(); continue; }
        Log("Connected to Discord on %s", name);
        return true;
    }
    return false;
}

static bool SendActivity(const std::string& activity) {
    static unsigned nonce = 0;
    std::string p = "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(GetCurrentProcessId()) +
                    ",\"activity\":" + activity + "},\"nonce\":\"" + std::to_string(++nonce) + "\"}";
    if (!PipeWrite(1, p)) return false;
    Sleep(50);
    return PipeDrain(false);
}

// ---------------------------------------------------------------------------------------------
// Worker
// ---------------------------------------------------------------------------------------------
static DWORD WINAPI Worker(LPVOID) {
    g_pollMsg = RegisterWindowMessageA("ConvictionRPC.Poll");
    VerifySignatures();
    std::string lastSent;
    DWORD lastSendTick = 0, lastConnectTry = 0;
    for (;;) {
        WaitForSingleObject(g_wakeEvent, 2000);

        // Switched off by an INI reload: clear the presence and drop the connection.
        if (!g_enabled) {
            if (g_pipe != INVALID_HANDLE_VALUE) {
                SendActivity("null");
                PipeClose();
                lastSent.clear();
                Log("Disabled; presence cleared");
            }
            continue;
        }

        // Ask the game thread to refresh difficulty / mode.
        EnsureSubclassed();
        if (g_hwnd && g_pollMsg) PostMessageA(g_hwnd, g_pollMsg, 0, 0);
        Sleep(100);   // let the poll run and let rapid file opens settle

        GameState st;
        EnterCriticalSection(&g_stateLock);
        st = g_state;
        LeaveCriticalSection(&g_stateLock);

        if (g_pipe == INVALID_HANDLE_VALUE) {
            DWORD now = GetTickCount();
            if (lastConnectTry && now - lastConnectTry < 10000) continue;
            lastConnectTry = now;
            if (!PipeConnect()) continue;
            lastSent.clear();
        }

        EnterCriticalSection(&g_cfgLock);
        // Preview/testing overrides ([Debug] FakeMode / FakeDifficulty / FakeCharacter, -1 = off).
        if (g_fakeMode >= 0) st.mode = g_fakeMode;
        if (g_fakeDifficulty >= 0) st.difficulty = g_fakeDifficulty;
        if (g_fakeCharacter >= 0) st.character = g_fakeCharacter;
        std::string act = BuildActivity(st);
        LeaveCriticalSection(&g_cfgLock);
        DWORD now = GetTickCount();
        // Discord rate-limits SET_ACTIVITY (~5 per 20s); only resend on change, max once per 4s.
        if (act != lastSent && now - lastSendTick >= 4000) {
            if (SendActivity(act)) {
                Log("Presence -> %s", act.c_str());
                lastSent = act;
                lastSendTick = now;
            } else {
                Log("Discord pipe lost");
                PipeClose();
            }
        } else if (!PipeDrain(false)) {
            Log("Discord pipe closed");
            PipeClose();
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread whenever the INI changes. Returns 1.
// The worker rebuilds the presence from the new [Display] / [Images] values on its next pass (woken
// now); Enabled = 0 clears the presence and disconnects, 1 connects again. [Debug] Log is checked
// on every line. ClientId only matters when connecting, so it keeps its start-up value.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_iniPath[0]) return 1;  // not running in the game
    LoadConfig(false);
    Log("Settings reloaded (Conviction.Sync): Enabled=%d ShowElapsedTime=%d ShowDifficultyInFaceOff=%d "
        "Difficulty=%s/%s/%s", g_enabled, g_showElapsed, g_showDifficultyInVersus, g_diffName[0], g_diffName[1],
        g_diffName[2]);
    if (g_wakeEvent) SetEvent(g_wakeEvent);
    return 1;
}

// ---------------------------------------------------------------------------------------------
BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID) {
    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(mod);

    char exe[MAX_PATH]; GetModuleFileNameA(nullptr, exe, MAX_PATH);
    const char* exeName = strrchr(exe, '\\'); exeName = exeName ? exeName + 1 : exe;
    if (_stricmp(exeName, "Conviction_game.exe") != 0) return TRUE;   // don't run inside other processes

    GetModuleFileNameA(mod, g_dir, MAX_PATH);
    if (char* s = strrchr(g_dir, '\\')) *s = 0;
    sprintf_s(g_iniPath, "%s\\ConvictionRPC.ini", g_dir);
    sprintf_s(g_logPath, "%s\\.log", g_dir);   // logs go in scripts\.log
    CreateDirectoryA(g_logPath, nullptr);
    sprintf_s(g_logPath, "%s\\.log\\ConvictionRPC.log", g_dir);
    InitializeCriticalSection(&g_logLock);
    InitializeCriticalSection(&g_stateLock);
    InitializeCriticalSection(&g_cfgLock);
    LoadConfig(true);
    if (g_debug) DeleteFileA(g_logPath);
    if (!g_clientId[0]) { Log("No [Discord] ClientId set in the ini; presence disabled"); return TRUE; }
    // Enabled = 0 still installs everything (the file hooks only watch which map loads) so that a
    // reload can switch presence on; the worker stays idle until then.
    Log("ConvictionRPC loaded (client id %s)%s", g_clientId, g_enabled ? "" : ", disabled in the ini");

    g_wakeEvent = CreateEventA(nullptr, FALSE, TRUE, nullptr);
    InstallFileHooks();
    if (HANDLE t = CreateThread(nullptr, 0, Worker, nullptr, 0, nullptr)) CloseHandle(t);
    return TRUE;
}
