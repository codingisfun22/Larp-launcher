// ============================================================================
//  Larp Launcher - a liquid-glass front end for larp.exe
//
//  Rendering: Direct2D + DirectWrite on a D3D11 swap chain, presented in sync
//  with the monitor. Panels are slabs of glass over an animated backdrop: the
//  backdrop behind each pane is blurred, saturated a touch, and bent hard at
//  the rim by a signed-distance displacement map, with fine grain, a sheen
//  across the top and a soft shade along the bottom inside edge.
//
//  Build: Visual Studio 2022, "Desktop development with C++".
//         New empty C++ project, drop this file in, then set
//         Windows subsystem, Unicode, C++17, x64, Release.
// ============================================================================

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <shlobj.h>
#include <shellapi.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <d2d1_1.h>
#include <d2d1effects.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <wincodec.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <dwmapi.h>
#include <string>
#include <vector>
#include <unordered_map>
#include <algorithm>
#include <cmath>
#include <cstdio>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

// ================================================================== small helpers
static float gTime = 0.f;                    // seconds since start
static float gDt = 0.016f;                   // seconds this frame
template <class T> static void SafeRelease(T*& p) { if (p) { p->Release(); p = nullptr; } }
static float Clamp01(float v) { return v < 0.f ? 0.f : (v > 1.f ? 1.f : v); }
static float Clampf(float v, float a, float b) { return v < a ? a : (v > b ? b : v); }
static int   Clampi(int v, int a, int b) { return v < a ? a : (v > b ? b : v); }
static float Ease(float t) { return 1.f - powf(1.f - Clamp01(t), 3.f); }

// deterministic 0..1 noise, used by the backdrop and the grain tile
static float LqHash(int i, int k) {
    unsigned h = (unsigned)i * 374761393u + (unsigned)k * 668265263u;
    h = (h ^ (h >> 13)) * 1274126177u;
    return (float)((h ^ (h >> 16)) & 0xFFFFFFu) / (float)0xFFFFFF;
}

static std::wstring Widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static std::wstring IntStr(long long v) { wchar_t b[32]; swprintf(b, 32, L"%lld", v); return b; }
static std::wstring F2Str(float v) { wchar_t b[32]; swprintf(b, 32, L"%.2f", v); return b; }

static bool FileThere(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static bool DirThere(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static std::wstring Join(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    std::wstring r = a;
    if (r.back() != L'\\' && r.back() != L'/') r += L'\\';
    return r + b;
}
static std::wstring ParentOf(const std::wstring& p) {
    size_t i = p.find_last_of(L"\\/");
    return i == std::wstring::npos ? L"" : p.substr(0, i);
}
static std::wstring TrimWS(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n\"");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n\"");
    return s.substr(a, b - a + 1);
}
static void EnsureDir(const std::wstring& p) { if (!p.empty() && !DirThere(p)) CreateDirectoryW(p.c_str(), nullptr); }

// Delete a folder and everything in it (used by "Rebuild shader cache").
static bool NukeDir(const std::wstring& dir) {
    if (!DirThere(dir)) return true;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(dir, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            std::wstring full = Join(dir, n);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) NukeDir(full);
            else { SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL); DeleteFileW(full.c_str()); }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return RemoveDirectoryW(dir.c_str()) != 0;
}

// ================================================================== settings
// Every one of these is written to launcher.ini and turned into the matching
// LARP_* environment variable (or command-line flag) when the game starts.
struct Settings {
    // ---- what the game is told
    int  preset = 0;            // 0 automatic, 1 series-s, 2 series-x
    int  controls = 0;          // 0 automatic (larp decides), 1 keyboard+mouse, 2 xbox pad, 3 playstation pad
    int  frameRate = 2;         // options.ini frame_rate: 0 = 30, 1 = 40, 2 = 60
    int  language = 0;          // 0 auto, then en de fr es pl pt-BR tr zh-CN zh-TW
    int  displayMode = 0;       // 0 larp's default (windowed), 1 borderless, 2 fullscreen
    int  refresh = 0;           // 0 = desktop, else Hz
    int  resIdx = 0;            // 0 title default, 1 3440x1440 ultrawide (the only other size larp supports)
    int  darkTitle = 0;         // 0 auto, 1 on, 2 off
    bool hdr = false;
    int  paperWhite = 150;      // nits 80..500
    int  hdrMaxNits = 0;        // 0 = use the display's own figure
    float exposure = 0.f;       // -2..+2 EV
    bool skipIntro = true;      // -skipToIIS, which larp's own launcher passes unless asked for the intro
    int  skipBink = 0;          // 0 keep, 1 play-once, 2 all
    bool dsTriggers = true;
    bool dsRumble = false;
    int  dsLightbar = 0;        // 0 default, 1 off, 2 red, 3 green, 4 purple, 5 white
    float mouseSens = 1.f;
    float mouseCamSens = 0.0015f;
    bool invertY = false;
    bool wheelInvert = false;
    bool directMouse = false;   // opt-in in larp
    bool mapMouse = true;
    bool keyboardDriving = false;   // controls.ini keyboard_driving (larp 1.1.12+)
    float adsSens = 1.0f;           // controls.ini ads_sensitivity
    bool lmbMelee = false;          // controls.ini lmb_melee
    bool flightMouse = false;       // controls.ini flight_mouse (larp 1.2+)
    bool puzzleDrag = false;        // controls.ini left/right_stick_drag on Mouse4 / Mouse5 (larp 1.2+)
    int  keptMips = 0;              // LARP_KEPT_MIPS_MB: 0 larp's default, 1 = 256, 2 = 512, 3 = 1024
    std::wstring ctlProfile;        // controls.ini profile, as larp's F10 menu set it
    bool vehicleAutoCenter = true;  // controls.ini default
    bool firstPerson = false;
    bool mfgUnlocker = false;
    bool cvv = false;
    bool fgHudless = true;
    int  fgBackend = 0;         // 0 ngx, 1 streamline
    bool upscalerOff = false;
    int  streamBudget = 0;      // MB, 0 leaves the preset alone
    int  cardBudget = 0;        // MB, 0 uses the real figure
    int  preloadThreads = 0;    // 0 larp's default, 1 low, 2 medium, 3 high, 4 max
    int  dstorageWorkers = 0;   // 0 = one per core
    int  dstorageStaging = 32;  // MiB
    int  pipelineWaitMs = 0;
    bool noMods = false;
    bool noAdvisor = false;
    bool trainer = true;        // larp's own launcher always sets LARP_TRAINER=1
    // ---- bisecting a 0x887A0005, straight from the troubleshooting guide
    bool agilityOff = false;
    bool byteViewsOff = false;
    bool shaderReplaceOff = false;
    bool dred = false;
    bool amdGlassPrepass = false;
    bool titleWatchdogOff = false;
    bool stacksAtKill = false;
    bool d3d12Debug = false;
    // ---- the launcher's own glass, the same knobs VibrancePro has
    int  glassLook = 1;         // 0 clear, 1 regular, 2 thick, 3 tinted
    int  glassAmt = 60;         // see-through: how brightly the backdrop shows
    int  glassFrost = 25;       // scales the blur
    int  glassGrain = 20;
    int  glassPanel = 45;       // panel wash, keeps text readable
    int  glassRefr = 100;       // how hard the rim bends what is behind it
    int  glassTint = 0x40202030;// aarrggbb, used by the tinted look
    int  glow = 35;
    int  bgMode = 0;            // 0 animated, 1 your own picture, 2 plain
    bool animate = true;
    std::wstring bgImage;
    // ---- text
    std::wstring fontFamily;    // empty = the automatic choice
    int  textPct = 100;         // 80..150
    bool textHeavy = false;     // one weight up everywhere
    bool textShadow = true;     // firm shadows under light text
    int  uiPct = 0;             // interface size: 0 automatic (fits any screen), else 70..160 %
};
static Settings S;

static std::wstring gRoot;        // the Larp folder
static std::wstring gLarpExePath; // larp.exe itself (bin\\larp.exe in every current release)
static std::wstring gGameDir;     // the unpacked game folder
static std::wstring gIni;         // %APPDATA%\\LarpLauncher\\launcher.ini - the same wherever the exe sits

static std::wstring LarpExe() { return gLarpExePath.empty() ? Join(gRoot, L"bin\\larp.exe") : gLarpExePath; }
static std::wstring LarpBin() { return ParentOf(LarpExe()); }
static std::wstring CacheDir() { return Join(gRoot, L"cache"); }
static std::wstring DataDir() { return Join(gRoot, L"data"); }
static std::wstring LogDir() { return Join(gRoot, L"logs"); }
static std::wstring GameExe() { return Join(gGameDir, L"game_scarlett_master.exe"); }

static int  RI(const wchar_t* k, int d) { return (int)GetPrivateProfileIntW(L"Launcher", k, d, gIni.c_str()); }
static void WI(const wchar_t* k, int v) { WritePrivateProfileStringW(L"Launcher", k, IntStr(v).c_str(), gIni.c_str()); }

static void LoadSettings() {
    S.preset = Clampi(RI(L"preset", 0), 0, 2);
    S.controls = Clampi(RI(L"input", 0), 0, 3);
    S.language = Clampi(RI(L"language", 0), 0, 9);
    S.displayMode = Clampi(RI(L"window_mode", 0), 0, 2);
    S.refresh = Clampi(RI(L"refresh", 0), 0, 500);
    S.resIdx = Clampi(RI(L"output_size", 0), 0, 1);
    S.darkTitle = Clampi(RI(L"dark_title", 0), 0, 2);
    S.hdr = RI(L"hdr", 0) != 0;
    S.paperWhite = Clampi(RI(L"paper_white", 150), 80, 500);
    S.hdrMaxNits = Clampi(RI(L"hdr_max_nits", 0), 0, 10000);
    S.exposure = Clampf(RI(L"exposure_x100", 0) / 100.f, -2.f, 2.f);
    S.skipIntro = RI(L"skip_to_menu", 1) != 0;
    S.skipBink = Clampi(RI(L"skip_bink", 0), 0, 2);
    S.dsTriggers = RI(L"ds_triggers", 1) != 0;
    S.dsRumble = RI(L"ds_rumble", 0) != 0;
    S.dsLightbar = Clampi(RI(L"ds_lightbar", 0), 0, 5);
    S.mouseSens = Clampf(RI(L"mouse_sens_x100", 100) / 100.f, 0.1f, 5.f);
    S.mouseCamSens = Clampf(RI(L"mouse_cam_sens_x10000", 15) / 10000.f, 0.0002f, 0.0080f);
    S.invertY = RI(L"invert_y", 0) != 0;
    S.wheelInvert = RI(L"wheel_invert", 0) != 0;
    S.directMouse = RI(L"mouse_direct", 0) != 0;
    S.mapMouse = RI(L"map_mouse", 1) != 0;
    S.keyboardDriving = RI(L"keyboard_driving", 0) != 0;
    S.vehicleAutoCenter = RI(L"vehicle_center", 1) != 0;
    S.firstPerson = RI(L"first_person", 0) != 0;
    S.mfgUnlocker = RI(L"mfg_unlocker", 0) != 0;
    S.cvv = RI(L"cvv", 0) != 0;
    S.fgHudless = RI(L"fg_hudless", 1) != 0;
    S.fgBackend = Clampi(RI(L"fg_backend", 0), 0, 1);
    S.upscalerOff = RI(L"upscaler_off", 0) != 0;
    S.streamBudget = Clampi(RI(L"stream_budget", 0), 0, 32768);
    S.cardBudget = Clampi(RI(L"card_budget", 0), 0, 65536);
    S.preloadThreads = Clampi(RI(L"compile_threads", 0), 0, 4);
    S.dstorageWorkers = Clampi(RI(L"dstorage_workers", 0), 0, 64);
    S.dstorageStaging = Clampi(RI(L"dstorage_staging", 32), 16, 512);
    S.pipelineWaitMs = Clampi(RI(L"pipeline_wait_ms", 0), 0, 30);
    S.noMods = RI(L"no_mods", 0) != 0;
    S.noAdvisor = RI(L"no_advisor", 0) != 0;
    S.trainer = RI(L"trainer_on", 1) != 0;
    S.agilityOff = RI(L"agility_off", 0) != 0;
    S.byteViewsOff = RI(L"byte_views_off", 0) != 0;
    S.shaderReplaceOff = RI(L"shader_replace_off", 0) != 0;
    S.dred = RI(L"dred", 0) != 0;
    S.amdGlassPrepass = RI(L"amd_glass_prepass", 0) != 0;
    S.titleWatchdogOff = RI(L"title_watchdog_off", 0) != 0;
    S.stacksAtKill = RI(L"stacks_at_kill", 0) != 0;
    S.d3d12Debug = RI(L"d3d12_debug", 0) != 0;
    S.glassLook = Clampi(RI(L"glass_look", 1), 0, 3);
    S.glassAmt = Clampi(RI(L"glass_amt", 60), 0, 100);
    S.glassFrost = Clampi(RI(L"glass_frost", 38), 0, 100);
    S.glassGrain = Clampi(RI(L"glass_grain", 20), 0, 100);
    S.glassPanel = Clampi(RI(L"glass_panel", 16), 0, 100);
    S.glassRefr = Clampi(RI(L"glass_refr", 60), 0, 300);
    S.glassTint = (int)GetPrivateProfileIntW(L"Launcher", L"glass_tint", 0x40202030, gIni.c_str());
    S.glow = Clampi(RI(L"glow", 35), 0, 100);
    S.bgMode = Clampi(RI(L"bg_mode", 0), 0, 2);
    S.animate = RI(L"animate", 1) != 0;
    S.textPct = Clampi(RI(L"text_pct", 100), 80, 150);
    S.textHeavy = RI(L"text_heavy", 0) != 0;
    S.textShadow = RI(L"text_shadow", 1) != 0;
    S.uiPct = RI(L"ui_pct", 0); if (S.uiPct) S.uiPct = Clampi(S.uiPct, 70, 160);
    S.keptMips = Clampi(RI(L"kept_mips", 0), 0, 3);
    {
        wchar_t fb[256];
        GetPrivateProfileStringW(L"Launcher", L"font_family", L"", fb, 256, gIni.c_str());
        S.fontFamily = fb;
    }
    {
        wchar_t b[1024];
        GetPrivateProfileStringW(L"Launcher", L"bg_image", L"", b, 1024, gIni.c_str());
        S.bgImage = b;
    }
}

static void SaveSettings() {
    WI(L"preset", S.preset);                 WI(L"input", S.controls);
    WI(L"language", S.language);             WI(L"window_mode", S.displayMode);
    WI(L"refresh", S.refresh);               WI(L"output_size", S.resIdx);
    WI(L"dark_title", S.darkTitle);          WI(L"hdr", S.hdr);
    WI(L"paper_white", S.paperWhite);        WI(L"hdr_max_nits", S.hdrMaxNits);
    WI(L"exposure_x100", (int)lroundf(S.exposure * 100.f));
    WI(L"skip_to_menu", S.skipIntro);          WI(L"skip_bink", S.skipBink);
    WI(L"ds_triggers", S.dsTriggers);        WI(L"ds_rumble", S.dsRumble);
    WI(L"ds_lightbar", S.dsLightbar);
    WI(L"mouse_sens_x100", (int)lroundf(S.mouseSens * 100.f));
    WI(L"mouse_cam_sens_x10000", (int)lroundf(S.mouseCamSens * 10000.f));
    WI(L"invert_y", S.invertY);              WI(L"wheel_invert", S.wheelInvert);
    WI(L"mouse_direct", S.directMouse);      WI(L"map_mouse", S.mapMouse);
    WI(L"keyboard_driving", S.keyboardDriving);
    WI(L"vehicle_center", S.vehicleAutoCenter);
    WI(L"first_person", S.firstPerson);      WI(L"mfg_unlocker", S.mfgUnlocker);
    WI(L"cvv", S.cvv);                       WI(L"fg_hudless", S.fgHudless);
    WI(L"fg_backend", S.fgBackend);          WI(L"upscaler_off", S.upscalerOff);
    WI(L"stream_budget", S.streamBudget);    WI(L"card_budget", S.cardBudget);
    WI(L"compile_threads", S.preloadThreads);
    WI(L"dstorage_workers", S.dstorageWorkers);
    WI(L"dstorage_staging", S.dstorageStaging);
    WI(L"pipeline_wait_ms", S.pipelineWaitMs);
    WI(L"no_mods", S.noMods);                WI(L"no_advisor", S.noAdvisor);
    WI(L"trainer_on", S.trainer);               WI(L"agility_off", S.agilityOff);
    WI(L"byte_views_off", S.byteViewsOff);   WI(L"shader_replace_off", S.shaderReplaceOff);
    WI(L"dred", S.dred);                     WI(L"amd_glass_prepass", S.amdGlassPrepass);
    WI(L"title_watchdog_off", S.titleWatchdogOff);
    WI(L"stacks_at_kill", S.stacksAtKill);   WI(L"d3d12_debug", S.d3d12Debug);
    WI(L"glass_look", S.glassLook);          WI(L"glass_amt", S.glassAmt);
    WI(L"glass_frost", S.glassFrost);        WI(L"glass_grain", S.glassGrain);
    WI(L"glass_panel", S.glassPanel);        WI(L"glass_refr", S.glassRefr);
    WI(L"glass_tint", S.glassTint);          WI(L"glow", S.glow);
    WI(L"bg_mode", S.bgMode);                WI(L"animate", S.animate);
    WI(L"text_pct", S.textPct);              WI(L"text_heavy", S.textHeavy);
    WI(L"text_shadow", S.textShadow);        WI(L"ui_pct", S.uiPct);
    WI(L"kept_mips", S.keptMips);
    WritePrivateProfileStringW(L"Launcher", L"font_family", S.fontFamily.c_str(), gIni.c_str());
    WritePrivateProfileStringW(L"Launcher", L"bg_image", S.bgImage.c_str(), gIni.c_str());
}

// game-dir.txt is the same file configure.cmd writes, so the two agree.
static std::wstring ReadGameDirTxt(const std::wstring& root) {
    if (root.empty()) return L"";
    std::wstring f = Join(root, L"game-dir.txt");
    HANDLE h = CreateFileW(f.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return L"";
    char buf[2048]; DWORD rd = 0;
    std::wstring out;
    if (ReadFile(h, buf, sizeof(buf) - 1, &rd, nullptr) && rd) {
        buf[rd] = 0;
        std::string s(buf);
        size_t nl = s.find_first_of("\r\n");
        if (nl != std::string::npos) s = s.substr(0, nl);
        out = TrimWS(Widen(s));
        while (!out.empty() && (out.back() == L'\\' || out.back() == L'/')) out.pop_back();
    }
    CloseHandle(h);
    return out;
}
static void SaveGameDir() {
    WritePrivateProfileStringW(L"Launcher", L"game_dir", gGameDir.c_str(), gIni.c_str());
    if (gRoot.empty() || gGameDir.empty()) return;
    std::wstring f = Join(gRoot, L"game-dir.txt");
    HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    int n = WideCharToMultiByte(CP_ACP, 0, gGameDir.c_str(), (int)gGameDir.size(), nullptr, 0, nullptr, nullptr);
    std::string a(n, '\0');
    WideCharToMultiByte(CP_ACP, 0, gGameDir.c_str(), (int)gGameDir.size(), &a[0], n, nullptr, nullptr);
    a += "\r\n";
    DWORD wr = 0; WriteFile(h, a.data(), (DWORD)a.size(), &wr, nullptr);
    CloseHandle(h);
}
static void SaveLarpRoot() {
    WritePrivateProfileStringW(L"Launcher", L"larp_root", gRoot.c_str(), gIni.c_str());
    WritePrivateProfileStringW(L"Launcher", L"larp_exe", gLarpExePath.c_str(), gIni.c_str());
}

// ---- what the game folder says about itself
static std::wstring gGameVer, gTitleId;
static void ReadGameManifest() {
    gGameVer.clear(); gTitleId.clear();
    if (gGameDir.empty()) return;
    std::wstring f = Join(gGameDir, L"MicrosoftGame.config");
    HANDLE h = CreateFileW(f.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    std::string txt; char buf[8192]; DWORD rd = 0;
    while (txt.size() < 256 * 1024 && ReadFile(h, buf, sizeof buf, &rd, nullptr) && rd) txt.append(buf, rd);
    CloseHandle(h);
    auto attr = [&](const char* tag, const char* name) -> std::string {
        size_t t = txt.find(tag);
        if (t == std::string::npos) return "";
        size_t e = txt.find('>', t);
        std::string key = std::string(name) + "=\"";
        size_t a = txt.find(key, t);
        if (a == std::string::npos || (e != std::string::npos && a > e)) return "";
        a += key.size();
        size_t b = txt.find('"', a);
        return b == std::string::npos ? "" : txt.substr(a, b - a);
    };
    auto elem = [&](const char* tag) -> std::string {
        std::string open = std::string("<") + tag + ">", close = std::string("</") + tag + ">";
        size_t a = txt.find(open);
        if (a == std::string::npos) return "";
        a += open.size();
        size_t b = txt.find(close, a);
        return b == std::string::npos ? "" : txt.substr(a, b - a);
    };
    std::string v = attr("<Identity", "Version");
    std::string id = elem("TitleId");
    if (v.size() < 32) gGameVer = Widen(v);
    if (id.size() < 32) gTitleId = Widen(id);
}

static void SetGameDir(const std::wstring& d) {
    gGameDir = d;
    while (!gGameDir.empty() && (gGameDir.back() == L'\\' || gGameDir.back() == L'/')) gGameDir.pop_back();
    SaveGameDir();
    ReadGameManifest();
}

// ================================================================== larp's own option files
static const wchar_t* kFps[3] = { L"30", L"40", L"60" };
// options.ini (frame_rate, stream_budget) and controls.ini (mouse sensitivity and
// friends) are the files larp and its own launcher read. The launcher edits the
// values in place and keeps every comment, so series-x.cmd sees the same choices.
static bool ReadBytes(const std::wstring& p, std::string& out) {
    out.clear();
    HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{}; GetFileSizeEx(f, &sz);
    if (sz.QuadPart > 0 && sz.QuadPart < (1 << 20)) {
        out.resize((size_t)sz.QuadPart);
        DWORD rd = 0; ReadFile(f, &out[0], (DWORD)out.size(), &rd, nullptr); out.resize(rd);
    }
    CloseHandle(f);
    return true;
}
static bool WriteBytes(const std::wstring& p, const std::string& s) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0; BOOL ok = WriteFile(f, s.data(), (DWORD)s.size(), &wr, nullptr);
    CloseHandle(f);
    return ok && wr == s.size();
}
static std::string LowerTrim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    std::string t = a == std::string::npos ? "" : s.substr(a, b - a + 1);
    for (auto& c : t) c = (char)tolower((unsigned char)c);
    return t;
}
// `key = value` lines, ';' or '#' starts a comment - the same rules launch.ps1 reads them by.
static bool IniGet(const std::string& txt, const char* key, std::string& val) {
    size_t i = 0;
    bool found = false;
    while (i < txt.size()) {
        size_t e = txt.find('\n', i); if (e == std::string::npos) e = txt.size();
        std::string ln = txt.substr(i, e - i);
        size_t c = ln.find_first_of(";#"); if (c != std::string::npos) ln.resize(c);
        size_t eq = ln.find('=');
        if (eq != std::string::npos && LowerTrim(ln.substr(0, eq)) == key) { val = LowerTrim(ln.substr(eq + 1)); found = true; }
        i = e + 1;
    }
    return found;
}
static std::string IniSet(const std::string& txt, const char* key, const std::string& val) {
    std::string out; bool done = false;
    size_t i = 0;
    while (i < txt.size()) {
        size_t e = txt.find('\n', i);
        bool nl = e != std::string::npos; if (!nl) e = txt.size();
        std::string ln = txt.substr(i, e - i), code = ln;
        size_t c = code.find_first_of(";#"); if (c != std::string::npos) code.resize(c);
        size_t eq = code.find('=');
        if (!done && eq != std::string::npos && LowerTrim(code.substr(0, eq)) == key) {
            bool cr = !ln.empty() && ln.back() == '\r';
            ln = std::string(key) + " = " + val + (cr ? "\r" : "");
            done = true;
        }
        out += ln; if (nl) out += '\n';
        i = e + 1;
    }
    if (!done) {
        if (!out.empty() && out.back() != '\n') out += "\r\n";
        out += std::string(key) + " = " + val + "\r\n";
    }
    return out;
}
// Turns an active `key = value` line into a comment (larp's way of "not set").
static std::string IniUnset(const std::string& txt, const char* key) {
    std::string out; size_t i = 0;
    while (i < txt.size()) {
        size_t e = txt.find('\n', i);
        bool nl = e != std::string::npos; if (!nl) e = txt.size();
        std::string ln = txt.substr(i, e - i), code = ln;
        size_t c = code.find_first_of(";#"); if (c != std::string::npos) code.resize(c);
        size_t eq = code.find('=');
        if (eq != std::string::npos && LowerTrim(code.substr(0, eq)) == key) ln = "; " + ln;
        out += ln; if (nl) out += '\n';
        i = e + 1;
    }
    return out;
}
static std::string Narrow(const std::wstring& w) { std::string s; for (wchar_t c : w) s.push_back(c < 128 ? (char)c : '?'); return s; }
static std::string FStr(float v) { char b[32]; sprintf_s(b, "%.2f", v); return b; }

static std::wstring OptionsIni() { return Join(gRoot, L"options.ini"); }
static std::wstring ControlsIni() { return Join(gRoot, L"controls.ini"); }

// Pulls the values in larp's files into the launcher's settings.
static void LoadGameIni();
static bool gLarpNewCtl = false;      // this larp's controls.example.ini knows keyboard_driving / ads_sensitivity (1.1.12+)
static bool gLarpHasSdl = false;      // bin\SDL3.dll is there: DualSense / DualShock 4 work natively
static bool gLarpFlight = false;      // controls.example.ini knows flight_mouse (1.2+)
static bool gLarpDrag = false;        // controls.example.ini knows left_stick_drag (1.2+)
static void LoadLarpFiles() {
    LoadGameIni();
    if (gRoot.empty()) return;
    std::string t, v;
    {
        std::string ex; ReadBytes(Join(gRoot, L"controls.example.ini"), ex);
        gLarpNewCtl = ex.find("ads_sensitivity") != std::string::npos && ex.find("keyboard_driving") != std::string::npos;
        gLarpHasSdl = FileThere(Join(LarpBin(), L"SDL3.dll"));
        gLarpFlight = ex.find("flight_mouse") != std::string::npos;
        gLarpDrag = ex.find("left_stick_drag") != std::string::npos;
    }
    if (ReadBytes(OptionsIni(), t)) {
        if (IniGet(t, "frame_rate", v)) S.frameRate = v == "30" ? 0 : v == "40" ? 1 : 2;
        if (IniGet(t, "stream_budget", v)) S.streamBudget = v == "default" ? 0 : Clampi(atoi(v.c_str()), 0, 9999999);
    }
    if (ReadBytes(ControlsIni(), t)) {
        if (IniGet(t, "sensitivity", v)) S.mouseSens = Clampf((float)atof(v.c_str()), 0.1f, 5.f);
        if (IniGet(t, "invert_y", v)) S.invertY = atoi(v.c_str()) != 0;
        if (IniGet(t, "wheel_invert", v)) S.wheelInvert = atoi(v.c_str()) != 0;
        if (IniGet(t, "vehicle_auto_center", v)) S.vehicleAutoCenter = atoi(v.c_str()) != 0;
        S.keyboardDriving = IniGet(t, "keyboard_driving", v) && atoi(v.c_str()) != 0;
        S.adsSens = IniGet(t, "ads_sensitivity", v) ? Clampf((float)atof(v.c_str()), 0.1f, 2.f) : 1.f;
        S.lmbMelee = IniGet(t, "lmb_melee", v) && atoi(v.c_str()) != 0;
        S.flightMouse = IniGet(t, "flight_mouse", v) && atoi(v.c_str()) != 0;
        S.puzzleDrag = IniGet(t, "left_stick_drag", v) || IniGet(t, "right_stick_drag", v);
        S.ctlProfile.clear();
        if (IniGet(t, "profile", v)) for (char c : v) S.ctlProfile.push_back((wchar_t)c);
    }
}

// Writes the launcher's choices back; a file is only touched when a value really changed.
static void SyncLarpFiles() {
    if (gRoot.empty() || !DirThere(gRoot)) return;
    {
        std::string t, v;
        bool had = ReadBytes(OptionsIni(), t);
        if (!had)
            t = "; What series-x.cmd and series-s.cmd start the game with: read at each launch.\r\n\r\n"
                "; Frames a second the game aims for: 30, 40, 60. The game's own is 30.\r\n"
                "frame_rate = 60\r\n\r\n"
                "; The game's budget for streamed textures and geometry in MB: default, or a number lower than\r\n"
                "; the game's own (6236 as a Series X, 3977 as a Series S).\r\n"
                "stream_budget = default\r\n";
        std::string fps = Narrow(kFps[Clampi(S.frameRate, 0, 2)]);
        std::string sb = S.streamBudget > 0 ? Narrow(IntStr(S.streamBudget)) : "default";
        std::string n = t;
        if (!IniGet(n, "frame_rate", v) || v != fps) n = IniSet(n, "frame_rate", fps);
        if (!IniGet(n, "stream_budget", v) || v != sb) n = IniSet(n, "stream_budget", sb);
        if (!had || n != t) WriteBytes(OptionsIni(), n);
    }
    {
        std::string t, v;
        bool had = ReadBytes(ControlsIni(), t);
        bool custom = fabsf(S.mouseSens - 1.f) > 0.004f || S.invertY || S.wheelInvert || !S.vehicleAutoCenter ||
                      S.keyboardDriving || fabsf(S.adsSens - 1.f) > 0.004f || S.lmbMelee || S.flightMouse || S.puzzleDrag;
        if (!had && !custom) return;                  // larp's built-in defaults: nothing to write
        if (!had) {
            ReadBytes(Join(gRoot, L"controls.example.ini"), t);
            if (t.empty()) t = "; Mouse and keyboard settings for larp.exe\r\n";
        }
        std::string n = t;
        auto put = [&](const char* k, const std::string& val) { if (!IniGet(n, k, v) || v != val) n = IniSet(n, k, val); };
        put("sensitivity", FStr(S.mouseSens));
        put("invert_y", S.invertY ? "1" : "0");
        put("wheel_invert", S.wheelInvert ? "1" : "0");
        put("vehicle_auto_center", S.vehicleAutoCenter ? "1" : "0");
        auto putNew = [&](const char* k, const std::string& val, bool isDefault) {
            if (IniGet(n, k, v)) { if (v != val) n = IniSet(n, k, val); }
            else if (!isDefault) n = IniSet(n, k, val);
        };
        putNew("keyboard_driving", S.keyboardDriving ? "1" : "0", !S.keyboardDriving);
        putNew("ads_sensitivity", FStr(S.adsSens), fabsf(S.adsSens - 1.f) <= 0.004f);
        putNew("lmb_melee", S.lmbMelee ? "1" : "0", !S.lmbMelee);
        putNew("flight_mouse", S.flightMouse ? "1" : "0", !S.flightMouse);
        if (S.puzzleDrag) {
            if (!IniGet(n, "left_stick_drag", v)) n = IniSet(n, "left_stick_drag", "MOUSE4");
            if (!IniGet(n, "right_stick_drag", v)) n = IniSet(n, "right_stick_drag", "MOUSE5");
        } else {
            n = IniUnset(n, "left_stick_drag");
            n = IniUnset(n, "right_stick_drag");
        }
        if (!had || n != t) WriteBytes(ControlsIni(), n);
    }
}

// ---- the game's own settings.ini (data\<title id>\settings.ini): exactly what the
// F10 menu in the game writes. Each option keeps "default" as larp's own choice.
struct GOpt { const char* key; const wchar_t* name; const wchar_t* note; const wchar_t* tip; const char* vals; const wchar_t* labs; float w; };
enum {
    G_RES, G_UPS, G_UPMODE, G_SHARP, G_FG, G_FGEN, G_REFLEX, G_EXPO, G_MBLUR, G_TEXDET, G_HUDSCALE, G_HUDPLACE,
    G_LANG, G_FP, G_CVV, G_KEEPPIPE, G_Q0
};
#define QV "default|low|medium|high|ultra"
#define QL L"Default|Low|Medium|High|Ultra"
static const GOpt kG[] = {
    { "resolution", L"Output size", L"The size the game draws at. Default is the console's own",
      L"The size of the game's window and picture. Default is the console's own: 4K as a Series X, 1080p as a Series S.\n"
      L"larp's docs warn other sizes can crash the game right at start - if that happens, set this back to Default.\n"
      L"Takes effect the next time the game starts.",
      "default|3840x2160|3440x1440|2560x1440|1920x1080|1664x936|1280x720", L"Default|4K|3440x1440|1440p|1080p|936p|720p", 600.f },
    { "upscaler", L"Upscaler", L"What sharpens the picture up to full size",
      L"DLSS (NVIDIA RTX) or FSR (any card) give a sharper picture than the game's own upscaler. DittoSR needs its own folder in bin. Off uses the game's own.",
      "default|off|dlss|fsr|dittosr", L"Default|Off|DLSS|FSR|DittoSR", 440.f },
    { "upscaler_mode", L"Upscaler quality", L"Lower means faster but softer",
      L"How big the picture is drawn before upscaling. Native draws at full size (best, slowest); Quality is a good balance; Performance and Ultra performance are fastest.",
      "default|native|ultra quality|quality|balanced|performance|ultra performance", L"Default|Native|Ultra Q|Quality|Balanced|Perf|Ultra P", 600.f },
    { "upscaler_sharpening", L"Sharpening", L"Extra sharpening on the upscaled picture",
      L"Sharpening after DLSS or FSR. A little (0.2 to 0.4) helps; too much looks crunchy.",
      "default|off|0.2|0.4|0.6|0.8|1", L"Default|Off|0.2|0.4|0.6|0.8|1.0", 460.f },
    { "frame_generation", L"Frame generation", L"Adds generated frames between real ones",
      L"Makes motion look smoother by adding frames between the game's own. Needs DLSS, FSR or DittoSR as the upscaler. Adds a little input delay.",
      "default|off|2x|3x|4x", L"Default|Off|2x|3x|4x", 380.f },
    { "frame_generator", L"Frame generator", L"Which technology makes the extra frames",
      L"DLSS frame generation needs an RTX 40 card or newer (or the unlocker on RTX 30). FSR works on any card. MVFG is larp's own and works on any card, up to 4x.",
      "default|dlss|fsr|mvfg|ditto", L"Default|DLSS|FSR|MVFG|DittoSR", 440.f },
    { "reflex", L"NVIDIA Reflex", L"Lower input delay on NVIDIA cards",
      L"Makes the controls respond sooner. Boost also keeps the card at full clock speed.",
      "default|off|on|boost", L"Default|Off|On|Boost", 340.f },
    { "exposure", L"Brightness", L"Exposure in camera stops - 0 is the game's own look",
      L"Makes the whole picture brighter or darker.",
      "default|-1.0|-0.5|-0.25|0.0|+0.25|+0.5|+1.0", L"Default|-1|-0.5|-0.25|0|+0.25|+0.5|+1", 560.f },
    { "motion_blur", L"Motion blur", L"",
      L"Blur when the camera moves fast.", "default|off|on", L"Default|Off|On", 300.f },
    { "texture_detail", L"Texture detail", L"Lower it if video memory runs out",
      L"Full is the sharpest. One or two levels down saves a lot of video memory on 6 to 8 GB cards.",
      "default|full|1 level down|2 levels down", L"Default|Full|1 down|2 down", 380.f },
    { "hud_scale", L"Radar size", L"Experimental",
      L"Size of the radar in the bottom left corner.", "default|50%|75%|100%|125%|150%", L"Default|50%|75%|100%|125%|150%", 480.f },
    { "hud_placement", L"HUD placement", L"Screen edges suits ultrawide monitors",
      L"Centered keeps the HUD in a 16:9 area; screen edges pushes it to the corners of a wide screen.",
      "default|centered|screen edges", L"Default|Centered|Screen edges", 380.f },
    { "language", L"Language", L"Menus, larp's F10 menu and overlay",
      L"EN English, DE German, FR French, ES Spanish, PL Polish, PT Portuguese (Brazil), TR Turkish, CN Chinese (simplified), TW Chinese (traditional). Auto follows Windows.",
      "default|en|de|fr|es|pl|pt-BR|tr|zh-CN|zh-TW", L"Auto|EN|DE|FR|ES|PL|PT|TR|CN|TW", 480.f },
    { "first_person", L"First-person view", L"F7 switches in game",
      L"Starts in first-person view. F7 switches any time in game.", "default|off|on", L"Default|Off|On", 300.f },
    { "nvapi_cvv", L"CPU-visible video memory", L"NVIDIA: RTX 20, or Windows 10 on RTX 30/40/50",
      L"For NVIDIA cards with Resizable BAR when Windows lacks GPU upload heaps (RTX 20, or Windows 10 / before 24H2). Leave on Default otherwise. Next start.",
      "default|off|on", L"Default|Off|On", 300.f },
    { "keep_graphics_pipelines", L"Keep shaders in RAM", L"Only for PCs with 64 GB of RAM or more",
      L"Keeps the built shaders in system memory, for fewer hitches. larp says: only on PCs with 64 GB or more of RAM. Next start. (larp 1.1.12+)",
      "default|off|on", L"Default|Off|On", 300.f },
    { "texture_quality", L"Textures", L"", L"Quality of surface textures.", QV, QL, 440.f },
    { "directional_shadow_quality", L"Sun shadows", L"", L"Quality of shadows from the sun.", QV, QL, 440.f },
    { "local_shadow_quality", L"Light shadows", L"", L"Quality of shadows from lamps and headlights.", QV, QL, 440.f },
    { "global_illumination_quality", L"Global illumination", L"", L"How light bounces around the world. Heavy on the GPU.", QV, QL, 440.f },
    { "reflection_quality", L"Reflections", L"", L"Quality of reflections on cars, glass and wet roads.", QV, QL, 440.f },
    { "lighting_quality", L"Lighting", L"", L"Quality of lights.", QV, QL, 440.f },
    { "volumetrics_quality", L"Fog and clouds", L"", L"Quality of fog, haze and clouds. Heavy on the GPU.", QV, QL, 440.f },
    { "water_quality", L"Water", L"", L"Quality of the sea and pools.", QV, QL, 440.f },
    { "particle_quality", L"Particles", L"", L"Quality of smoke, sparks and explosions.", QV, QL, 440.f },
    { "tree_quality", L"Trees", L"", L"Quality of trees and plants.", QV, QL, 440.f },
};
static const int kGCount = (int)(sizeof kG / sizeof kG[0]);
struct GState { std::vector<std::string> vals; std::vector<std::wstring> labs; std::vector<const wchar_t*> labp; int idx = 0; };
static std::vector<GState> gG;
static bool gGameIniThere = false;

static void GInit() {
    if (!gG.empty()) return;
    gG.resize(kGCount);
    for (int i = 0; i < kGCount; i++) {
        std::string v = kG[i].vals; size_t a = 0;
        while (true) { size_t b = v.find('|', a); gG[i].vals.push_back(v.substr(a, b == std::string::npos ? std::string::npos : b - a)); if (b == std::string::npos) break; a = b + 1; }
        std::wstring l = kG[i].labs; a = 0;
        while (true) { size_t b = l.find(L'|', a); gG[i].labs.push_back(l.substr(a, b == std::wstring::npos ? std::wstring::npos : b - a)); if (b == std::wstring::npos) break; a = b + 1; }
        gG[i].labs.resize(gG[i].vals.size());
        for (auto& s2 : gG[i].labs) gG[i].labp.push_back(s2.c_str());
    }
}
static std::wstring GameIni() {
    return Join(Join(DataDir(), gTitleId.empty() ? std::wstring(L"7952987A") : gTitleId), L"settings.ini");
}
static void LoadGameIni() {
    GInit();
    std::string t;
    gGameIniThere = !gRoot.empty() && ReadBytes(GameIni(), t);
    for (int i = 0; i < kGCount; i++) {
        gG[i].idx = 0;
        std::string v;
        if (gGameIniThere && IniGet(t, kG[i].key, v))
            for (size_t k = 0; k < gG[i].vals.size(); k++) if (LowerTrim(gG[i].vals[k]) == v) { gG[i].idx = (int)k; break; }
    }
}
static std::string GetGameKey(const char* key) {
    std::string t, v;
    if (!gRoot.empty() && ReadBytes(GameIni(), t) && IniGet(t, key, v)) return v;
    return "default";
}
static void SetGameKey(const char* key, const std::string& val) {
    if (gRoot.empty()) return;
    std::string t;
    if (!ReadBytes(GameIni(), t))
        t = "; The compatibility layer's settings for this title. The menu over the game (F10) shows the same options.\r\n\r\n";
    std::string n = IniSet(t, key, val);
    if (n != t) { EnsureDir(DataDir()); EnsureDir(ParentOf(GameIni())); WriteBytes(GameIni(), n); gGameIniThere = true; }
}
static void SetGameOpt(int i, int idx) {
    if (gRoot.empty()) return;
    GInit();
    idx = Clampi(idx, 0, (int)gG[i].vals.size() - 1);
    gG[i].idx = idx;
    std::string t;
    if (!ReadBytes(GameIni(), t))
        t = "; The compatibility layer's settings for this title. The menu over the game (F10) shows the same options.\r\n\r\n";
    std::string n = IniSet(t, kG[i].key, gG[i].vals[idx]);
    if (n != t) { EnsureDir(DataDir()); EnsureDir(ParentOf(GameIni())); WriteBytes(GameIni(), n); gGameIniThere = true; }
}

// ================================================================== finding larp and the game
// Both are looked for, and both are remembered: the launcher can sit anywhere
// and still find bin\larp.exe and game_scarlett_master.exe on its own. Known
// places are checked at once; anything still missing is swept for on a worker
// thread, so the window opens immediately and stays smooth while it looks.
static bool IsGameFolder(const std::wstring& d) { return FileThere(Join(d, L"game_scarlett_master.exe")); }

// Works with every larp layout: Larp\bin\larp.exe (all current releases, NVIDIA
// and AMD alike) or a bare larp.exe in a folder of its own.
static bool LarpIn(const std::wstring& d, std::wstring& root, std::wstring& exe) {
    std::wstring e = Join(d, L"bin\\larp.exe");
    if (FileThere(e)) { root = d; exe = e; return true; }
    e = Join(d, L"larp.exe");
    if (FileThere(e)) {
        size_t s = d.find_last_of(L"\\/");
        std::wstring nm = s == std::wstring::npos ? d : d.substr(s + 1);
        root = (_wcsicmp(nm.c_str(), L"bin") == 0) ? ParentOf(d) : d;
        exe = e;
        return true;
    }
    return false;
}

static CRITICAL_SECTION gScanCS;
static std::wstring gScanGame, gScanRoot, gScanLarpExe;   // guarded by gScanCS
static std::wstring gScanWhere;                           // guarded by gScanCS
static volatile LONG gScanStop = 0;
static volatile LONG gScanBusy = 0;
static volatile LONG gScanFinished = 0;
static volatile LONG gWantGame = 0, gWantLarp = 0;
static HANDLE gScanThread = nullptr;
static bool  gScanAddedAny = false;   // this sweep found something new

static void ScanNote(const std::wstring& where) {
    EnterCriticalSection(&gScanCS);
    gScanWhere = where;
    LeaveCriticalSection(&gScanCS);
}
static bool ScanDone() {
    EnterCriticalSection(&gScanCS);
    bool done = (!gWantGame || !gScanGame.empty()) && (!gWantLarp || !gScanRoot.empty());
    LeaveCriticalSection(&gScanCS);
    return done;
}
// Folders nothing is ever installed in, and which are slow to walk.
static bool SkipFolder(const std::wstring& name) {
    static const wchar_t* skip[] = { L"Windows", L"$Recycle.Bin", L"System Volume Information",
        L"ProgramData", L"AppData", L"WinSxS", L"Recovery", L"PerfLogs", L"OneDriveTemp",
        L"$WinREAgent", L"Config.Msi", L"node_modules", L".git", L"$SysReset", L"Intel", L"AMD",
        L"NVIDIA", L"MSOCache", L"Windows.old", L"__pycache__", L"site-packages" };
    for (auto* k : skip) if (_wcsicmp(k, name.c_str()) == 0) return true;
    return name.size() && (name[0] == L'.' || name[0] == L'$');
}
static bool ScanDir(const std::wstring& dir, int depth) {
    if (gScanStop) return false;
    if (gWantGame && IsGameFolder(dir)) {
        EnterCriticalSection(&gScanCS);
        if (gScanGame.empty()) gScanGame = dir;
        LeaveCriticalSection(&gScanCS);
    }
    if (gWantLarp) {
        std::wstring r, e;
        if (LarpIn(dir, r, e)) {
            EnterCriticalSection(&gScanCS);
            if (gScanRoot.empty()) { gScanRoot = r; gScanLarpExe = e; }
            LeaveCriticalSection(&gScanCS);
        }
    }
    if (ScanDone()) return true;
    if (depth <= 0) return false;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileExW(Join(dir, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchLimitToDirectories, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool got = false;
    do {
        if (gScanStop) break;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;   // no junction loops
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L".." || SkipFolder(n)) continue;
        std::wstring sub = Join(dir, n);
        if (depth >= 3) ScanNote(sub);
        if (ScanDir(sub, depth - 1)) { got = true; break; }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return got;
}

static DWORD WINAPI ScanProc(LPVOID) {
    std::vector<std::pair<std::wstring, int>> seeds;
    // likeliest first: where the launcher itself lives, then the user's folders
    wchar_t me[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, me, MAX_PATH);
    std::wstring d = ParentOf(me);
    for (int up = 0; up < 4 && !d.empty(); up++) { seeds.push_back({ d, up == 0 ? 3 : 2 }); d = ParentOf(d); }
    wchar_t prof[MAX_PATH] = L"";
    if (GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH) && prof[0])
        for (auto* nm : { L"Downloads", L"Desktop", L"Documents", L"Games" }) seeds.push_back({ Join(prof, nm), 5 });
    DWORD mask = GetLogicalDrives();
    static const wchar_t* named[] = { L"Games", L"XboxGames", L"Xbox Games", L"GTA6", L"GTA 6", L"GTAVI",
        L"Rockstar Games", L"Larp", L"SteamLibrary\\steamapps\\common" };
    std::vector<std::wstring> roots;
    for (int i = 0; i < 26; i++) {
        if (!(mask & (1u << i))) continue;
        wchar_t root[8]; swprintf(root, 8, L"%c:\\", (wchar_t)(L'A' + i));
        if (GetDriveTypeW(root) != DRIVE_FIXED) continue;
        roots.push_back(root);
        for (auto* nm : named) seeds.push_back({ Join(root, nm), 4 });
    }
    for (auto& r : roots) seeds.push_back({ r, 5 });              // last: the whole drive

    for (auto& sd : seeds) {
        if (gScanStop || ScanDone()) break;
        if (!DirThere(sd.first)) continue;
        ScanNote(sd.first);
        if (ScanDir(sd.first, sd.second)) break;
    }
    ScanNote(L"");
    InterlockedExchange(&gScanFinished, 1);
    InterlockedExchange(&gScanBusy, 0);
    return 0;
}
static void StartDeepScan(bool wantGame, bool wantLarp) {
    if (gScanBusy || (!wantGame && !wantLarp)) return;
    if (gScanThread) { CloseHandle(gScanThread); gScanThread = nullptr; }
    EnterCriticalSection(&gScanCS);
    gScanGame.clear(); gScanRoot.clear(); gScanLarpExe.clear(); gScanWhere.clear();
    LeaveCriticalSection(&gScanCS);
    gScanAddedAny = false;
    InterlockedExchange(&gWantGame, wantGame ? 1 : 0);
    InterlockedExchange(&gWantLarp, wantLarp ? 1 : 0);
    InterlockedExchange(&gScanStop, 0);
    InterlockedExchange(&gScanFinished, 0);
    InterlockedExchange(&gScanBusy, 1);
    gScanThread = CreateThread(nullptr, 0, ScanProc, nullptr, 0, nullptr);
    if (!gScanThread) InterlockedExchange(&gScanBusy, 0);
}
static void StartDeepScan() {                                   // the button: look again for both
    StartDeepScan(true, true);
}
static void StopDeepScan() { InterlockedExchange(&gScanStop, 1); }



// ================================================================== graphics card
// Read from the driver's registry key: WMI's AdapterRAM is a 32-bit field and
// reports nonsense for anything above 4 GB.
struct GpuInfo { std::wstring name = L"Unknown"; int vramGB = 0; int vendor = 0; };  // vendor 0 ?, 1 NVIDIA, 2 AMD, 3 Intel
static GpuInfo gGpu;

static void DetectGpu() {
    HKEY root;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
        L"SYSTEM\\CurrentControlSet\\Control\\Class\\{4d36e968-e325-11ce-bfc1-08002be10318}",
        0, KEY_READ, &root) != ERROR_SUCCESS) return;

    int bestScore = -1;
    for (DWORD i = 0; i < 32; i++) {
        wchar_t sub[16]; swprintf(sub, 16, L"%04u", i);
        HKEY k;
        if (RegOpenKeyExW(root, sub, 0, KEY_READ, &k) != ERROR_SUCCESS) continue;

        wchar_t desc[256] = L""; DWORD cb = sizeof(desc), type = 0;
        if (RegQueryValueExW(k, L"DriverDesc", nullptr, &type, (LPBYTE)desc, &cb) == ERROR_SUCCESS && desc[0]) {
            std::wstring n = desc;
            bool junk = n.find(L"Microsoft Basic") != std::wstring::npos
                || n.find(L"Remote Display") != std::wstring::npos
                || n.find(L"Virtual") != std::wstring::npos;
            if (!junk) {
                unsigned long long bytes = 0; cb = sizeof(bytes); type = 0;
                RegQueryValueExW(k, L"HardwareInformation.qwMemorySize", nullptr, &type, (LPBYTE)&bytes, &cb);
                int gb = (int)llround((double)bytes / (1024.0 * 1024.0 * 1024.0));

                int vend = 0;
                if (n.find(L"NVIDIA") != std::wstring::npos || n.find(L"GeForce") != std::wstring::npos ||
                    n.find(L"RTX") != std::wstring::npos || n.find(L"GTX") != std::wstring::npos) vend = 1;
                else if (n.find(L"Radeon") != std::wstring::npos || n.find(L"AMD") != std::wstring::npos) vend = 2;
                else if (n.find(L"Intel") != std::wstring::npos || n.find(L"Arc") != std::wstring::npos) vend = 3;

                int score = gb + ((vend == 1 || vend == 2) ? 1000 : 0);
                if (score > bestScore) { bestScore = score; gGpu.name = n; gGpu.vramGB = gb; gGpu.vendor = vend; }
            }
        }
        RegCloseKey(k);
    }
    RegCloseKey(root);
}
// larp's README: Series S is the one for 6-12 GB cards.
static const wchar_t* AutoConsole() { return gGpu.vramGB > 12 ? L"series-x" : L"series-s"; }
static const wchar_t* ChosenConsole() {
    return S.preset == 1 ? L"series-s" : S.preset == 2 ? L"series-x" : AutoConsole();
}

// ================================================================== larp's own build line
// BUILD.txt: "larp v1.1.6 [Windows NVIDIA / Stable] - main c048b3a". Older packages may not have it.
static std::wstring gLarpBuild, gLarpVer, gLarpBuildRoot;
static void ReadLarpBuild() {
    if (gLarpBuildRoot == gRoot) return;
    gLarpBuildRoot = gRoot; gLarpBuild.clear(); gLarpVer.clear();
    if (gRoot.empty()) return;
    HANDLE f = CreateFileW(Join(gRoot, L"BUILD.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    char b[256] = {}; DWORD rd = 0; ReadFile(f, b, sizeof b - 1, &rd, nullptr); CloseHandle(f);
    std::wstring w;
    for (DWORD i = 0; i < rd && b[i] != '\r' && b[i] != '\n'; i++) w.push_back(b[i] >= 32 && b[i] < 127 ? (wchar_t)b[i] : L' ');
    gLarpBuild = TrimWS(w);
    size_t v = gLarpBuild.find(L" v");
    if (v != std::wstring::npos) {
        size_t e = gLarpBuild.find(L' ', v + 2);
        gLarpVer = gLarpBuild.substr(v + 2, (e == std::wstring::npos ? gLarpBuild.size() : e) - (v + 2));
        if (gLarpVer.size() > 12) gLarpVer.clear();
    }
}

// ================================================================== preflight
static std::vector<std::wstring> gProblems;    // stop: cannot start the game
static std::vector<std::wstring> gNotes;       // worth saying, but not fatal

static void Preflight() {
    gProblems.clear();
    gNotes.clear();
    // Only the two things larp cannot run without. Everything else (shader-replace,
    // dlss, fsr) is optional and differs between larp versions and builds.
    if (!FileThere(LarpExe()))
        gProblems.push_back(gScanBusy ? L"Looking for larp..." : L"larp.exe not found. Press Scan, or pick the Larp folder on the Fixes tab.");
    if (gGameDir.empty() || !FileThere(GameExe()))
        gProblems.push_back(gScanBusy ? L"Looking for the game..." : L"Game not found. Press Scan, or use Add Game.");
    ReadLarpBuild();
    bool nvBuild = gLarpBuild.find(L"NVIDIA") != std::wstring::npos, amdBuild = gLarpBuild.find(L"AMD") != std::wstring::npos;
    if (gGpu.vendor == 2 && nvBuild)
        gNotes.push_back(L"This is larp's NVIDIA package, and your card is a Radeon. If the game crashes, download larp's AMD package and point the launcher at it.");
    else if (gGpu.vendor == 1 && amdBuild)
        gNotes.push_back(L"This is larp's AMD package, and your card is NVIDIA. If the game crashes, download larp's NVIDIA package and point the launcher at it.");
    else if (gGpu.vendor == 2 && !amdBuild)
        gNotes.push_back(L"Radeon card: larp ships a separate AMD build. Make sure larp.exe came from the AMD release.");
}
static bool CanPlay() { return gProblems.empty(); }
static bool CanPlayForReal() { return gProblems.empty(); }

// ================================================================== exit codes
static std::wstring ExplainExit(long code) {
    switch (code) {
    case -2005270523L:
        if (gGpu.vendor == 1)
            return L"The graphics driver reset itself (0x887A0005).\n\nFix: open the Fixes tab and run the NVIDIA shader heap fix, then try again.";
        return L"The graphics driver reset itself (0x887A0005).\n\nFix: set the console profile to Series S on the Game tab, rebuild the shader cache from the Fixes tab, then try again.";
    case -1073741819L:
        return L"The shader compiler crashed (0xC0000005).\n\nFix: rebuild the shader cache from the Fixes tab. On a Radeon RX 9060 or 9070, also check you are running the AMD build of larp.exe and not the normal one.";
    case -1073740791L:
        return L"Windows ran the game on the wrong graphics chip.\n\nFix: Windows Settings, System, Display, Graphics. Add desktop app, pick bin\\larp.exe, set it to High Performance.";
    case -2147483645L:
        return L"Game data is missing, or an unsupported resolution was forced.\n\nFix: check the game folder is complete - data\\ttdb\\graphics\\ttdb_graphics.ttpf should be about 34 MB. If you changed Output size on the Graphics tab, set it back to Default - larp's docs say other sizes can crash at start.";
    default: {
        wchar_t b[256];
        swprintf(b, 256, L"The game stopped with code %ld (0x%08lX).\n\nOpen log (Library or Fixes tab) shows what larp printed.", code, (unsigned long)code);
        return b;
    }
    }
}

// ================================================================== launching
static HANDLE gProc = nullptr;        // the running game, or null
static HANDLE gProcLog = nullptr;
static std::wstring gLastLog;
static std::wstring gMessage;         // what the status card shows
static int  gMessageKind = 0;
// A toast says out loud what just happened, so nobody keeps scanning or adding
// something that is already there.
static std::wstring gToast;
static float gToastT = 99.f;          // seconds since it appeared
static int   gToastKind = 0;          // 1 done, 2 problem
static float gAddedPulse = 0.f;       // the game tile pops when something is added
static void Toast(const std::wstring& t, int kind) {
    gToast = t; gToastT = 0.f; gToastKind = kind;
    if (kind == 1) gAddedPulse = 1.f;
}         // 0 info, 1 good, 2 warning

static void SetEnvI(const wchar_t* k, long long v) { SetEnvironmentVariableW(k, IntStr(v).c_str()); }
static void SetEnvS(const wchar_t* k, const std::wstring& v) { SetEnvironmentVariableW(k, v.c_str()); }

// launch.ps1 starts from a clean slate: every LARP_* the shell had is removed first.
static void WipeLarpEnv() {
    std::vector<std::wstring> names;
    LPWCH env = GetEnvironmentStringsW();
    for (LPWCH p = env; p && *p; p += wcslen(p) + 1) {
        if (_wcsnicmp(p, L"LARP_", 5) != 0) continue;
        const wchar_t* eq = wcschr(p + 1, L'=');
        if (eq) names.emplace_back(p, (size_t)(eq - p));
    }
    if (env) FreeEnvironmentStringsW(env);
    for (auto& n : names) SetEnvironmentVariableW(n.c_str(), nullptr);
}

static void ApplyEnvironment() {
    WipeLarpEnv();
    // ---- exactly the lines bin\launch.ps1 sets, in the same order
    SetEnvS(L"LARP_CACHE_DIR", CacheDir());
    SetEnvS(L"LARP_DATA_DIR", DataDir());
    SetEnvS(L"LARP_FRAME_RATE", kFps[Clampi(S.frameRate, 0, 2)]);
    SetEnvS(L"LARP_DLSS_PATH", Join(LarpBin(), L"dlss"));
    SetEnvS(L"LARP_FSR_PATH", Join(LarpBin(), L"fsr"));
    SetEnvS(L"LARP_DS_TRIGGERS", S.dsTriggers ? L"1" : L"0");
    SetEnvS(L"LARP_PROMPTS", L"auto");
    SetEnvS(L"LARP_TRAINER", S.trainer ? L"1" : L"0");

    // ---- past this point, only what the player changed from larp's defaults, and
    // only switches larp's docs list. Anything the game's own settings.ini holds
    // (resolution, upscaler, language, exposure, first person...) is written there
    // instead, so the F10 menu in the game can still change it.
    if (S.controls == 1) { SetEnvS(L"LARP_CONTROLS", L"mnk"); SetEnvS(L"LARP_PROMPTS", L"keys"); }
    else if (S.controls == 2) { SetEnvS(L"LARP_CONTROLS", L"pad"); SetEnvS(L"LARP_PROMPTS", L"xbox"); }
    else if (S.controls == 3) { SetEnvS(L"LARP_CONTROLS", L"pad"); SetEnvS(L"LARP_PROMPTS", L"playstation"); }
    bool mouse = S.controls <= 1;
    if (mouse) {
        if (S.directMouse) {
            SetEnvS(L"LARP_MOUSE_CAMERA", L"direct");
            if (fabsf(S.mouseCamSens - 0.0015f) > 1e-5f)
                { wchar_t b[32]; swprintf(b, 32, L"%.4f", S.mouseCamSens); SetEnvS(L"LARP_MOUSE_CAMERA_SENS", b); }
        }
        if (!S.mapMouse) SetEnvI(L"LARP_MAP_MOUSE", 0);
    }
    if (S.controls == 0 || S.controls == 3) {
        if (S.dsRumble) SetEnvI(L"LARP_DS_TRIGGER_RUMBLE", 1);
        if (S.dsLightbar > 0) {
            static const wchar_t* lb[] = { L"", L"off", L"FF0000", L"00FF00", L"8000FF", L"FFFFFF" };
            SetEnvS(L"LARP_DS_LIGHTBAR", lb[Clampi(S.dsLightbar, 0, 5)]);
        }
    }

    static const wchar_t* modes[] = { L"windowed", L"borderless", L"fullscreen" };
    if (S.displayMode > 0) SetEnvS(L"LARP_DISPLAY_MODE", modes[Clampi(S.displayMode, 0, 2)]);
    if (S.displayMode == 2 && S.refresh >= 24) SetEnvI(L"LARP_DISPLAY_REFRESH", S.refresh);
    if (S.darkTitle == 1) SetEnvI(L"LARP_DARK_TITLE", 1);
    else if (S.darkTitle == 2) SetEnvI(L"LARP_DARK_TITLE", 0);
    if (S.hdr) {
        SetEnvI(L"LARP_HDR", 1);
        if (S.paperWhite != 150) SetEnvI(L"LARP_HDR_PAPER_WHITE", S.paperWhite);
        if (S.hdrMaxNits >= 200) SetEnvI(L"LARP_HDR_MAX_NITS", S.hdrMaxNits);
    }
    if (S.mfgUnlocker) SetEnvI(L"LARP_MFG_UNLOCKER", 1);
    if (!S.fgHudless) SetEnvI(L"LARP_FG_HUDLESS", 0);
    if (S.noMods) SetEnvI(L"LARP_NO_MODS", 1);
    if (S.noAdvisor) SetEnvI(L"LARP_NO_ADVISOR", 1);
    if (S.amdGlassPrepass) SetEnvI(L"LARP_AMD_GLASS_PREPASS", 1);
    static const wchar_t* pre[] = { L"", L"low", L"medium", L"high", L"max" };
    if (S.preloadThreads > 0) SetEnvS(L"LARP_PRELOAD_THREADS", pre[Clampi(S.preloadThreads, 0, 4)]);
    if (S.dstorageWorkers > 0) SetEnvI(L"LARP_DSTORAGE_WORKERS", S.dstorageWorkers);
    if (S.dstorageStaging != 32) SetEnvI(L"LARP_DSTORAGE_STAGING_MB", S.dstorageStaging);
    if (S.pipelineWaitMs > 0) SetEnvI(L"LARP_PIPELINE_WAIT_MS", S.pipelineWaitMs);
    if (S.d3d12Debug) SetEnvI(L"LARP_D3D12_DEBUG", 1);
    static const int mips[4] = { 0, 256, 512, 1024 };
    if (S.keptMips > 0) SetEnvI(L"LARP_KEPT_MIPS_MB", mips[Clampi(S.keptMips, 0, 3)]);
}

static std::wstring StampName(const wchar_t* prefix) {
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t b[128];
    swprintf(b, 128, L"%s-%04u%02u%02u-%02u%02u%02u.log", prefix, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}

// The same command line launch.ps1 builds:
//   larp.exe run "<game>" --execute [--console series-s] [--stream-budget N] -- [-skipToIIS]
static std::wstring PlayArgs() {
    std::wstring a = L"run \"" + GameExe() + L"\" --execute";
    if (wcscmp(ChosenConsole(), L"series-s") == 0) a += L" --console series-s";
    if (S.streamBudget > 0) a += L" --stream-budget " + IntStr(S.streamBudget);
    a += L" --";
    if (S.skipIntro) a += L" -skipToIIS";
    return a;
}

static float  gPlayT0 = 0.f;          // gTime when Play was pressed
static float  gPlayPoll = 0.f;
static DWORD  gPlayPid = 0;
static bool   gPlayWindow = false;    // the game has a window on screen
static unsigned long long gPlayOfs = 0;
static std::wstring gPlayLine;        // the last line larp wrote
static bool   gNvHeapHint = false;    // larp's advisor said the NVIDIA shader heap is at its default
static float  gStopArm = -99.f;       // Stop asks for a second click
static bool   gStopped = false;

static std::wstring PlayLog() { return Join(LogDir(), L"play.log"); }

static bool StartGame() {
    const bool precompile = false;
    if (gProc) return false;
    Preflight();
    if (!CanPlay()) { gMessage = L"Sort out the items above first."; gMessageKind = 2; return false; }

    SaveSettings(); SaveGameDir(); SyncLarpFiles();
    EnsureDir(CacheDir()); EnsureDir(DataDir()); EnsureDir(LogDir());
    ApplyEnvironment();

    // logs\play.log, written anew each launch like larp's own launcher; the last one is kept beside it.
    gLastLog = PlayLog();
    if (FileThere(gLastLog)) MoveFileExW(gLastLog.c_str(), Join(LogDir(), L"play.prev.log").c_str(), MOVEFILE_REPLACE_EXISTING);
    SECURITY_ATTRIBUTES sa{}; sa.nLength = sizeof sa; sa.bInheritHandle = TRUE;
    gProcLog = CreateFileW(gLastLog.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (gProcLog == INVALID_HANDLE_VALUE) gProcLog = nullptr;

    std::wstring cmd = L"\"" + LarpExe() + L"\" " + PlayArgs();
    STARTUPINFOW si{}; si.cb = sizeof si;
    if (gProcLog) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = gProcLog;
        si.hStdError = gProcLog;
        si.hStdInput = nullptr;
    }
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end()); buf.push_back(L'\0');
    // working folder is the Larp folder, as launch.ps1's Set-Location $here
    BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, gProcLog ? TRUE : FALSE,
        CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, nullptr, gRoot.c_str(), &si, &pi);
    WipeLarpEnv();                                   // the launcher itself keeps none of them
    if (!ok) {
        DWORD e = GetLastError();
        if (gProcLog) { CloseHandle(gProcLog); gProcLog = nullptr; }
        wchar_t b[256]; swprintf(b, 256, L"Could not start larp.exe (Windows error %lu). Antivirus may have blocked it.", e);
        gMessage = b; gMessageKind = 2;
        Toast(L"larp.exe would not start", 2);
        return false;
    }
    CloseHandle(pi.hThread);
    gProc = pi.hProcess; gPlayPid = pi.dwProcessId;
    gPlayT0 = gTime; gPlayPoll = 0.f; gPlayWindow = false; gPlayOfs = 0; gPlayLine.clear();
    gNvHeapHint = false; gStopArm = -99.f; gStopped = false;
    gMessage = precompile ? L"Building every shader ahead of time. This takes a while - the game closes when it is done."
                          : L"Starting. The first launch builds shaders for a few minutes before the picture appears.";
    gMessageKind = 0;
    Toast(precompile ? L"Building shaders" : L"Launching Grand Theft Auto VI", 1);
    return true;
}

static BOOL CALLBACK FindGameWnd(HWND h, LPARAM) {
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid == gPlayPid && IsWindowVisible(h) && GetWindow(h, GW_OWNER) == nullptr) { gPlayWindow = true; return FALSE; }
    return TRUE;
}

// Reads whatever larp has added to play.log since the last look.
static void ReadPlayLog() {
    HANDLE f = CreateFileW(PlayLog().c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER sz{}; GetFileSizeEx(f, &sz);
    unsigned long long size = (unsigned long long)sz.QuadPart;
    if (size > gPlayOfs) {
        unsigned long long from = (size - gPlayOfs > 65536) ? size - 65536 : gPlayOfs;
        LARGE_INTEGER li; li.QuadPart = (LONGLONG)from;
        SetFilePointerEx(f, li, nullptr, FILE_BEGIN);
        std::string chunk((size_t)(size - from), '\0');
        DWORD rd = 0;
        if (ReadFile(f, &chunk[0], (DWORD)chunk.size(), &rd, nullptr)) {
            chunk.resize(rd);
            gPlayOfs = from + rd;
            if (chunk.find("shader heap is at default") != std::string::npos) gNvHeapHint = true;
            // last complete, non-empty line
            size_t end = chunk.find_last_not_of("\r\n \t");
            if (end != std::string::npos) {
                size_t st = chunk.find_last_of('\n', end);
                std::string ln = chunk.substr(st == std::string::npos ? 0 : st + 1, end - (st == std::string::npos ? 0 : st + 1) + 1);
                std::wstring w;
                for (unsigned char c : ln) w.push_back(c >= 32 && c < 127 ? (wchar_t)c : L' ');
                if (w.size() > 96) w = w.substr(0, 94) + L"...";
                gPlayLine = TrimWS(w);
            }
        }
    }
    CloseHandle(f);
}

static std::wstring Elapsed() {
    int s = (int)(gTime - gPlayT0);
    wchar_t b[32]; swprintf(b, 32, L"%d:%02d", s / 60, s % 60);
    return b;
}

static void StopGame() {
    if (!gProc) return;
    gStopped = true;
    TerminateProcess(gProc, 1);
}

// Called once per frame: never blocks, so the window keeps animating.
static void PollGame() {
    if (!gProc) return;
    gPlayPoll -= gDt;
    bool done = WaitForSingleObject(gProc, 0) == WAIT_OBJECT_0;
    if (gPlayPoll <= 0.f || done) {
        gPlayPoll = 0.5f;
        ReadPlayLog();
        if (!gPlayWindow) EnumWindows(FindGameWnd, 0);
    }
    if (!done) return;
    DWORD code = 0; GetExitCodeProcess(gProc, &code);
    CloseHandle(gProc); gProc = nullptr; gPlayPid = 0;
    LoadGameIni();                                    // pick up anything changed in the F10 menu
    if (gProcLog) {                                   // the same closing line launch.ps1 prints
        SetFilePointer(gProcLog, 0, nullptr, FILE_END);
        char b[64]; int n = sprintf_s(b, "exit %ld\r\n", (long)code);
        DWORD wr = 0; WriteFile(gProcLog, b, (DWORD)n, &wr, nullptr);
        CloseHandle(gProcLog); gProcLog = nullptr;
    }
    long sc = (long)code;
    if (sc == 0) { gMessage = L"The game closed normally."; gMessageKind = 1; }
    else if (gStopped) { gMessage = L"Stopped."; gMessageKind = 0; }
    else {
        gMessage = ExplainExit(sc); gMessageKind = 2;
        if (gNvHeapHint && gGpu.vendor == 1)
            gMessage += L"\n\nlarp also warned that the NVIDIA shader heap is still at its default - run the NVIDIA fix on the Fixes tab.";
        Toast(L"The game stopped - see the message at the bottom", 2);
    }
}

// ---- the fix buttons
static void RunNvFix() {
    if (!FileThere(LarpExe())) { gMessage = L"bin\\larp.exe not found."; gMessageKind = 2; return; }
    int mb = gGpu.vramGB >= 12 ? 2048 : 1024;
    wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
    std::wstring cmdFile = Join(tmp, L"larp-nvfix.cmd");
    std::string body =
        "@echo off\r\ntitle Larp - NVIDIA shader heap fix\r\n";
    {
        char line[1024];
        int n = WideCharToMultiByte(CP_ACP, 0, LarpExe().c_str(), -1, nullptr, 0, nullptr, nullptr);
        std::string exeA(n > 0 ? n - 1 : 0, '\0');
        if (n > 0) WideCharToMultiByte(CP_ACP, 0, LarpExe().c_str(), -1, &exeA[0], n, nullptr, nullptr);
        sprintf_s(line, "\"%s\" nv-profile --mb %d\r\necho.\r\necho Current setting:\r\n\"%s\" nv-profile\r\necho.\r\necho Done - close this window and press PLAY.\r\npause\r\n",
            exeA.c_str(), mb, exeA.c_str());
        body += line;
    }
    HANDLE h = CreateFileW(cmdFile.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) { gMessage = L"Could not write the temporary fix script."; gMessageKind = 2; return; }
    DWORD wr = 0; WriteFile(h, body.data(), (DWORD)body.size(), &wr, nullptr); CloseHandle(h);

    SHELLEXECUTEINFOW ei{}; ei.cbSize = sizeof ei; ei.lpVerb = L"runas";
    ei.lpFile = cmdFile.c_str(); ei.nShow = SW_SHOWNORMAL; ei.fMask = SEE_MASK_NOASYNC;
    if (ShellExecuteExW(&ei)) { gMessage = L"Follow the window that opened, then press PLAY."; gMessageKind = 0; gNvHeapHint = false; }
    else { gMessage = L"The administrator prompt has to be allowed for this fix to work."; gMessageKind = 2; }
}

static void RebuildCache() {
    if (gProc) { gMessage = L"Close the game first."; gMessageKind = 2; return; }
    if (NukeDir(CacheDir())) {
        EnsureDir(CacheDir());
        gMessage = L"Shader cache cleared. The next launch takes a few extra minutes while it rebuilds. Your saves are untouched.";
        gMessageKind = 1;
    } else {
        gMessage = L"Could not delete the cache folder. Make sure the game is closed.";
        gMessageKind = 2;
    }
}

// Runs one of larp's own subcommands with the window hidden, output to a log.
static void RunTool(const std::wstring& args, const wchar_t* logPrefix, const wchar_t* done) {
    if (!FileThere(LarpExe())) { gMessage = L"bin\\larp.exe not found."; gMessageKind = 2; return; }
    EnsureDir(LogDir());
    ApplyEnvironment();
    std::wstring log = Join(LogDir(), StampName(logPrefix));
    SECURITY_ATTRIBUTES sa{}; sa.nLength = sizeof sa; sa.bInheritHandle = TRUE;
    HANDLE lf = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    std::wstring cmd = L"\"" + LarpExe() + L"\" " + args;
    STARTUPINFOW si{}; si.cb = sizeof si;
    si.dwFlags = STARTF_USESHOWWINDOW | (lf != INVALID_HANDLE_VALUE ? STARTF_USESTDHANDLES : 0);
    si.wShowWindow = SW_HIDE;
    if (lf != INVALID_HANDLE_VALUE) { si.hStdOutput = lf; si.hStdError = lf; }
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end()); buf.push_back(L'\0');
    BOOL ok = CreateProcessW(nullptr, buf.data(), nullptr, nullptr, lf != INVALID_HANDLE_VALUE,
        CREATE_UNICODE_ENVIRONMENT | CREATE_NO_WINDOW, nullptr, gRoot.c_str(), &si, &pi);
    WipeLarpEnv();
    if (ok) {
        WaitForSingleObject(pi.hProcess, 20000);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        gLastLog = log;
        gMessage = std::wstring(done) + L" Written to " + log;
        gMessageKind = 1;
    } else { gMessage = L"Could not start larp.exe."; gMessageKind = 2; }
    if (lf != INVALID_HANDLE_VALUE) CloseHandle(lf);
}

static void OpenFolder(const std::wstring& p) { EnsureDir(p); ShellExecuteW(nullptr, L"open", p.c_str(), nullptr, nullptr, SW_SHOWNORMAL); }

static void ZipLogs() {
    if (!FileThere(LarpExe())) return;
    std::wstring cmd = L"\"" + LarpExe() + L"\" zip-logs";
    STARTUPINFOW si{}; si.cb = sizeof si; si.dwFlags = STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end()); buf.push_back(L'\0');
    if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, gRoot.c_str(), &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 20000);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        gMessage = L"Log bundle written to the logs folder, with your Windows username stripped out.";
        gMessageKind = 1;
        Toast(L"Logs zipped - the folder is open", 1);
        OpenFolder(LogDir());
    }
}


// ---- a newer larp next to this one --------------------------------------------
// larp updates come as a new zip: extract it, then copy data\, cache\, game-dir.txt
// and your changed controls.ini / options.ini across (larp's own README). The
// launcher notices a newer package beside the current one and does that for you.
static std::wstring BuildLineOf(const std::wstring& root) {
    HANDLE f = CreateFileW(Join(root, L"BUILD.txt").c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return L"";
    char b[256] = {}; DWORD rd = 0; ReadFile(f, b, sizeof b - 1, &rd, nullptr); CloseHandle(f);
    std::wstring w;
    for (DWORD i = 0; i < rd && b[i] != '\r' && b[i] != '\n'; i++) w.push_back(b[i] >= 32 && b[i] < 127 ? (wchar_t)b[i] : L' ');
    return TrimWS(w);
}
static std::wstring VerOfLine(const std::wstring& line) {
    size_t v = line.find(L" v");
    if (v == std::wstring::npos) return L"";
    size_t e = line.find(L' ', v + 2);
    std::wstring s = line.substr(v + 2, (e == std::wstring::npos ? line.size() : e) - (v + 2));
    return s.size() > 12 ? L"" : s;
}
static long long VerKey(const std::wstring& v) {        // 1.1.7 -> 1001007
    long long k = 0; int parts = 0; long long cur = 0; bool any = false;
    for (wchar_t c : v + L".") {
        if (c >= L'0' && c <= L'9') { cur = cur * 10 + (c - L'0'); any = true; }
        else if (c == L'.') { if (!any) return -1; k = k * 1000 + cur; cur = 0; any = false; parts++; }
        else return -1;
    }
    while (parts++ < 3) k *= 1000;
    return k;
}
static std::wstring gNewRoot, gNewExe, gNewVer, gNewToasted;
static void FindNewerLarp() {
    gNewRoot.clear(); gNewExe.clear(); gNewVer.clear();
    if (gRoot.empty()) return;
    long long best = VerKey(VerOfLine(BuildLineOf(gRoot)));
    if (best < 0) return;                                 // can't tell this one's version: don't guess
    std::wstring bases[2] = { ParentOf(ParentOf(gRoot)), ParentOf(gRoot) };
    for (auto& base : bases) {
        if (base.empty()) continue;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(Join(base, L"*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            std::wstring d = Join(base, fd.cFileName), r, e;
            if (!LarpIn(d, r, e) && !LarpIn(Join(d, L"Larp"), r, e)) continue;
            if (_wcsicmp(r.c_str(), gRoot.c_str()) == 0) continue;
            std::wstring ver = VerOfLine(BuildLineOf(r));
            long long k = VerKey(ver);
            if (k > best) { best = k; gNewRoot = r; gNewExe = e; gNewVer = ver; }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
}

static volatile LONG gMigrState = 0;                       // 0 idle, 1 copying, 2 done, 3 something failed
static std::wstring gMigrFrom, gMigrTo, gMigrToExe, gMigrVer;
static bool CopyTree(const std::wstring& from, const std::wstring& intoDir) {
    std::wstring f = from; f.push_back(L'\0');
    std::wstring t = intoDir; t.push_back(L'\0');
    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_COPY; op.pFrom = f.c_str(); op.pTo = t.c_str();
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOCONFIRMMKDIR | FOF_NOERRORUI | FOF_SIMPLEPROGRESS;
    op.lpszProgressTitle = L"Moving your larp files to the new version";
    return SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
}
static bool SameVolume(const std::wstring& a, const std::wstring& b) {
    wchar_t va[MAX_PATH] = L"", vb[MAX_PATH] = L"";
    return GetVolumePathNameW(a.c_str(), va, MAX_PATH) && GetVolumePathNameW(b.c_str(), vb, MAX_PATH) && _wcsicmp(va, vb) == 0;
}
static DWORD WINAPI MigrProc(LPVOID) {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    const std::wstring& a = gMigrFrom; const std::wstring& b = gMigrTo;
    bool ok = true;
    // small files: the game's folder, your keys, and options.ini's two values (merged,
    // so a newer options.ini keeps its own comments and keys)
    if (FileThere(Join(a, L"game-dir.txt"))) ok &= CopyFileW(Join(a, L"game-dir.txt").c_str(), Join(b, L"game-dir.txt").c_str(), FALSE) != 0;
    if (FileThere(Join(a, L"controls.ini"))) ok &= CopyFileW(Join(a, L"controls.ini").c_str(), Join(b, L"controls.ini").c_str(), FALSE) != 0;
    {
        std::string oldT, newT, v;
        if (ReadBytes(Join(a, L"options.ini"), oldT) && ReadBytes(Join(b, L"options.ini"), newT)) {
            std::string n = newT;
            if (IniGet(oldT, "frame_rate", v)) n = IniSet(n, "frame_rate", v);
            if (IniGet(oldT, "stream_budget", v)) n = IniSet(n, "stream_budget", v);
            if (n != newT) ok &= WriteBytes(Join(b, L"options.ini"), n);
        }
    }
    // your saves and the game's settings
    if (DirThere(Join(a, L"data"))) ok &= CopyTree(Join(a, L"data"), b);
    if (DirThere(Join(a, L"mods"))) ok &= CopyTree(Join(a, L"mods"), b);
    for (const wchar_t* ld : { L"bin\\xinput1_4.dll", L"bin\\xinput1_4.dll.off" })   // Kerosene's loader, on or off
        if (FileThere(Join(a, ld)) && !FileThere(Join(b, ld))) ok &= CopyFileW(Join(a, ld).c_str(), Join(b, ld).c_str(), TRUE) != 0;
    // the shader cache: moved when it can be (instant on the same drive), else copied
    if (DirThere(Join(a, L"cache"))) {
        bool moved = !DirThere(Join(b, L"cache")) && SameVolume(a, b) &&
                     MoveFileExW(Join(a, L"cache").c_str(), Join(b, L"cache").c_str(), 0);
        if (!moved) ok &= CopyTree(Join(a, L"cache"), b);
    }
    CoUninitialize();
    InterlockedExchange(&gMigrState, ok ? 2 : 3);
    return 0;
}
static void StartMigration() {
    if (gNewRoot.empty() || gMigrState == 1 || gProc) return;
    gMigrFrom = gRoot; gMigrTo = gNewRoot; gMigrToExe = gNewExe; gMigrVer = gNewVer;
    InterlockedExchange(&gMigrState, 1);
    HANDLE t = CreateThread(nullptr, 0, MigrProc, nullptr, 0, nullptr);
    if (t) CloseHandle(t); else InterlockedExchange(&gMigrState, 3);
}

// ---- larp's optional Defender exclusion for the shader cache (larp 1.1.7+)
static void RunDefenderFix() {
    std::wstring bat = Join(gRoot, L"2b-Optional-Defender-Exclusion-RunAsAdmin.bat");
    std::wstring file = bat;
    std::string custom = GetGameKey("pipeline_cache_dir");
    bool own = custom != "default" && !custom.empty();
    std::wstring pipes = Join(CacheDir(), L"pipelines");
    if (own) { pipes.clear(); for (char c : custom) pipes.push_back((wchar_t)c); }
    if (own || !FileThere(bat)) {                          // custom folder or older larp: the same thing, written here
        wchar_t tmp[MAX_PATH]; GetTempPathW(MAX_PATH, tmp);
        file = Join(tmp, L"larp-defender-exclusion.cmd");
        std::string body = "@echo off\r\ntitle Larp - Defender exclusion for the shader cache\r\n"
            "powershell -NoProfile -Command \"Add-MpPreference -ExclusionPath '" + Narrow(pipes) + "'\"\r\n"
            "echo Added. The first launch builds shaders faster now.\r\npause\r\n";
        if (!WriteBytes(file, body)) { gMessage = L"Could not write the temporary script."; gMessageKind = 2; return; }
    }
    SHELLEXECUTEINFOW ei{}; ei.cbSize = sizeof ei; ei.lpVerb = L"runas";
    ei.lpFile = file.c_str(); ei.nShow = SW_SHOWNORMAL; ei.fMask = SEE_MASK_NOASYNC;
    if (ShellExecuteExW(&ei)) { gMessage = L"Follow the window that opened (press 1 to add the exclusion)."; gMessageKind = 0; }
    else { gMessage = L"The administrator prompt has to be allowed for this to work."; gMessageKind = 2; }
}



// Exe picker, for Add Game (.exe).
static bool PickExeFile(HWND owner, std::wstring& out) {
    IFileDialog* fd = nullptr;
    bool got = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd))) && fd) {
        COMDLG_FILTERSPEC filt[] = { { L"The game", L"game_scarlett_master.exe" }, { L"Programs", L"*.exe" } };
        fd->SetFileTypes(2, filt);
        fd->SetTitle(L"Pick game_scarlett_master.exe");
        DWORD opt = 0; fd->GetOptions(&opt);
        fd->SetOptions(opt | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
        if (SUCCEEDED(fd->Show(owner))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(fd->GetResult(&item)) && item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) { out = path; CoTaskMemFree(path); got = true; }
                item->Release();
            }
        }
        fd->Release();
    }
    return got;
}

// ================================================================== Kerosene mod menu
// Kerosene (github.com/ACDevkit/Kerosene) is a story-mode mod menu. Its larp zip
// holds bin\xinput1_4.dll - a small loader larp's process picks up from its own bin
// folder - and mods\ (ViceHook.dll, Kerosene.asi, Kerosene\). The switch here just
// renames that loader to xinput1_4.dll.off and back: without it nothing of Kerosene loads.
static const wchar_t* kKeroUrl = L"https://github.com/ACDevkit/Kerosene/releases/latest";
static std::wstring KeroLoader()    { return Join(LarpBin(), L"xinput1_4.dll"); }
static std::wstring KeroLoaderOff() { return Join(LarpBin(), L"xinput1_4.dll.off"); }
static bool KeroInstalled() {
    if (gRoot.empty()) return false;
    return FileThere(Join(Join(gRoot, L"mods"), L"Kerosene.asi")) && (FileThere(KeroLoader()) || FileThere(KeroLoaderOff()));
}
static bool KeroOn() { return KeroInstalled() && FileThere(KeroLoader()); }
static bool KeroSet(bool on) {
    if (gProc) { Toast(L"Close the game first", 2); return false; }
    BOOL ok = on ? MoveFileExW(KeroLoaderOff().c_str(), KeroLoader().c_str(), MOVEFILE_REPLACE_EXISTING)
                 : MoveFileExW(KeroLoader().c_str(), KeroLoaderOff().c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) { gMessage = L"Could not switch Kerosene - is something using larp's bin folder?"; gMessageKind = 2; return false; }
    Toast(on ? L"Kerosene on - press F5 in game" : L"Kerosene off", 1);
    return true;
}

static bool PickZipFile(HWND owner, std::wstring& out) {
    IFileDialog* fd = nullptr;
    bool got = false;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd))) && fd) {
        COMDLG_FILTERSPEC filt[] = { { L"Kerosene for larp", L"Kerosene*larp*.zip" }, { L"ZIP files", L"*.zip" } };
        fd->SetFileTypes(2, filt);
        fd->SetTitle(L"Pick the Kerosene-...-larp.zip you downloaded");
        DWORD opt = 0; fd->GetOptions(&opt);
        fd->SetOptions(opt | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
        if (SUCCEEDED(fd->Show(owner))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(fd->GetResult(&item)) && item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) { out = path; CoTaskMemFree(path); got = true; }
                item->Release();
            }
        }
        fd->Release();
    }
    return got;
}

// The zip's contents are checked before anything is copied. Allowed:
//   bin\xinput1_4.dll, bin\SDL3.dll (controller support), mods\ViceHook.dll, mods\Kerosene.asi,
//   and inside mods\Kerosene\ only data (pictures, text, fonts, settings) - no programs or scripts.
// Text files anywhere (README, licences) are fine; they are never copied.
static bool KeroRunnable(const std::wstring& name) {
    static const wchar_t* bad[] = { L".exe", L".dll", L".asi", L".sys", L".bat", L".cmd", L".ps1", L".psm1", L".vbs", L".vbe",
        L".js", L".jse", L".wsf", L".wsh", L".scr", L".com", L".msi", L".msp", L".lnk", L".pif", L".cpl", L".hta", L".jar", L".reg", L".url", L".py" };
    std::wstring n = name;
    for (auto& c : n) c = (wchar_t)towlower(c);
    for (auto* e : bad) { size_t l = wcslen(e); if (n.size() >= l && n.compare(n.size() - l, l, e) == 0) return true; }
    return false;
}
static void KeroWalk(const std::wstring& base, const std::wstring& rel, std::wstring& refused) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(Join(rel.empty() ? base : Join(base, rel), L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == L'.' && (fd.cFileName[1] == 0 || (fd.cFileName[1] == L'.' && fd.cFileName[2] == 0))) continue;
        std::wstring r = rel.empty() ? std::wstring(fd.cFileName) : rel + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) { KeroWalk(base, r, refused); if (!refused.empty()) break; continue; }
        if (!KeroRunnable(fd.cFileName)) continue;
        std::wstring low = r; for (auto& c : low) c = (wchar_t)towlower(c);
        if (low == L"bin\\xinput1_4.dll" || low == L"bin\\sdl3.dll" || low == L"mods\\vicehook.dll" || low == L"mods\\kerosene.asi") continue;
        refused = r; break;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}
static std::wstring KeroCheckZip(const std::wstring& src) { std::wstring refused; KeroWalk(src, L"", refused); return refused; }

// The newest Kerosene-...-larp.zip in Downloads, on the Desktop or next to the launcher.
static const GUID kFolderDownloads = { 0x374de290, 0x123f, 0x4565, { 0x91, 0x64, 0x39, 0xc4, 0x92, 0x5e, 0x46, 0x7b } };
static const GUID kFolderDesktop   = { 0xb4bfcc3a, 0xdb2c, 0x424c, { 0xb0, 0x29, 0x7f, 0xe9, 0x9a, 0x87, 0xc6, 0x41 } };
static std::wstring gKeroZip;                           // what was found ("" = none)
static float gKeroZipNext = 0.f;
static std::wstring FindKeroZip() {
    std::vector<std::wstring> dirs;
    for (const GUID* g : { &kFolderDownloads, &kFolderDesktop }) {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(*g, 0, nullptr, &p)) && p) dirs.push_back(p);
        if (p) CoTaskMemFree(p);
    }
    wchar_t me[MAX_PATH] = L""; GetModuleFileNameW(nullptr, me, MAX_PATH);
    dirs.push_back(ParentOf(me));
    std::wstring best; FILETIME bestT{};
    for (auto& d : dirs) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(Join(d, L"Kerosene*larp*.zip").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            if (best.empty() || CompareFileTime(&fd.ftLastWriteTime, &bestT) > 0) { best = Join(d, fd.cFileName); bestT = fd.ftLastWriteTime; }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    return best;
}
static void KeroInstallZip(const std::wstring& zip);
// The switch going on: install from the zip it found (or one you pick) the first time, then just switch.
static void KeroTurnOn(HWND owner) {
    if (gProc) { Toast(L"Close the game first", 2); return; }
    if (KeroInstalled()) { KeroSet(true); return; }
    std::wstring z = FindKeroZip();
    if (z.empty() && !PickZipFile(owner, z)) {
        gMessage = L"Download Kerosene-...-larp.zip first (Download page on the Game tab), then flip the switch again - it finds the zip by itself.";
        gMessageKind = 0;
        Toast(L"Download Kerosene's -larp.zip first", 0);
        return;
    }
    KeroInstallZip(z);
}

// Unpacks the zip with Windows' own tar.exe (Windows 10 1803 and later), then copies
// its bin\ and mods\ into larp's folder - exactly Kerosene's install steps.
static void KeroInstallZip(const std::wstring& zip) {
    if (gRoot.empty()) return;
    if (gProc) { Toast(L"Close the game first", 2); return; }
    wchar_t tmpBase[MAX_PATH]; GetTempPathW(MAX_PATH, tmpBase);
    std::wstring tmp = Join(tmpBase, L"larp-kerosene-" + IntStr((long long)GetTickCount64()));
    EnsureDir(tmp);
    wchar_t sys[MAX_PATH]; GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = L"\"" + Join(sys, L"tar.exe") + L"\" -xf \"" + zip + L"\" -C \"" + tmp + L"\"";
    STARTUPINFOW si{}; si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> buf(cmd.begin(), cmd.end()); buf.push_back(L'\0');
    DWORD code = 1;
    if (CreateProcessW(nullptr, buf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, tmp.c_str(), &si, &pi)) {
        WaitForSingleObject(pi.hProcess, 60000);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    // the zip may hold bin\ and mods\ at its top, or inside one folder
    std::wstring src;
    if (FileThere(Join(tmp, L"mods\\Kerosene.asi"))) src = tmp;
    else {
        WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW(Join(tmp, L"*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.' &&
                    FileThere(Join(Join(tmp, fd.cFileName), L"mods\\Kerosene.asi"))) { src = Join(tmp, fd.cFileName); break; }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    bool ok = !src.empty() && FileThere(Join(src, L"bin\\xinput1_4.dll"));
    std::wstring refused;
    if (ok) refused = KeroCheckZip(src);
    if (ok && !refused.empty()) {
        gMessage = L"Not installed: this zip has a file Kerosene shouldn't have (" + refused +
                   L"). Only the loader, ViceHook.dll, Kerosene.asi and Kerosene's data are allowed. Download it again from Kerosene's GitHub.";
        gMessageKind = 2;
        Toast(L"Kerosene zip refused - unexpected file inside", 2);
    } else if (!ok) {
        gMessage = code != 0 ? std::wstring(L"Could not unpack that zip.")
                             : L"That zip isn't Kerosene for larp - download the one named Kerosene-...-larp.zip.";
        gMessageKind = 2;
        Toast(L"Kerosene was not installed", 2);
    } else {
        DeleteFileW(KeroLoaderOff().c_str());              // a fresh install starts switched on
        // copy only the expected files - never the whole zip
        std::wstring mods = Join(gRoot, L"mods");
        EnsureDir(mods);
        ok = CopyFileW(Join(src, L"bin\\xinput1_4.dll").c_str(), KeroLoader().c_str(), FALSE) != 0;
        if (FileThere(Join(src, L"bin\\SDL3.dll")) && !FileThere(Join(LarpBin(), L"SDL3.dll")))
            ok &= CopyFileW(Join(src, L"bin\\SDL3.dll").c_str(), Join(LarpBin(), L"SDL3.dll").c_str(), FALSE) != 0;
        ok &= CopyFileW(Join(src, L"mods\\ViceHook.dll").c_str(), Join(mods, L"ViceHook.dll").c_str(), FALSE) != 0;
        ok &= CopyFileW(Join(src, L"mods\\Kerosene.asi").c_str(), Join(mods, L"Kerosene.asi").c_str(), FALSE) != 0;
        if (DirThere(Join(src, L"mods\\Kerosene"))) ok &= CopyTree(Join(src, L"mods\\Kerosene"), mods);
        gMessage = ok ? L"Kerosene installed. Start the game and press F5 for the menu."
                      : L"Some Kerosene files could not be copied into the Larp folder.";
        gMessageKind = ok ? 1 : 2;
        Toast(ok ? L"Kerosene installed - F5 in game" : L"Kerosene install didn't finish", ok ? 1 : 2);
    }
    std::wstring t2 = tmp; t2.push_back(L'\0');                // tidy the temporary folder
    SHFILEOPSTRUCTW op{}; op.wFunc = FO_DELETE; op.pFrom = t2.c_str();
    op.fFlags = FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
    SHFileOperationW(&op);
}

// Removes Kerosene's files to the Recycle Bin, so it can be undone.
static void KeroRemove() {
    if (gProc) { Toast(L"Close the game first", 2); return; }
    std::wstring mods = Join(gRoot, L"mods");
    std::wstring list;
    for (const std::wstring& f : { KeroLoader(), KeroLoaderOff(), Join(mods, L"Kerosene.asi"), Join(mods, L"ViceHook.dll"), Join(mods, L"Kerosene") })
        if (FileThere(f) || DirThere(f)) { list += f; list.push_back(L'\0'); }
    if (list.empty()) return;
    list.push_back(L'\0');
    SHFILEOPSTRUCTW op{}; op.wFunc = FO_DELETE; op.pFrom = list.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_NOERRORUI | FOF_SILENT;
    bool ok = SHFileOperationW(&op) == 0 && !op.fAnyOperationsAborted;
    gMessage = ok ? L"Kerosene removed (its files are in the Recycle Bin)." : L"Could not remove every Kerosene file.";
    gMessageKind = ok ? 1 : 2;
    Toast(ok ? L"Kerosene removed" : L"Kerosene not fully removed", ok ? 1 : 2);
}

// Folder picker. IFileDialog where available, the old shell browser otherwise.
static bool PickFolder(HWND owner, std::wstring& out) {
    bool got = false;
    IFileDialog* fd = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&fd))) && fd) {
        DWORD opt = 0; fd->GetOptions(&opt);
        fd->SetOptions(opt | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
        fd->SetTitle(L"Pick the folder that holds game_scarlett_master.exe");
        if (SUCCEEDED(fd->Show(owner))) {
            IShellItem* item = nullptr;
            if (SUCCEEDED(fd->GetResult(&item)) && item) {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    out = path; CoTaskMemFree(path); got = true;
                }
                item->Release();
            }
        }
        fd->Release();
        return got;
    }
    BROWSEINFOW bi{}; wchar_t disp[MAX_PATH] = L"";
    bi.hwndOwner = owner; bi.pszDisplayName = disp;
    bi.lpszTitle = L"Pick the folder that holds game_scarlett_master.exe";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (pidl) {
        wchar_t buf[MAX_PATH];
        if (SHGetPathFromIDListW(pidl, buf)) { out = buf; got = true; }
        CoTaskMemFree(pidl);
    }
    return got;
}

// ================================================================== Direct2D / DirectWrite
static HWND  hWnd = nullptr;
static HINSTANCE gInst = nullptr;
static float gS = 1.f;                       // pixels per DIP (screen density x interface zoom)
static float gZoom = 1.f;                    // the interface zoom on its own
static bool  gRefitReq = false;              // interface size changed: resize the window between frames
static const float BASE_W = 1280.f, BASE_H = 800.f;   // the window's size when not fullscreen
static float WW = BASE_W, WH = BASE_H;                 // the current layout size in DIPs: it reflows
static float gA = 1.f;                       // global fade, used by the entrance and page changes
static float gShowT = 0.f;                   // the window easing itself in
static float gPageT = 1.f;                   // 0..1 across a page change
static float gOfsX = 0.f, gOfsY = 0.f;       // the incoming page slides in
static float gCanX = 0.f, gCanY = 0.f;       // where the 1280x800 canvas sits inside the window
static float gViewW = 1280.f, gViewH = 800.f;// the whole client, in DIPs
static bool  gFull = false;                  // borderless fullscreen
static RECT  gRestore = { 0, 0, 0, 0 };
static float gMx = -999.f, gMy = -999.f;     // pointer, in DIPs
static float gPx = 0.f, gPy = 0.f;           // eased parallax for the backdrop
static bool  gRunning = true;

static ID3D11Device* gD3D = nullptr;
static IDXGISwapChain1* gSwap = nullptr;
static HANDLE gSwapWait = nullptr;
static ID2D1Factory1* gD2D = nullptr;
static ID2D1Device* gD2DDev = nullptr;
static ID2D1DeviceContext* gDC = nullptr;
static ID2D1Bitmap1* gTarget = nullptr;
static IDWriteFactory* gDW = nullptr;
static ID2D1SolidColorBrush* gBr = nullptr;
static ID2D1StrokeStyle* gRound = nullptr;
static std::wstring gFam = L"Segoe UI";        // the face in use
static std::wstring gFamAuto = L"Segoe UI";    // what Automatic means on this PC
static std::vector<std::wstring> gFonts;       // every usable installed family, nicest first
static bool gTextReset = false;                // font or size changed: rebuild text, between frames
static bool gTextPending = false;              // a size drag in progress: rebuilt a few times a second, not every frame

static std::unordered_map<int, IDWriteTextFormat*> gFmt;
static std::unordered_map<std::wstring, IDWriteTextLayout*> gLay;

static D2D1_COLOR_F Cc(int r, int g, int b, float a = 1.f) { return D2D1::ColorF(r / 255.f, g / 255.f, b / 255.f, Clamp01(a)); }
static D2D1_COLOR_F Wa(float a) { return D2D1::ColorF(1, 1, 1, Clamp01(a)); }
static D2D1_RECT_F  Rc(float x, float y, float w, float h) { return D2D1::RectF(x, y, x + w, y + h); }
static ID2D1Brush*  B(const D2D1_COLOR_F& c) {
    D2D1_COLOR_F f = c; f.a = Clamp01(c.a * gA);
    gBr->SetColor(f); return gBr;
}
static float EaseOutBack(float t) {
    t = Clamp01(t);
    const float c1 = 1.70158f, c3 = c1 + 1.f;
    return 1.f + c3 * powf(t - 1.f, 3.f) + c1 * powf(t - 1.f, 2.f);
}

static void FillRR(float x, float y, float w, float h, float r, const D2D1_COLOR_F& c) {
    if (w <= 0 || h <= 0 || c.a <= 0.002f) return;
    if (r <= 0.01f) gDC->FillRectangle(Rc(x, y, w, h), B(c));
    else gDC->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), B(c));
}
static void StrokeRR(float x, float y, float w, float h, float r, const D2D1_COLOR_F& c, float pw = 1.f) {
    if (w <= 0 || h <= 0 || c.a <= 0.002f) return;
    gDC->DrawRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), B(c), pw);
}
static void GlowRR(float x, float y, float w, float h, float r, float k) {
    float gl = S.glow / 100.f * k;
    if (gl < 0.01f) return;
    for (int i = 5; i >= 1; --i)
        gDC->DrawRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), B(Wa(gl * 0.06f)), i * 2.4f);
}
static void Circle(float cx, float cy, float r, const D2D1_COLOR_F& c) {
    gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), B(c));
}
static void Line(float x0, float y0, float x1, float y1, const D2D1_COLOR_F& c, float w) {
    gDC->DrawLine(D2D1::Point2F(x0, y0), D2D1::Point2F(x1, y1), B(c), w, gRound);
}

// ---- text
static IDWriteTextFormat* Fmt(float px, int style) {    // 0 regular, 1 semibold, 2 light, 3 bold
    int key = (int)(px * 10) * 8 + style;
    auto it = gFmt.find(key); if (it != gFmt.end()) return it->second;
    int st = style;
    if (S.textHeavy) st = (style == 2) ? 0 : (style == 0) ? 1 : 3;   // one step heavier
    DWRITE_FONT_WEIGHT w = st == 1 ? DWRITE_FONT_WEIGHT_SEMI_BOLD
        : st == 2 ? DWRITE_FONT_WEIGHT_LIGHT
        : st == 3 ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
    IDWriteTextFormat* f = nullptr;
    float size = px * (S.textPct / 100.f);
    if (FAILED(gDW->CreateTextFormat(gFam.c_str(), nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f)) || !f)
        gDW->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &f);
    gFmt[key] = f;
    return f;
}
// align: 0 left, 1 centre, 2 right.  mode: 0 one line, 1 wrapped.
static IDWriteTextLayout* Lay(const std::wstring& t, float px, int style, float w, float h, int align, int mode) {
    wchar_t kb[96];
    swprintf(kb, 96, L"\x01%d|%d|%d|%d|%d|%d", (int)(px * 10), style, (int)w, (int)h, align, mode);
    std::wstring key = t + kb;
    auto it = gLay.find(key); if (it != gLay.end()) return it->second;
    IDWriteTextFormat* f = Fmt(px, style);
    IDWriteTextLayout* l = nullptr;
    if (!f || FAILED(gDW->CreateTextLayout(t.c_str(), (UINT32)t.size(), f,
        (std::max)(1.f, w), (std::max)(1.f, h), &l))) return nullptr;
    l->SetTextAlignment(align == 0 ? DWRITE_TEXT_ALIGNMENT_LEADING : align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_TRAILING);
    l->SetParagraphAlignment(mode == 1 ? DWRITE_PARAGRAPH_ALIGNMENT_NEAR : DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    l->SetWordWrapping(mode == 1 ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (mode == 0 && w < 1500.f) {
        // bigger text or a wider font never spills: it shrinks to fit, down to 72%
        DWRITE_TEXT_RANGE all = { 0, (UINT32)t.size() };
        float fs = f->GetFontSize(), minFs = fs * 0.72f;
        for (int pass = 0; pass < 4; pass++) {
            DWRITE_TEXT_METRICS m;
            if (FAILED(l->GetMetrics(&m))) break;
            float over = m.widthIncludingTrailingWhitespace / (std::max)(1.f, w);
            if (over <= 1.01f || fs <= minFs + 0.01f) break;
            fs = (std::max)(minFs, fs * (std::min)(0.97f, 1.f / over));
            l->SetFontSize(fs, all);
        }
    }
    gLay[key] = l;
    return l;
}
// Between frames only: Direct2D may still hold this frame's layouts until EndDraw.
static void TextTrim() {
    if (gTextReset || gLay.size() > 1500) {
        for (auto& kv : gLay) SafeRelease(kv.second);
        gLay.clear();
    }
    if (gTextReset) {
        for (auto& kv : gFmt) SafeRelease(kv.second);
        gFmt.clear();
        gTextReset = false;
    }
}
static void FontApply() {
    gFam = gFamAuto;
    if (!S.fontFamily.empty())
        for (auto& f : gFonts) if (_wcsicmp(f.c_str(), S.fontFamily.c_str()) == 0) { gFam = f; break; }
    gTextReset = true;
}
// Every installed family worth reading, the familiar ones first.
static void FontsInit() {
    static const wchar_t* nice[] = { L"Segoe UI Variable Display", L"Segoe UI", L"Bahnschrift", L"Inter", L"Roboto",
        L"Montserrat", L"Poppins", L"Open Sans", L"Lato", L"Nunito", L"Calibri", L"Corbel", L"Candara", L"Trebuchet MS",
        L"Verdana", L"Tahoma", L"Arial", L"Franklin Gothic Medium", L"Gill Sans MT", L"Century Gothic", L"Leelawadee UI",
        L"Nirmala UI", L"Gadugi", L"Ebrima", L"Yu Gothic UI", L"Microsoft YaHei UI", L"Malgun Gothic", L"Cascadia Code",
        L"Cascadia Mono", L"Consolas", L"Lucida Console", L"Courier New", L"Georgia", L"Cambria", L"Constantia",
        L"Palatino Linotype", L"Sitka Text", L"Times New Roman", L"Ink Free", L"Segoe Print", L"Segoe Script",
        L"Comic Sans MS", L"Gabriola", L"Impact", L"Arial Black" };
    static const wchar_t* skip[] = { L"Symbol", L"Webdings", L"Wingdings", L"Wingdings 2", L"Wingdings 3", L"Marlett",
        L"MT Extra", L"Segoe MDL2 Assets", L"Segoe Fluent Icons", L"HoloLens MDL2 Assets", L"Segoe UI Emoji",
        L"Segoe UI Symbol", L"Segoe UI Historic", L"Bookshelf Symbol 7", L"MS Reference Specialty" };
    std::vector<std::wstring> all;
    IDWriteFontCollection* sys = nullptr;
    if (gDW && SUCCEEDED(gDW->GetSystemFontCollection(&sys, FALSE)) && sys) {
        UINT32 cnt = sys->GetFontFamilyCount();
        for (UINT32 i = 0; i < cnt && all.size() < 2000; i++) {
            IDWriteFontFamily* fam = nullptr; IDWriteLocalizedStrings* nm = nullptr;
            if (SUCCEEDED(sys->GetFontFamily(i, &fam)) && fam && SUCCEEDED(fam->GetFamilyNames(&nm)) && nm) {
                UINT32 idx = 0; BOOL ex = FALSE;
                nm->FindLocaleName(L"en-us", &idx, &ex);
                if (!ex) idx = 0;
                UINT32 len = 0;
                if (SUCCEEDED(nm->GetStringLength(idx, &len)) && len > 0 && len < 120) {
                    std::wstring t(len + 1, L'\0');
                    if (SUCCEEDED(nm->GetString(idx, &t[0], len + 1))) { t.resize(len); if (t[0] != L'@') all.push_back(t); }
                }
            }
            SafeRelease(nm); SafeRelease(fam);
        }
        sys->Release();
    }
    auto has = [&](const std::wstring& f) { for (auto& a : all) if (_wcsicmp(a.c_str(), f.c_str()) == 0) return true; return false; };
    auto skipped = [&](const std::wstring& f) { for (auto* k : skip) if (_wcsicmp(k, f.c_str()) == 0) return true; return false; };
    gFonts.clear();
    for (auto* f : nice) if (has(f)) gFonts.push_back(f);
    std::sort(all.begin(), all.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    for (auto& f : all) {
        if (skipped(f)) continue;
        bool dup = false;
        for (auto& g : gFonts) if (_wcsicmp(g.c_str(), f.c_str()) == 0) { dup = true; break; }
        if (!dup && gFonts.size() < 800) gFonts.push_back(f);
    }
    gFamAuto = has(L"Segoe UI Variable Display") ? L"Segoe UI Variable Display" : L"Segoe UI";
    FontApply();
}
// Each font's name, set in that font, for the picker. Device independent, kept.
static std::unordered_map<std::wstring, IDWriteTextLayout*> gFontPreview;
static IDWriteTextLayout* FontPreview(const std::wstring& fam) {
    auto it = gFontPreview.find(fam);
    if (it != gFontPreview.end()) return it->second;
    IDWriteTextFormat* f = nullptr; IDWriteTextLayout* l = nullptr;
    if (SUCCEEDED(gDW->CreateTextFormat(fam.c_str(), nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, 15.f, L"en-us", &f)) && f) {
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        gDW->CreateTextLayout(fam.c_str(), (UINT32)fam.size(), f, 340.f, 34.f, &l);
        f->Release();
    }
    gFontPreview[fam] = l;
    return l;
}
// Light text gets a soft dark shadow so it stays readable over a bright backdrop.
static void TxtL(IDWriteTextLayout* l, float x, float y, const D2D1_COLOR_F& c) {
    if (!l || c.a <= 0.002f) return;
    float mx = (std::max)(c.r, (std::max)(c.g, c.b));
    if (mx >= 0.40f) {
        DWRITE_TEXT_METRICS tm{};
        float big = (S.textShadow && SUCCEEDED(l->GetMetrics(&tm)) && tm.height > 34.f) ? 1.f : 0.f;
        if (big > 0.f) {                                            // display type: a soft wide halo
            for (int i = 0; i < 6; i++) {
                float a = i * 1.0472f;
                gDC->DrawTextLayout(D2D1::Point2F(x + cosf(a) * 2.2f, y + 2.f + sinf(a) * 2.2f), l,
                    B(D2D1::ColorF(0, 0, 0, Clamp01(c.a * 0.16f))), D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
        }
        gDC->DrawTextLayout(D2D1::Point2F(x, y + 1.2f), l, B(D2D1::ColorF(0, 0, 0, Clamp01(c.a * (S.textShadow ? 0.72f : 0.30f)))), D2D1_DRAW_TEXT_OPTIONS_NONE);
    }
    gDC->DrawTextLayout(D2D1::Point2F(x, y), l, B(c), D2D1_DRAW_TEXT_OPTIONS_NONE);
}
static void Txt(const std::wstring& t, float x, float y, float w, float h, float px, int style, const D2D1_COLOR_F& c, int align = 0) {
    if (t.empty() || w <= 1) return;
    TxtL(Lay(t, px, style, w, h, align, 0), x, y, c);
}
static void TxtWrap(const std::wstring& t, float x, float y, float w, float h, float px, int style, const D2D1_COLOR_F& c) {
    if (t.empty() || w <= 1) return;
    TxtL(Lay(t, px, style, w, h, 0, 1), x, y, c);
}
static float TextW(const std::wstring& t, float px, int style) {
    IDWriteTextLayout* l = Lay(t, px, style, 1600, px * 1.6f, 0, 0);
    if (!l) return 0.f;
    DWRITE_TEXT_METRICS m;
    if (FAILED(l->GetMetrics(&m))) return 0.f;
    return m.widthIncludingTrailingWhitespace;
}
static float TextH(const std::wstring& t, float px, int style, float w) {
    IDWriteTextLayout* l = Lay(t, px, style, w, 4000, 0, 1);
    if (!l) return px * 1.4f;
    DWRITE_TEXT_METRICS m;
    if (FAILED(l->GetMetrics(&m))) return px * 1.4f;
    return m.height;
}

// ================================================================== backdrop
// Something has to sit behind the glass for it to blur and bend. This is a slow
// drift of coloured blobs over a dark gradient: cheap, and it never repeats.


// ---- video backdrop ----------------------------------------------------
// The backdrop is always backdrop.mp4. It is decoded on its own thread, so the
// interface never waits on it: if a slow CPU can't keep up, the video simply
// drops frames while the window stays at full refresh.
//
// Media Foundation's H.264 decoder ships with every Windows 10 and 11 and runs
// in software when there is no hardware decoder, so this works the same on
// AMD, NVIDIA, Intel or no GPU at all. NV12 output is converted to BGRA here
// with integer maths (BT.709); RGB32 from Media Foundation is the fallback.
static CRITICAL_SECTION gVidCS;
static bool   gVidCSInit = false;
static std::vector<BYTE> gVidReady;          // BGRA, top-down, guarded by gVidCS
static UINT32 gVidW = 0, gVidH = 0;          // picture size, guarded by gVidCS
static volatile LONG gVidNew = 0;            // a fresh frame is waiting
static volatile LONG gVidStop = 0;
static volatile LONG gVidPause = 0;          // minimised: stop decoding
static HANDLE gVidThread = nullptr;
static ID2D1Bitmap1* gVidBmp = nullptr;      // the frame on the GPU, owned by the UI thread
static UINT32 gVidBmpW = 0, gVidBmpH = 0;
static std::wstring gVidPath;
static bool gMfUp = false;

// Spelled out for the same reason as the Direct2D effect CLSIDs: a GUID the
// SDK only declares can fail to link (LNK2001). Values checked against mfapi.h
// and mfreadwrite.h.
static const GUID kMfNv12            = { 0x3231564E, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } };
static const GUID kMfSrcVideoProc    = { 0xfb394f3d, 0xccf1, 0x42ee, { 0xbb, 0xb3, 0xf9, 0xb8, 0x45, 0xd5, 0x68, 0x1d } };
static const GUID kMfDefaultStride   = { 0x644b4e48, 0x1e02, 0x4516, { 0xb0, 0xeb, 0xc0, 0x1c, 0xa9, 0xd4, 0x9a, 0xc6 } };
static const GUID kMfDisplayAperture = { 0xd7388766, 0x18fe, 0x48c6, { 0xa1, 0x77, 0xee, 0x89, 0x48, 0x67, 0xc8, 0xc4 } };

static inline BYTE Clip8(int v) { return (BYTE)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

// NV12 -> BGRA, BT.709 limited range, fixed point.
static void Nv12ToBgra(const BYTE* y, LONG yPitch, const BYTE* uv, LONG uvPitch, UINT32 w, UINT32 h, BYTE* out) {
    for (UINT32 r = 0; r < h; r++) {
        const BYTE* yr = y + (size_t)r * yPitch;
        const BYTE* cr = uv + (size_t)(r >> 1) * uvPitch;
        BYTE* o = out + (size_t)r * w * 4;
        for (UINT32 c = 0; c < w; c += 2) {
            int u = (int)cr[c] - 128, v = (int)cr[c + 1] - 128;
            int ru = 459 * v, gu = -55 * u - 136 * v, bu = 541 * u;
            for (int k = 0; k < 2 && c + k < w; k++) {
                int yy = 298 * ((int)yr[c + k] - 16) + 128;
                o[0] = Clip8((yy + bu) >> 8);
                o[1] = Clip8((yy + gu) >> 8);
                o[2] = Clip8((yy + ru) >> 8);
                o[3] = 255;
                o += 4;
            }
        }
    }
}

static DWORD WINAPI VidProc(LPVOID arg) {
    std::wstring path = *(std::wstring*)arg;
    delete (std::wstring*)arg;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    IMFAttributes* at = nullptr;
    IMFSourceReader* rd = nullptr;
    bool nv12 = false;
    UINT32 cw = 0, ch = 0, dw = 0, dh = 0;
    LONG stride = 0;

    auto openWith = [&](bool wantNv12) -> bool {
        SafeRelease(rd); SafeRelease(at);
        if (FAILED(MFCreateAttributes(&at, 2)) || !at) return false;
        if (!wantNv12) at->SetUINT32(kMfSrcVideoProc, TRUE);
        if (FAILED(MFCreateSourceReaderFromURL(path.c_str(), at, &rd)) || !rd) return false;
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
        rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
        IMFMediaType* mt = nullptr;
        HRESULT hr = E_FAIL;
        if (SUCCEEDED(MFCreateMediaType(&mt)) && mt) {
            mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
            mt->SetGUID(MF_MT_SUBTYPE, wantNv12 ? kMfNv12 : MFVideoFormat_RGB32);
            hr = rd->SetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, mt);
            mt->Release();
        }
        if (FAILED(hr)) return false;
        IMFMediaType* cur = nullptr;
        if (FAILED(rd->GetCurrentMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &cur)) || !cur) return false;
        MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &cw, &ch);
        UINT32 st = 0;
        stride = SUCCEEDED(cur->GetUINT32(kMfDefaultStride, &st)) ? (LONG)(INT32)st : 0;
        dw = cw; dh = ch;
        MFVideoArea ap{};
        if (SUCCEEDED(cur->GetBlob(kMfDisplayAperture, (UINT8*)&ap, sizeof ap, nullptr))) {
            if (ap.Area.cx > 0 && ap.Area.cy > 0 && (UINT32)ap.Area.cx <= cw && (UINT32)ap.Area.cy <= ch) { dw = ap.Area.cx; dh = ap.Area.cy; }
        }
        cur->Release();
        if (!cw || !ch || cw > 8192 || ch > 8192) return false;
        if (stride == 0) stride = wantNv12 ? (LONG)cw : (LONG)cw * 4;
        nv12 = wantNv12;
        return true;
    };
    bool ok = openWith(true) || openWith(false);

    std::vector<BYTE> work;
    LARGE_INTEGER freq, t0, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    double base = 0.0;                                       // pts that t0 corresponds to

    while (ok && !gVidStop) {
        if (gVidPause) { Sleep(50); QueryPerformanceCounter(&t0); base = -1.0; continue; }
        DWORD flags = 0; LONGLONG ts = 0; IMFSample* smp = nullptr;
        if (FAILED(rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &flags, &ts, &smp))) { SafeRelease(smp); break; }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {                     // loop, seamlessly
            SafeRelease(smp);
            PROPVARIANT pv; PropVariantInit(&pv); pv.vt = VT_I8; pv.hVal.QuadPart = 0;
            rd->SetCurrentPosition(GUID_NULL, pv);
            PropVariantClear(&pv);
            base = -1.0;
            continue;
        }
        if (!smp) continue;
        double pts = (double)ts / 10000000.0;
        if (base < 0.0) { base = pts; QueryPerformanceCounter(&t0); }

        QueryPerformanceCounter(&now);
        double clock = base + (double)(now.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
        bool late = pts < clock - 0.10;                                  // behind: decode, skip the copy

        if (!late) {
            IMFMediaBuffer* buf = nullptr;
            if (SUCCEEDED(smp->ConvertToContiguousBuffer(&buf)) && buf) {
                BYTE* p = nullptr; LONG pitch = 0;
                IMF2DBuffer* b2 = nullptr;
                bool locked2d = false;
                if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&b2))) && b2 && SUCCEEDED(b2->Lock2D(&p, &pitch))) locked2d = true;
                DWORD maxLen = 0, curLen = 0;
                if (!locked2d) { SafeRelease(b2); if (FAILED(buf->Lock(&p, &maxLen, &curLen))) p = nullptr; pitch = stride; }
                if (p) {
                    work.resize((size_t)dw * dh * 4);
                    if (nv12) {
                        LONG yp = pitch > 0 ? pitch : (LONG)cw;
                        const BYTE* uv = p + (size_t)yp * ch;               // the chroma plane follows the coded height
                        Nv12ToBgra(p, yp, uv, yp, dw, dh, work.data());
                    } else {
                        const BYTE* src = pitch < 0 ? p + (size_t)(-pitch) * (ch - 1) : p;
                        for (UINT32 r = 0; r < dh; r++) {
                            BYTE* o = &work[(size_t)r * dw * 4];
                            memcpy(o, src, (size_t)dw * 4);
                            for (UINT32 c = 0; c < dw; c++) o[c * 4 + 3] = 255;
                            src += pitch;
                        }
                    }
                    if (locked2d) b2->Unlock2D(); else buf->Unlock();
                    // hold it until it is due, then hand it over
                    for (;;) {
                        if (gVidStop) break;
                        QueryPerformanceCounter(&now);
                        double c2 = base + (double)(now.QuadPart - t0.QuadPart) / (double)freq.QuadPart;
                        double wait = pts - c2;
                        if (wait <= 0.002) break;
                        Sleep((DWORD)(std::min)(20.0, (std::max)(1.0, wait * 1000.0 - 1.0)));
                    }
                    EnterCriticalSection(&gVidCS);
                    gVidReady.swap(work);
                    gVidW = dw; gVidH = dh;
                    LeaveCriticalSection(&gVidCS);
                    InterlockedExchange(&gVidNew, 1);
                }
                SafeRelease(b2);
                buf->Release();
            }
        }
        smp->Release();
    }
    SafeRelease(rd); SafeRelease(at);
    CoUninitialize();
    return 0;
}

static void VidStopThread() {
    if (!gVidThread) return;
    InterlockedExchange(&gVidStop, 1);
    WaitForSingleObject(gVidThread, 3000);
    CloseHandle(gVidThread);
    gVidThread = nullptr;
}
static void VidFree() {                                         // the GPU side only
    SafeRelease(gVidBmp);
    gVidBmpW = gVidBmpH = 0;
    InterlockedExchange(&gVidNew, 1);                           // re-upload on the next device
}
static void VidStart(const std::wstring& path) {
    if (path.empty() || path == gVidPath) return;
    VidStopThread();
    if (!gVidCSInit) { InitializeCriticalSection(&gVidCS); gVidCSInit = true; }
    if (!gMfUp) { if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_LITE))) return; gMfUp = true; }
    gVidPath = path;
    InterlockedExchange(&gVidStop, 0);
    gVidThread = CreateThread(nullptr, 0, VidProc, new std::wstring(path), 0, nullptr);
    if (gVidThread) SetThreadPriority(gVidThread, THREAD_PRIORITY_BELOW_NORMAL);
}
// UI thread: upload the newest frame, if there is one. One copy at most per frame.
static void VidUpload() {
    if (!gVidCSInit || !gVidNew || !gDC) return;
    EnterCriticalSection(&gVidCS);
    if (gVidW && gVidH && gVidReady.size() >= (size_t)gVidW * gVidH * 4) {
        if (!gVidBmp || gVidBmpW != gVidW || gVidBmpH != gVidH) {
            SafeRelease(gVidBmp);
            gDC->CreateBitmap(D2D1::SizeU(gVidW, gVidH), nullptr, 0,
                D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                    D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f, 96.f), &gVidBmp);
            gVidBmpW = gVidW; gVidBmpH = gVidH;
        }
        if (gVidBmp) gVidBmp->CopyFromMemory(nullptr, gVidReady.data(), gVidW * 4);
    }
    LeaveCriticalSection(&gVidCS);
    InterlockedExchange(&gVidNew, 0);
}
// backdrop.mp4: beside the launcher, in the Larp folder, or in %APPDATA%\LarpLauncher.
// The backdrop and the logo are built into the exe (LarpLauncher.rc), so the exe
// is the only file anyone needs. On first start each is unpacked once into
// %APPDATA%\LarpLauncher, where the video decoder and WIC read them like any file.
// A backdrop.mp4 or logo.png put next to the exe replaces the built-in one.
#define IDR_LOGO     101
#define IDR_BACKDROP 102
static std::wstring Unpacked(int id, const wchar_t* name) {
    wchar_t me[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, me, MAX_PATH);
    std::wstring beside = Join(ParentOf(me), name);
    if (FileThere(beside)) return beside;
    HRSRC rs = FindResourceW(nullptr, MAKEINTRESOURCEW(id), MAKEINTRESOURCEW(10) /*RT_RCDATA*/);
    if (!rs) return L"";
    DWORD size = SizeofResource(nullptr, rs);
    HGLOBAL hg = LoadResource(nullptr, rs);
    const void* data = hg ? LockResource(hg) : nullptr;
    if (!data || !size) return L"";
    std::wstring dir = ParentOf(gIni);
    EnsureDir(dir);
    std::wstring out = Join(dir, name);
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (GetFileAttributesExW(out.c_str(), GetFileExInfoStandard, &fa) && fa.nFileSizeHigh == 0 && fa.nFileSizeLow == size)
        return out;                                      // already unpacked
    std::wstring tmp = out + L".part";
    HANDLE f = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return L"";
    DWORD wr = 0; BOOL ok = WriteFile(f, data, size, &wr, nullptr);
    CloseHandle(f);
    if (!ok || wr != size || !MoveFileExW(tmp.c_str(), out.c_str(), MOVEFILE_REPLACE_EXISTING)) { DeleteFileW(tmp.c_str()); return L""; }
    return out;
}
static std::wstring FindBackdrop() { return Unpacked(IDR_BACKDROP, L"backdrop.mp4"); }

// ---- the game's logo: logo.png beside the launcher (or in the Larp folder),
// loaded at run time like the backdrop so the art never sits inside the exe.
// Spelled out for the same reason as the effect GUIDs: no extra import library needed.
static const GUID kClsidWic   = { 0xcacaf262, 0x9370, 0x4615, { 0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a } };
static const GUID kWicPBGRA   = { 0x6fddc324, 0x4e03, 0x4bfe, { 0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x10 } };
static IWICBitmapSource* gLogoSrc = nullptr;  // decoded once, premultiplied BGRA, in memory
static ID2D1Bitmap* gLogoBmp = nullptr;        // on the GPU; made again with the device
static float gLogoNextTry = 0.f;
static void LogoLoad() {
    std::wstring file = Unpacked(IDR_LOGO, L"logo.png");
    if (file.empty()) return;
    IWICImagingFactory* fac = nullptr;
    if (FAILED(CoCreateInstance(kClsidWic, nullptr, CLSCTX_INPROC_SERVER, __uuidof(IWICImagingFactory), (void**)&fac)) || !fac) return;
    IWICBitmapDecoder* dec = nullptr; IWICBitmapFrameDecode* fr = nullptr; IWICFormatConverter* cv = nullptr; IWICBitmap* mem = nullptr;
    if (SUCCEEDED(fac->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fac->CreateFormatConverter(&cv)) &&
        SUCCEEDED(cv->Initialize(fr, kWicPBGRA, WICBitmapDitherTypeNone, nullptr, 0.f, WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(fac->CreateBitmapFromSource(cv, WICBitmapCacheOnLoad, &mem)))
        gLogoSrc = mem, mem = nullptr;                    // the file is closed again straight away
    SafeRelease(mem); SafeRelease(cv); SafeRelease(fr); SafeRelease(dec); SafeRelease(fac);
}
static ID2D1Bitmap* Logo() {
    if (!gLogoSrc && gTime >= gLogoNextTry) { gLogoNextTry = gTime + 3.f; LogoLoad(); }
    if (!gLogoBmp && gLogoSrc && gDC) gDC->CreateBitmapFromWicBitmap(gLogoSrc, nullptr, &gLogoBmp);
    return gLogoBmp;
}

static ID2D1LinearGradientBrush* gBgBase = nullptr;
static ID2D1RadialGradientBrush* gBlob[5] = { nullptr, nullptr, nullptr, nullptr, nullptr };
static ID2D1RadialGradientBrush* gVignette = nullptr;
static ID2D1LinearGradientBrush* gSweep = nullptr;
static ID2D1LinearGradientBrush* gScrimL = nullptr, * gScrimB = nullptr;
static ID2D1LinearGradientBrush* gAccentBr = nullptr;
static const unsigned kPal[5] = { 0x4A6B9Au, 0x6B5A8Au, 0x3F7F8Au, 0x8A8FA8u, 0x5570A0u };

static void MakeBackdropRes() {
    if (gBgBase) return;
    ID2D1GradientStopCollection* sc = nullptr;
    D2D1_GRADIENT_STOP base[3] = {
        { 0.f,  D2D1::ColorF(0.078f, 0.090f, 0.118f, 1.f) },
        { 0.52f,D2D1::ColorF(0.047f, 0.055f, 0.075f, 1.f) },
        { 1.f,  D2D1::ColorF(0.027f, 0.033f, 0.045f, 1.f) } };
    if (SUCCEEDED(gDC->CreateGradientStopCollection(base, 3, &sc))) {
        gDC->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(WW * 0.35f, WH)), sc, &gBgBase);
        sc->Release();
    }
    {   // hero scrims: dark from the left and from the foot, like Copperframe's
        ID2D1GradientStopCollection* sc2 = nullptr;
        D2D1_GRADIENT_STOP sl[3] = { { 0.f, D2D1::ColorF(0, 0, 0, 0.30f) }, { 0.48f, D2D1::ColorF(0, 0, 0, 0.10f) }, { 1.f, D2D1::ColorF(0, 0, 0, 0.f) } };
        if (SUCCEEDED(gDC->CreateGradientStopCollection(sl, 3, &sc2))) {
            gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 0)), sc2, &gScrimL);
            sc2->Release();
        }
        D2D1_GRADIENT_STOP sb[3] = { { 0.f, D2D1::ColorF(0, 0, 0, 0.f) }, { 0.6f, D2D1::ColorF(0, 0, 0, 0.16f) }, { 1.f, D2D1::ColorF(0, 0, 0, 0.40f) } };
        if (SUCCEEDED(gDC->CreateGradientStopCollection(sb, 3, &sc2))) {
            gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 1)), sc2, &gScrimB);
            sc2->Release();
        }
    }
    {   // the edges fall away, so the middle reads first
        D2D1_GRADIENT_STOP vg[3] = {
            { 0.f,   D2D1::ColorF(0, 0, 0, 0.f) },
            { 0.62f, D2D1::ColorF(0, 0, 0, 0.f) },
            { 1.f,   D2D1::ColorF(0, 0, 0, 0.55f) } };
        ID2D1GradientStopCollection* vs = nullptr;
        if (SUCCEEDED(gDC->CreateGradientStopCollection(vg, 3, &vs))) {
            gDC->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(WW / 2, WH / 2), D2D1::Point2F(0, 0), WW * 0.78f, WH * 0.92f), vs, &gVignette);
            vs->Release();
        }
        D2D1_GRADIENT_STOP sw[3] = {
            { 0.f,  D2D1::ColorF(1, 1, 1, 0.f) },
            { 0.5f, D2D1::ColorF(1, 1, 1, 0.055f) },
            { 1.f,  D2D1::ColorF(1, 1, 1, 0.f) } };
        ID2D1GradientStopCollection* ss = nullptr;
        if (SUCCEEDED(gDC->CreateGradientStopCollection(sw, 3, &ss))) {
            gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 1)), ss, &gSweep);
            ss->Release();
        }
        D2D1_GRADIENT_STOP ac[3] = {                       // a pale sheen, not a colour
            { 0.f,  D2D1::ColorF(1.f, 1.f, 1.f, 0.26f) },
            { 0.55f,D2D1::ColorF(1.f, 1.f, 1.f, 0.15f) },
            { 1.f,  D2D1::ColorF(1.f, 1.f, 1.f, 0.09f) } };
        ID2D1GradientStopCollection* as = nullptr;
        if (SUCCEEDED(gDC->CreateGradientStopCollection(ac, 3, &as))) {
            gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 1)), as, &gAccentBr);
            as->Release();
        }
    }
    for (int i = 0; i < 5; i++) {
        unsigned c = kPal[i];
        D2D1_COLOR_F col = Cc((c >> 16) & 255, (c >> 8) & 255, c & 255, 1.f);
        D2D1_GRADIENT_STOP st[3] = {
            { 0.f,  D2D1::ColorF(col.r, col.g, col.b, 0.85f) },
            { 0.45f,D2D1::ColorF(col.r, col.g, col.b, 0.28f) },
            { 1.f,  D2D1::ColorF(col.r, col.g, col.b, 0.f) } };
        ID2D1GradientStopCollection* bs = nullptr;
        if (SUCCEEDED(gDC->CreateGradientStopCollection(st, 3, &bs))) {
            gDC->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 0), 300.f, 300.f), bs, &gBlob[i]);
            bs->Release();
        }
    }
}
static void FreeBackdropRes() {
    VidFree();
    SafeRelease(gLogoBmp);
    SafeRelease(gVignette); SafeRelease(gSweep); SafeRelease(gAccentBr); SafeRelease(gScrimL); SafeRelease(gScrimB);
    SafeRelease(gBgBase);
    for (int i = 0; i < 5; i++) SafeRelease(gBlob[i]);
}
static void PaintBackdrop(float w, float h, float t) {
    if (gBgBase) gDC->FillRectangle(D2D1::RectF(0, 0, w, h), gBgBase);
    else gDC->Clear(D2D1::ColorF(0.06f, 0.07f, 0.11f, 1.f));

    // See-through: how brightly the backdrop shows. Copperframe runs its art at
    // brightness .55; the default here lands in the same place.
    const float dim = 0.06f + (1.f - S.glassAmt / 100.f) * 0.40f;

    VidUpload();
    if (gVidBmp) {
        // a slow, barely-there drift so the picture breathes with the parallax
        float k = 1.03f;
        D2D1_SIZE_F sz = gVidBmp->GetSize();
        float sc = (std::max)(w / sz.width, h / sz.height) * k;
        float dw = sz.width * sc, dh = sz.height * sc;
        float ox = (w - dw) / 2.f + gPx * 0.6f, oy = (h - dh) / 2.f + gPy * 0.6f;
        gDC->DrawBitmap(gVidBmp, D2D1::RectF(ox, oy, ox + dw, oy + dh), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        if (gVignette) {
            gVignette->SetCenter(D2D1::Point2F(w / 2, h / 2));
            gVignette->SetRadiusX(w * 0.78f); gVignette->SetRadiusY(h * 0.92f);
            gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(w / 2, h / 2), w * 0.78f, h * 0.92f), gVignette);
        }
        gDC->FillRectangle(D2D1::RectF(0, 0, w, h), B(D2D1::ColorF(0.01f, 0.012f, 0.02f, dim)));
        return;
    }
    // no video (yet): a quiet animated field so the glass still has something to bend
    for (int i = 0; i < 11; i++) {
        ID2D1RadialGradientBrush* br = gBlob[i % 5];
        if (!br) continue;
        float depth = 0.4f + 0.6f * LqHash(i, 21);        // nearer blobs travel further
        float sp = 0.045f + 0.030f * LqHash(i, 11);
        float px = 0.5f + 0.56f * sinf(t * sp + i * 2.13f + LqHash(i, 3) * 6.28f);
        float py = 0.5f + 0.50f * cosf(t * sp * 1.27f + i * 1.71f + LqHash(i, 4) * 6.28f);
        float R = (0.34f + 0.30f * LqHash(i, 5)) * (std::min)(w, h) * 1.6f;
        float op = 0.32f + 0.24f * (0.5f + 0.5f * sinf(t * 0.19f + i));
        float bx = px * w + gPx * depth, by = py * h + gPy * depth;
        br->SetCenter(D2D1::Point2F(bx, by));
        br->SetGradientOriginOffset(D2D1::Point2F(0, 0));
        br->SetRadiusX(R); br->SetRadiusY(R);
        br->SetOpacity(Clamp01(op));
        gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(bx, by), R, R), br);
    }
    if (gSweep) {                                     // a slow band of light across the whole scene
        float k = fmodf(t * 0.045f, 1.6f) - 0.3f;
        gSweep->SetStartPoint(D2D1::Point2F((k - 0.35f) * w, 0));
        gSweep->SetEndPoint(D2D1::Point2F((k + 0.35f) * w, h));
        gDC->FillRectangle(D2D1::RectF(0, 0, w, h), gSweep);
    }
    if (gVignette) {
        gVignette->SetCenter(D2D1::Point2F(w / 2, h / 2));
        gVignette->SetRadiusX(w * 0.78f); gVignette->SetRadiusY(h * 0.92f);
        gDC->FillEllipse(D2D1::Ellipse(D2D1::Point2F(w / 2, h / 2), w * 0.78f, h * 0.92f), gVignette);
    }
    if (dim > 0.01f) gDC->FillRectangle(D2D1::RectF(0, 0, w, h), B(D2D1::ColorF(0, 0, 0, dim)));
}

// ================================================================== glass panels
// Each card is a slab of liquid glass: the backdrop behind it is blurred, made a
// touch richer, and bent hard at the rim by a displacement map built from the
// pane's signed distance field, with grain, a top sheen and a bottom shade.
static ID2D1Bitmap1* gGlBack = nullptr;      // this frame's backdrop, kept to bend
static ID2D1Bitmap1* gGlMap = nullptr;       // the bend map, one cell per 2 DIPs
static ID2D1Bitmap1* gGlMapFull = nullptr;   // the same map drawn up to full size
static ID2D1Bitmap1* gGlNoise = nullptr;
static ID2D1Effect* gGlSat = nullptr, * gGlDisp = nullptr;   // optional: colour lift, bent rim
static const int GL_LEVELS = 6;
static ID2D1Bitmap1* gGlLv[GL_LEVELS] = {};  // the backdrop halved again and again
static UINT32 gGlLvW[GL_LEVELS] = {}, gGlLvH[GL_LEVELS] = {};
static ID2D1Bitmap1* gGlBlurFull = nullptr;  // the frosted backdrop at full size
static ID2D1BitmapBrush1* gGlBmpBr = nullptr;// used when the GPU gives no effects
static ID2D1Brush* gGlUse = nullptr;         // whichever brush the panes fill with this frame
static bool gGlResMade = false;
static ID2D1BitmapBrush1* gGlNoiseBr = nullptr;
static ID2D1ImageBrush* gGlBr = nullptr;
static ID2D1LinearGradientBrush* gGlSheen = nullptr, * gGlDepth = nullptr, * gGlShine = nullptr;
static bool gGlFrame = false;                // glass is usable this frame

struct GlPane { float x, y, w, h, r, k; };
static std::vector<GlPane> gGlPanes, gGlPrev;
static std::vector<UINT32> gGlMapPx;
static unsigned long long gGlKey = 1;
static int gGlMW = 0, gGlMH = 0;
static bool gGlMapDirty = true;
static const float GL_CELL = 2.f, GL_MAXOFF = 140.f;

static void GlFree() {
    SafeRelease(gGlBack); SafeRelease(gGlMap); SafeRelease(gGlMapFull); SafeRelease(gGlNoise);
    SafeRelease(gGlBlurFull);
    for (int i = 0; i < GL_LEVELS; i++) { SafeRelease(gGlLv[i]); gGlLvW[i] = gGlLvH[i] = 0; }
    SafeRelease(gGlSat); SafeRelease(gGlDisp);
    SafeRelease(gGlNoiseBr); SafeRelease(gGlBr); SafeRelease(gGlBmpBr);
    SafeRelease(gGlSheen); SafeRelease(gGlDepth); SafeRelease(gGlShine);
    gGlUse = nullptr; gGlResMade = false;
    gGlKey = 1; gGlMW = gGlMH = 0; gGlMapDirty = true; gGlFrame = false;
}
// Frost level, tint and grain for each look. A level of n means the backdrop
// was halved n times before being scaled back up: 3 is soft, 5 is heavy frost.
// Frost is continuous - the next level is blended in by the fraction.
static void GlLook(float& level, D2D1_COLOR_F& tint, float& grain) {
    const float f = Clampf(S.glassFrost / 100.f, 0.f, 1.f);
    switch (S.glassLook) {
    case 0:  level = 0.6f + 1.2f * f; tint = D2D1::ColorF(1, 1, 1, 0.f);                  grain = 0.f;  break;  // clear
    case 2:  level = 4.2f + 1.6f * f; tint = D2D1::ColorF(0.039f, 0.039f, 0.063f, 0.42f); grain = 0.8f; break;  // thick
    case 3: {                                                                                                     // tinted
        unsigned tc = (unsigned)S.glassTint;
        level = 3.4f + 2.0f * f;
        tint = D2D1::ColorF(((tc >> 16) & 255) / 255.f, ((tc >> 8) & 255) / 255.f, (tc & 255) / 255.f,
            0.18f + 0.3f * ((tc >> 24) / 255.f));
        grain = 1.f;
        break;
    }
    default: level = 3.4f + 2.0f * f; tint = D2D1::ColorF(1, 1, 1, 0.06f);                grain = 1.f;  break;  // regular
    }
    level += log2f((std::max)(1.f, gS));      // each level halves pixels: keep the frost the same size on any screen
    level = Clampf(level, 0.f, (float)GL_LEVELS - 0.01f);
}

// The effect CLSIDs are only declared in d2d1effects.h - their definitions sit
// in dxguid.lib, which MSVC does not link by default (LNK2001). Spelling them
// out here keeps the project to the libraries named above and nothing else.
static const GUID kFxColor  = { 0x921f03d6, 0x641c, 0x47df, { 0x85, 0x2d, 0xb4, 0xbb, 0x61, 0x53, 0xae, 0x11 } };  // colour matrix
static const GUID kFxDisp   = { 0xedc48364, 0x0417, 0x4111, { 0x94, 0x50, 0x43, 0x84, 0x5f, 0xa9, 0xf8, 0x90 } };  // displacement map

// The blur itself never depends on an effect: it is a chain of plain bitmap
// draws, so it frosts the same on AMD, NVIDIA, Intel and Microsoft's software
// renderer. Effects only add the colour lift and the bent rim, and if a GPU
// won't make them the glass simply goes without.
static bool GlMakeRes(D2D1_SIZE_U ps, float dpi) {
    if (!gGlResMade) {
        gGlResMade = true;
        if (SUCCEEDED(gDC->CreateEffect(kFxColor, &gGlSat)) && gGlSat) {
            const float s2 = 1.18f, lr = 0.2126f, lg = 0.7152f, lb = 0.0722f, b0 = 0.025f;
            D2D1_MATRIX_5X4_F m = D2D1::Matrix5x4F(
                lr * (1 - s2) + s2, lr * (1 - s2),      lr * (1 - s2),      0,
                lg * (1 - s2),      lg * (1 - s2) + s2, lg * (1 - s2),      0,
                lb * (1 - s2),      lb * (1 - s2),      lb * (1 - s2) + s2, 0,
                0, 0, 0, 1,
                b0, b0, b0, 0);
            gGlSat->SetValue(D2D1_COLORMATRIX_PROP_COLOR_MATRIX, m);
        } else SafeRelease(gGlSat);
        if (SUCCEEDED(gDC->CreateEffect(kFxDisp, &gGlDisp)) && gGlDisp) {
            gGlDisp->SetValue(D2D1_DISPLACEMENTMAP_PROP_X_CHANNEL_SELECT, D2D1_CHANNEL_SELECTOR_R);
            gGlDisp->SetValue(D2D1_DISPLACEMENTMAP_PROP_Y_CHANNEL_SELECT, D2D1_CHANNEL_SELECTOR_G);
            if (gGlSat) gGlDisp->SetInputEffect(0, gGlSat);
        } else SafeRelease(gGlDisp);

        const int N = 128;                                    // grain tile
        std::vector<UINT32> np((size_t)N * N);
        for (int i = 0; i < N * N; i++) {
            float v = LqHash(i, 77) * 2.f - 1.f;
            UINT32 a = (UINT32)lroundf(fabsf(v) * 0.09f * 255.f);
            np[i] = (a << 24) | (v > 0 ? ((a << 16) | (a << 8) | a) : 0u);
        }
        gDC->CreateBitmap(D2D1::SizeU(N, N), np.data(), N * 4,
            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi), &gGlNoise);
        if (gGlNoise)
            gDC->CreateBitmapBrush(gGlNoise,
                D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR), &gGlNoiseBr);

        ID2D1GradientStopCollection* gs = nullptr;
        D2D1_GRADIENT_STOP sh[2] = { { 0.f, D2D1::ColorF(1, 1, 1, 1) }, { 1.f, D2D1::ColorF(1, 1, 1, 0) } };
        if (SUCCEEDED(gDC->CreateGradientStopCollection(sh, 2, &gs))) {
            gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 1)), gs, &gGlSheen);
            gs->Release();
        }
        D2D1_GRADIENT_STOP dp[2] = { { 0.f, D2D1::ColorF(0, 0, 0, 0) }, { 1.f, D2D1::ColorF(0, 0, 0, 1) } };
        if (SUCCEEDED(gDC->CreateGradientStopCollection(dp, 2, &gs))) {
            gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(0, 1)), gs, &gGlDepth);
            gs->Release();
        }
        D2D1_GRADIENT_STOP sw[3] = { { 0.f, D2D1::ColorF(1, 1, 1, 0) }, { 0.5f, D2D1::ColorF(1, 1, 1, 0.16f) }, { 1.f, D2D1::ColorF(1, 1, 1, 0) } };
        if (SUCCEEDED(gDC->CreateGradientStopCollection(sw, 3, &gs))) {
            gDC->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties(D2D1::Point2F(0, 0), D2D1::Point2F(1, 0)), gs, &gGlShine);
            gs->Release();
        }
    }
    if (!gGlBack || gGlBack->GetPixelSize().width != ps.width || gGlBack->GetPixelSize().height != ps.height) {
        SafeRelease(gGlBack); SafeRelease(gGlBr); SafeRelease(gGlBmpBr); SafeRelease(gGlMapFull); SafeRelease(gGlBlurFull);
        for (int i = 0; i < GL_LEVELS; i++) { SafeRelease(gGlLv[i]); gGlLvW[i] = gGlLvH[i] = 0; }
        gGlMapDirty = true;
        D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
        gDC->CreateBitmap(ps, nullptr, 0, bp, &gGlBack);
        gDC->CreateBitmap(ps, nullptr, 0, bp, &gGlMapFull);   // same size, so they line up pixel for pixel
        gDC->CreateBitmap(ps, nullptr, 0, bp, &gGlBlurFull);
        UINT32 w = ps.width, h = ps.height;
        for (int i = 0; i < GL_LEVELS; i++) {                  // each level half the one before
            w = (std::max)(1u, (w + 1) / 2); h = (std::max)(1u, (h + 1) / 2);
            gDC->CreateBitmap(D2D1::SizeU(w, h), nullptr, 0, bp, &gGlLv[i]);
            gGlLvW[i] = w; gGlLvH[i] = h;
        }
    }
    return gGlBack && gGlBlurFull && gGlLv[GL_LEVELS - 1];
}

// How far each spot of each pane bends what is behind it. Rebuilt only when the
// panes move, which is why dragging a slider stays cheap.
static void GlBuildMap(float ww, float wh) {
    int mw = (std::max)(8, (int)ceilf(ww / GL_CELL)), mh = (std::max)(8, (int)ceilf(wh / GL_CELL));
    unsigned long long key = 1469598103934665603ULL ^ (unsigned long long)(mw * 7919 + mh);
    for (auto& p : gGlPrev) {
        float v[6] = { p.x, p.y, p.w, p.h, p.r, p.k * 50.f };
        for (float f : v) { key ^= (unsigned long long)(long long)lroundf(f * 2.f); key *= 1099511628211ULL; }
    }
    if (key == gGlKey && gGlMap) return;
    gGlKey = key; gGlMapDirty = true;
    if (mw != gGlMW || mh != gGlMH) { gGlMW = mw; gGlMH = mh; SafeRelease(gGlMap); }
    gGlMapPx.assign((size_t)mw * mh, 0xFF808080u);

    const float A = 0.7f, Bc = 2.3f, D = 6.9f, lnCE = logf(5.2f * 2.718281828459045f);
    for (auto& p : gGlPrev) {
        const float fp = p.k;
        float Rn = Clampf((std::min)(p.w, p.h) * 0.5f, 14.f, 48.f);
        float band = Rn * (std::min)(0.6f, 0.32f + 0.07f * (std::max)(0.f, fp - 1.f));
        int i0 = (std::max)(0, (int)floorf(p.x / GL_CELL)), i1 = (std::min)(mw - 1, (int)ceilf((p.x + p.w) / GL_CELL));
        int j0 = (std::max)(0, (int)floorf(p.y / GL_CELL)), j1 = (std::min)(mh - 1, (int)ceilf((p.y + p.h) / GL_CELL));
        float cx = p.x + p.w / 2, cy = p.y + p.h / 2;
        float r = (std::min)(p.r, (std::min)(p.w, p.h) / 2), hx = p.w / 2 - r, hy = p.h / 2 - r;
        for (int j = j0; j <= j1; j++) for (int i = i0; i <= i1; i++) {
            float px = (i + 0.5f) * GL_CELL - cx, py = (j + 0.5f) * GL_CELL - cy;
            float qx = fabsf(px) - hx, qy = fabsf(py) - hy;
            float sx = px < 0 ? -1.f : 1.f, sy = py < 0 ? -1.f : 1.f;
            float ox = (std::max)(qx, 0.f), oy = (std::max)(qy, 0.f), ol = sqrtf(ox * ox + oy * oy);
            float sdf = ol + (std::min)((std::max)(qx, qy), 0.f) - r;
            if (sdf > 0.f) continue;
            size_t k = (size_t)j * mw + i;
            float dist = -sdf;
            if (dist >= band) { gGlMapPx[k] = 0xFF808080u; continue; }
            float nx, ny;
            if (qx > 0 && qy > 0 && ol > 1e-4f) { nx = ox / ol * sx; ny = oy / ol * sy; }
            else if (qx > qy) { nx = sx; ny = 0.f; }
            else { nx = 0.f; ny = sy; }
            float f = 1.f - Bc * expf((-D * (dist / Rn) - A) * lnCE);
            float s = powf((std::max)(1e-3f, f), fp);
            float off = (std::min)(GL_MAXOFF, (1.f - s) * Rn);
            float dx = -nx * off, dy = -ny * off;          // the rim stretches what is behind it
            UINT32 rr = (UINT32)Clampi((int)lroundf(127.5f + dx / (2.f * GL_MAXOFF) * 255.f), 0, 255);
            UINT32 gg = (UINT32)Clampi((int)lroundf(127.5f + dy / (2.f * GL_MAXOFF) * 255.f), 0, 255);
            gGlMapPx[k] = 0xFF000000u | (rr << 16) | (gg << 8) | 0x80u;
        }
    }
    if (!gGlMap)
        gDC->CreateBitmap(D2D1::SizeU(mw, mh), gGlMapPx.data(), (UINT32)mw * 4,
            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_NONE,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f / GL_CELL, 96.f / GL_CELL), &gGlMap);
    else
        gGlMap->CopyFromMemory(nullptr, gGlMapPx.data(), (UINT32)mw * 4);
}

// With this frame's backdrop in gGlBack: frost it, bend it, and build the brush
// the panes fill with.
static bool GlPrepare(float ww, float wh) {
    GlBuildMap(ww, wh);
    // An effect input's own DPI is not applied, so the map is drawn up to full
    // size first by DIP rectangle. Fed in directly it covered only the top-left
    // quarter of the window and everything else got a fixed shift.
    if (gGlMap && gGlMapFull && gGlMapDirty) {
        ID2D1Image* cur = nullptr; gDC->GetTarget(&cur);
        gDC->SetTarget(gGlMapFull);
        gDC->Clear(D2D1::ColorF(0.5f, 0.5f, 0.5f, 1.f));
        gDC->DrawBitmap(gGlMap, D2D1::RectF(0, 0, gGlMW * GL_CELL, gGlMH * GL_CELL), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        gDC->SetTarget(cur); SafeRelease(cur);
        gGlMapDirty = false;
    }
    gGlPrev.swap(gGlPanes); gGlPanes.clear();

    float level, grain; D2D1_COLOR_F tint;
    GlLook(level, tint, grain);
    int n = (int)level;
    float frac = level - (float)n;
    int need = (std::min)(GL_LEVELS, n + (frac > 0.01f ? 1 : 0));

    ID2D1Image* keep = nullptr; gDC->GetTarget(&keep);
    // halve, halve, halve: at exactly 2:1 a linear sample is the average of four
    // pixels, so every step is a true box filter and the video never shimmers
    ID2D1Bitmap1* src = gGlBack;
    for (int i = 0; i < need; i++) {
        gDC->SetTarget(gGlLv[i]);
        gDC->DrawBitmap(src, D2D1::RectF(0, 0, gGlLvW[i] / gS, gGlLvH[i] / gS), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        src = gGlLv[i];
    }
    // ...then back up to full size, smoothly, blending the next level in by the fraction
    gDC->SetTarget(gGlBlurFull);
    ID2D1Bitmap1* base = (n <= 0) ? gGlBack : gGlLv[n - 1];
    D2D1_RECT_F full = D2D1::RectF(0, 0, ww, wh);
    gDC->DrawBitmap(base, &full, 1.f, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
    if (frac > 0.01f && n < GL_LEVELS)
        gDC->DrawBitmap(gGlLv[n], &full, frac, D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
    gDC->SetTarget(keep); SafeRelease(keep);

    gGlUse = nullptr;
    // colour lift and bent rim, where the GPU gave us the effects
    if (gGlSat) {
        gGlSat->SetInput(0, gGlBlurFull);
        ID2D1Effect* last = gGlSat;
        if (gGlDisp && gGlMapFull && S.glassRefr > 0) {
            gGlDisp->SetInput(1, gGlMapFull);
            gGlDisp->SetValue(D2D1_DISPLACEMENTMAP_PROP_SCALE, 2.f * GL_MAXOFF);
            last = gGlDisp;
        }
        ID2D1Image* out = nullptr; last->GetOutput(&out);
        if (out) {
            if (!gGlBr)
                gDC->CreateImageBrush(out, D2D1::ImageBrushProperties(full,
                    D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_INTERPOLATION_MODE_LINEAR), &gGlBr);
            if (gGlBr) {
                gGlBr->SetImage(out);
                gGlBr->SetSourceRectangle(&full);
                gGlUse = gGlBr;
            }
            out->Release();
        }
    }
    if (!gGlUse) {                                           // no effects: the frosted bitmap as it is
        if (!gGlBmpBr)
            gDC->CreateBitmapBrush(gGlBlurFull,
                D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_CLAMP, D2D1_EXTEND_MODE_CLAMP, D2D1_INTERPOLATION_MODE_LINEAR), &gGlBmpBr);
        gGlUse = gGlBmpBr;
    }
    return gGlUse != nullptr;
}

// Fills a rounded rect with liquid glass. False when glass is unavailable, and
// the caller paints its own flat fill instead.
static bool GlassPanel(float x, float y, float w, float h, float r, bool shadow) {
    if (!gGlFrame || !gGlUse || w <= 2 || h <= 2) return false;
    // Square panes are the window's own chrome and join edge to edge, so they
    // get no bent rim: that is what drew dark bands where they met.
    if (r > 0.01f && gA > 0.05f) gGlPanes.push_back({ x + gCanX, y + gCanY, w, h, r, (std::max)(0.01f, S.glassRefr / 100.f) });
    if (shadow)
        for (int i = 4; i >= 1; --i)
            FillRR(x - i * 1.5f, y - i * 1.5f + 5, w + i * 3.f, h + i * 3.f, r + i * 1.5f, D2D1::ColorF(0, 0, 0, 0.045f));

    gGlUse->SetTransform(D2D1::Matrix3x2F::Translation(-(gOfsX + gCanX), -(gOfsY + gCanY)));
    gGlUse->SetOpacity(Clamp01(gA));
    if (r <= 0.01f) gDC->FillRectangle(Rc(x, y, w, h), gGlUse);
    else gDC->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), gGlUse);

    float level, grain; D2D1_COLOR_F tint;
    GlLook(level, tint, grain);
    FillRR(x, y, w, h, r, tint);
    float wash = 0.5f * (1.f - S.glassPanel / 100.f);                  // keeps text readable over a bright backdrop
    if (wash > 0.01f) FillRR(x, y, w, h, r, D2D1::ColorF(0.03f, 0.03f, 0.04f, wash));

    if (gGlNoiseBr && grain > 0.01f && S.glassGrain > 0) {
        gGlNoiseBr->SetTransform(D2D1::Matrix3x2F::Identity());
        gGlNoiseBr->SetOpacity(Clamp01(grain * S.glassGrain / 90.f * gA));
        if (r <= 0.01f) gDC->FillRectangle(Rc(x, y, w, h), gGlNoiseBr);
        else gDC->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), gGlNoiseBr);
    }
    if (r > 0.01f) {
        D2D1_ROUNDED_RECT shape = D2D1::RoundedRect(Rc(x, y, w, h), r, r);
        if (gGlSheen) {                                   // the top of the slab catches more light
            float sh = Clampf(h * 0.55f, 10.f, 34.f);
            gGlSheen->SetStartPoint(D2D1::Point2F(0, y));
            gGlSheen->SetEndPoint(D2D1::Point2F(0, y + sh));
            gGlSheen->SetOpacity(0.11f * gA);
            gDC->FillRoundedRectangle(shape, gGlSheen);
        }
        if (gGlDepth && h > 18.f) {                       // thickness: a shade along the bottom inside edge
            float dh = (std::min)(18.f, h * 0.3f);
            gGlDepth->SetStartPoint(D2D1::Point2F(0, y + h - dh));
            gGlDepth->SetEndPoint(D2D1::Point2F(0, y + h));
            gGlDepth->SetOpacity(0.16f * gA);
            gDC->FillRoundedRectangle(shape, gGlDepth);
        }
    }
    return true;
}
// A band of light that sweeps across glass as the mouse arrives, and back as it leaves.
static void GlassShine(float x, float y, float w, float h, float r, float t) {
    if (!gGlShine || !gGlFrame || t < 0.02f || t > 0.985f) return;
    float band = (std::min)(110.f, w * 0.35f + 30.f);
    float bx = x - band + (w + band * 2.f) * t;
    gGlShine->SetStartPoint(D2D1::Point2F(bx - band * 0.5f, y));
    gGlShine->SetEndPoint(D2D1::Point2F(bx + band * 0.5f, y + h * 0.35f));
    gGlShine->SetOpacity(Clamp01(sinf(t * 3.14159f) * 1.1f * gA));
    gDC->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), gGlShine);
}
// Falls back to a flat translucent card when the GPU gave us no effects.
static void Card(float x, float y, float w, float h, float r, bool shadow = true) {
    if (GlassPanel(x, y, w, h, r, shadow)) return;
    FillRR(x, y, w, h, r, D2D1::ColorF(0.04f, 0.045f, 0.06f, 0.62f));
    StrokeRR(x, y, w, h, r, Wa(0.10f), 1.f);
}

// ================================================================== widgets
// Immediate mode: each control draws itself and answers the mouse in one pass.
static bool  gMDown = false;                 // held
static bool  gMClick = false;                // pressed this frame
static float gWheel = 0.f;
static float gWheelAvail = 0.f;               // this frame's wheel, not yet claimed by a list
static int   gActive = 0;                    // id of the control being dragged
static bool  gDirty = false;                 // settings changed; written once the mouse is let go
static std::unordered_map<int, float> gHov;  // per-control hover 0..1

static std::unordered_map<int, float> gAnimv;    // per-control animated values
static ID2D1PathGeometry* gTri = nullptr;        // unit triangle, for play arrows

// Frame-rate independent approach: the same motion at 60 and 144 Hz.
static float Anim(int id, float target, float speed) {
    auto it = gAnimv.find(id);
    if (it == gAnimv.end()) { gAnimv[id] = target; return target; }
    float& v = it->second;
    v += (target - v) * (1.f - expf(-speed * gDt));
    if (fabsf(target - v) < 0.0005f) v = target;
    return v;
}
static void FillTri(float x, float y, float w, float h, const D2D1_COLOR_F& c) {
    if (!gTri) return;
    D2D1::Matrix3x2F cur; gDC->GetTransform(&cur);
    gDC->SetTransform(D2D1::Matrix3x2F::Scale(w, h) * D2D1::Matrix3x2F::Translation(x, y) * cur);
    gDC->FillGeometry(gTri, B(c));
    gDC->SetTransform(cur);
}
// A click sends a ring out from where the pointer was.
static int   gRipId = -1;
static float gRipT = 1.f, gRipX = 0.f, gRipY = 0.f;
static void RippleStart(int id) { gRipId = id; gRipT = 0.f; gRipX = gMx; gRipY = gMy; }
static void RippleDraw(int id, float x, float y, float w, float h) {
    if (gRipId != id || gRipT >= 1.f) return;
    gDC->PushAxisAlignedClip(Rc(x, y, w, h), D2D1_ANTIALIAS_MODE_ALIASED);
    float e = Ease(gRipT);
    float R = e * ((std::max)(w, h) * 1.25f);
    Circle(gRipX, gRipY, R, Wa(0.16f * (1.f - e)));
    gDC->PopAxisAlignedClip();
}
// Slides the drawing origin, and the pointer with it, so hit testing still lines up.
struct Shift {
    float smx, smy;
    Shift(float x, float y) : smx(gMx), smy(gMy) {
        gOfsX = x; gOfsY = y;
        gDC->SetTransform(D2D1::Matrix3x2F::Translation(x + gCanX, y + gCanY));
        gMx -= x; gMy -= y;
    }
    ~Shift() {
        gDC->SetTransform(D2D1::Matrix3x2F::Translation(gCanX, gCanY));
        gMx = smx; gMy = smy; gOfsX = gOfsY = 0.f;
    }
};

// A scrolling page sets a clip: rows scrolled out of view can't be hovered or clicked.
static bool  gClipOn = false;
static float gClipX = 0.f, gClipY = 0.f, gClipW = 0.f, gClipH = 0.f;
static bool In(float x, float y, float w, float h) {
    if (gClipOn && !(gMx >= gClipX && gMx <= gClipX + gClipW && gMy >= gClipY && gMy <= gClipY + gClipH)) return false;
    return gMx >= x && gMx <= x + w && gMy >= y && gMy <= y + h;
}

// ---- tooltips: anything can name itself; the one under the pointer shows after a moment
static std::wstring gTipCand;          // this frame's candidate
static std::wstring gTipText;          // what is showing (kept while it fades out)
static float gTipHold = 0.f, gTipA = 0.f;
static void TipRect(float x, float y, float w, float h, const std::wstring& t) {
    if (!t.empty() && In(x, y, w, h)) gTipCand = t;
}
static std::wstring gRowTip;           // the next settings row's tooltip
static void Tip(const std::wstring& t) { gRowTip = t; }
static float Hover(int id, bool over) {
    float& t = gHov[id];
    t = Clamp01(t + (over ? 1.f : -1.f) * gDt * 5.5f);
    return t;
}

// Copperframe's own palette, lifted from its :root block.
static const D2D1_COLOR_F kText    = D2D1::ColorF(0.957f, 0.937f, 0.914f, 1.f);  // #f4efe9
static const D2D1_COLOR_F kDim     = D2D1::ColorF(0.78f, 0.81f, 0.86f, 1.f);
static const D2D1_COLOR_F kFaint   = D2D1::ColorF(0.64f, 0.68f, 0.74f, 1.f);
// Copperframe's layout, but none of its copper: everything here is glass.
static const D2D1_COLOR_F kCopper  = D2D1::ColorF(0.88f, 0.91f, 0.96f, 1.f);
static const D2D1_COLOR_F kCopperB = D2D1::ColorF(0.97f, 0.98f, 1.00f, 1.f);
static const D2D1_COLOR_F kWarn    = D2D1::ColorF(0.941f, 0.416f, 0.416f, 1.f);  // #f06a6a
static const D2D1_COLOR_F kGood    = D2D1::ColorF(0.365f, 0.827f, 0.620f, 1.f);  // #5dd39e

static bool Button(int id, float x, float y, float w, float h, const std::wstring& label, int kind = 0, bool enabled = true) {
    bool over = enabled && In(x, y, w, h);
    float t = Hover(id, over);
    bool held = over && gMDown;
    // press squashes it a touch, hover lifts it: both eased, never a jump
    float press = Anim(id + 700000, held ? 1.f : 0.f, 22.f);
    float lift = t * 1.5f - press * 2.5f;
    x -= lift * 0.5f; y -= lift; w += lift; h += lift * 2.f;
    float r = (std::min)(14.f, h * 0.34f);

    if (kind == 1) {
        if (enabled) GlowRR(x, y, w, h, r, 0.35f + 0.5f * t);
        FillRR(x, y, w, h, r, Wa(enabled ? 0.14f + 0.08f * t : 0.04f));
        StrokeRR(x, y, w, h, r, Wa(enabled ? 0.18f + 0.12f * t : 0.06f), 1.2f);
    } else {
        FillRR(x, y, w, h, r, Wa(enabled ? 0.07f + 0.10f * t : 0.03f));
        StrokeRR(x, y, w, h, r, Wa(enabled ? 0.12f + 0.14f * t : 0.05f), 1.f);
    }
    RippleDraw(id, x, y, w, h);
    GlassShine(x, y, w, h, r, t);
    float px = kind == 1 ? 19.f : 12.5f;
    Txt(label, x, y, w, h, px, kind == 1 ? 3 : 1, enabled ? kText : kFaint, 1);
    if (over && gMClick) { RippleStart(id); return true; }
    return false;
}

// The one button that matters: a gradient slab that breathes, with a shimmer
// that crosses it on hover and an arrow that leans forward as you approach.
static bool PlayButton(int id, float x, float y, float w, float h, const std::wstring& label, bool enabled, bool accent) {
    bool over = enabled && In(x, y, w, h);
    float t = Hover(id, over);
    bool held = over && gMDown;
    float press = Anim(id + 700000, held ? 1.f : 0.f, 22.f);
    float lift = t * 2.2f - press * 3.2f;
    x -= lift * 0.5f; y -= lift; w += lift; h += lift * 2.f;
    float r = (std::min)(18.f, h * 0.30f);

    float breathe = enabled ? (0.5f + 0.5f * sinf(gTime * 1.7f)) : 0.f;
    if (enabled && accent) GlowRR(x, y, w, h, r, 0.30f + 0.25f * breathe + 0.55f * t);

    if (accent && gAccentBr && enabled) {
        gAccentBr->SetStartPoint(D2D1::Point2F(x, y));
        gAccentBr->SetEndPoint(D2D1::Point2F(x + w, y + h));
        gAccentBr->SetOpacity(Clamp01((0.90f + 0.08f * t) * gA));
        gDC->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), r, r), gAccentBr);
    } else {
        FillRR(x, y, w, h, r, Wa(enabled ? 0.08f + 0.10f * t : 0.03f));
    }
    StrokeRR(x, y, w, h, r, Wa(enabled ? 0.20f + 0.16f * t : 0.06f), 1.3f);
    RippleDraw(id, x, y, w, h);
    GlassShine(x, y, w, h, r, t);

    float tw = TextW(label, 20.f, 3);
    float gap = 20.f, ah = 20.f, aw = 16.f;
    float sx = x + (w - (tw + gap + aw)) / 2.f;
    float lean = t * 4.f;                       // the arrow edges forward under the pointer
    FillTri(sx + lean, y + (h - ah) / 2.f, aw, ah, enabled ? Wa(0.96f) : Wa(0.35f));
    Txt(label, sx + aw + gap, y, tw + 4.f, h, 20.f, 3, enabled ? kText : kFaint, 0);

    if (over && gMClick) { RippleStart(id); return true; }
    return false;
}

// One row of mutually exclusive choices.
static void Segmented(int id, float x, float y, float w, float h, const wchar_t* const* labels, int n, int& value) {
    FillRR(x, y, w, h, h * 0.5f, Wa(0.05f));
    StrokeRR(x, y, w, h, h * 0.5f, Wa(0.09f), 1.f);
    float cw = w / n;
    // the lit pill slides to the choice instead of jumping
    float sel = Anim(id + 300000, (float)Clampi(value, 0, n - 1), 17.f);
    FillRR(x + 3 + sel * cw, y + 3, cw - 6, h - 6, (h - 6) * 0.5f, Wa(0.17f));
    StrokeRR(x + 3 + sel * cw, y + 3, cw - 6, h - 6, (h - 6) * 0.5f, Wa(0.24f), 1.f);
    for (int i = 0; i < n; i++) {
        float cx = x + i * cw;
        bool over = In(cx, y, cw, h);
        float t = Hover(id * 100 + i, over);
        bool on = (value == i);
        if (!on && t > 0.01f) FillRR(cx + 3, y + 3, cw - 6, h - 6, (h - 6) * 0.5f, Wa(0.06f * t));
        float near_ = Clamp01(1.f - fabsf(sel - (float)i));      // text brightens as the pill arrives
        D2D1_COLOR_F c = D2D1::ColorF(
            kDim.r + (kText.r - kDim.r) * near_, kDim.g + (kText.g - kDim.g) * near_,
            kDim.b + (kText.b - kDim.b) * near_, 1.f);
        Txt(labels[i], cx, y, cw, h, 12.f, on ? 1 : 0, c, 1);
        if (over && gMClick && !on) { value = i; gDirty = true; }
    }
}

static void Toggle(int id, float x, float y, bool& v) {
    const float w = 46.f, h = 24.f;
    bool over = In(x, y, w, h);
    float t = Hover(id, over);
    float a = Anim(id + 500000, v ? 1.f : 0.f, 15.f);
    float sp = EaseOutBack(Clamp01(a));                       // slight overshoot at each end
    D2D1_COLOR_F off = Wa(0.09f + 0.05f * t);
    D2D1_COLOR_F on = Wa(0.38f + 0.10f * t);
    FillRR(x, y, w, h, h * 0.5f, D2D1::ColorF(
        off.r + (on.r - off.r) * a, off.g + (on.g - off.g) * a,
        off.b + (on.b - off.b) * a, off.a + (on.a - off.a) * a));
    StrokeRR(x, y, w, h, h * 0.5f, Wa(0.14f + 0.10f * t), 1.f);
    float kx = x + 3.f + (w - h) * sp;
    float kr = (h - 6.f) / 2.f * (1.f + 0.10f * t);
    if (a > 0.02f) Circle(kx + (h - 6.f) / 2.f, y + h / 2.f, kr * 1.9f, Wa(0.14f * a));
    Circle(kx + (h - 6.f) / 2.f, y + h / 2.f, kr, Wa(0.93f));
    if (over && gMClick) { v = !v; gDirty = true; }
}

// Drag anywhere on the track. Returns true while held, so the caller can show live values.
static bool Slider(int id, float x, float y, float w, float& value, float mn, float mx) {
    const float h = 22.f;
    bool over = In(x, y - 6.f, w, h + 12.f);
    float t = Hover(id, over);
    float cy = y + h / 2.f;
    bool grabbed = (gActive == id);
    float g = Anim(id + 800000, grabbed ? 1.f : 0.f, 18.f);
    float kRaw = Clamp01((value - mn) / (std::max)(0.0001f, mx - mn));
    float k = grabbed ? kRaw : Anim(id + 900000, kRaw, 20.f);   // eases when set from elsewhere
    FillRR(x, cy - 2.5f, w, 5.f, 2.5f, Wa(0.10f));
    FillRR(x, cy - 2.5f - g * 0.5f, w * k, 5.f + g, 2.5f + g * 0.5f,
        Wa(0.72f + 0.18f * g));
    float kr = 8.f + 1.5f * t + 2.2f * g;
    Circle(x + w * k, cy, kr + 6.f * g, Wa(0.22f * g));
    Circle(x + w * k, cy, kr, Wa(0.94f));
    if (over && gMClick) gActive = id;
    if (gActive == id) {
        if (!gMDown) gActive = 0;
        else {
            value = mn + (mx - mn) * Clamp01((gMx - x) / (std::max)(1.f, w));
            return true;
        }
    }
    return false;
}

// ================================================================== layout
// The shape of this screen follows Copperframe: a top bar with a centred tab
// pill, a full-bleed hero with the title and its actions at the bottom left,
// a tile carousel under it, and a status strip along the foot.
static int   gPage = 0;                      // 0 library 1 game 2 graphics 3 controls 4 performance 5 fixes 6 appearance
static float gScroll = 0.f, gScrollMax = 0.f, gScrollTarget = 0.f;
static int   gIdSeed = 0;
static int   NextId() { return ++gIdSeed; }

static void SetFullscreen(bool on);
static const float TOPBAR_H = 64.f;
static const float BOTBAR_H = 40.f;
static const float PAD_X = 40.f;

// ---- small pieces of Copperframe's vocabulary ----
static float MetaBadge(const std::wstring& t, float x, float y, const D2D1_COLOR_F& fg, bool danger = false) {
    float tw = TextW(t, 10.5f, 3), w = tw + 20.f, h = 22.f;
    FillRR(x, y, w, h, h * 0.5f, danger ? D2D1::ColorF(0.941f, 0.416f, 0.416f, 0.16f) : Wa(0.08f));
    StrokeRR(x, y, w, h, h * 0.5f, danger ? D2D1::ColorF(0.941f, 0.416f, 0.416f, 0.45f) : Wa(0.10f), 1.f);
    Txt(t, x, y, w, h, 10.5f, 3, fg, 1);
    return w;
}
static float PillBtn(int id, const std::wstring& t, float x, float y, bool active, bool* clicked = nullptr) {
    float tw = TextW(t, 11.5f, 3), w = tw + 26.f, h = 28.f;
    bool over = In(x, y, w, h);
    float ht = Hover(id, over);
    if (active) {
        FillRR(x, y, w, h, h * 0.5f, Wa(0.16f));
        StrokeRR(x, y, w, h, h * 0.5f, kCopper, 1.f);
    } else {
        FillRR(x, y, w, h, h * 0.5f, D2D1::ColorF(0.043f, 0.055f, 0.071f, 0.82f));
        StrokeRR(x, y, w, h, h * 0.5f, Wa(0.08f + 0.12f * ht), 1.f);
    }
    Txt(t, x, y, w, h, 11.5f, 3, active ? kCopperB : (ht > 0.5f ? kText : kDim), 1);
    if (clicked) *clicked = over && gMClick;
    return w;
}
static void Kicker(const std::wstring& t, float x, float y) {
    // 11px, weight 800, letter-spacing .16em - drawn by hand so the tracking is real
    float cx = x;
    for (size_t i = 0; i < t.size(); i++) {
        std::wstring ch(1, t[i]);
        Txt(ch, cx, y, 40.f, 14.f, 10.f, 3, kDim, 0);
        cx += TextW(ch, 10.f, 3) + 1.6f;
    }
}

// ---- top bar ----
static void Mark(float x, float y, float s) {
    float br = 0.5f + 0.5f * sinf(gTime * 1.3f);
    float gl = S.glow / 100.f * (0.25f + 0.25f * br);
    for (int i = 3; i >= 1; --i)
        FillRR(x - i * 2.f, y - i * 2.f, s + i * 4.f, s + i * 4.f, s * 0.30f + i * 2.f,
            D2D1::ColorF(1.f, 1.f, 1.f, 0.05f * gl));
    FillRR(x, y, s, s, s * 0.30f, Wa(0.13f));
    StrokeRR(x, y, s, s, s * 0.30f, Wa(0.26f), 1.2f);
    float lw = (std::max)(2.f, s * 0.12f);
    Line(x + s * 0.34f, y + s * 0.26f, x + s * 0.34f, y + s * 0.72f, Wa(0.95f), lw);
    Line(x + s * 0.34f, y + s * 0.72f, x + s * 0.70f, y + s * 0.72f, Wa(0.95f), lw);
}


// In the order people need them: play, set the game up, then the deeper stuff.
static const int kTabN = 7;
static const wchar_t* kTabs[kTabN] = { L"Library", L"Game", L"Graphics", L"Controls", L"Performance", L"Fixes", L"Appearance" };
static const wchar_t* kTabTips[kTabN] = {
    L"Home: what was found on this PC, and the Play button.",
    L"Console profile, frame rate, window mode, HDR, language and what happens at start-up.",
    L"Output size (4K, 1440p, 1080p...), DLSS / FSR, frame generation and quality - the same settings as the F10 menu.",
    L"Keyboard and mouse, Xbox or PlayStation controller, and how the camera feels.",
    L"Video memory budget, shader threads and loading. Only needed if the game stutters or runs out of memory.",
    L"One-click fixes for crashes, the log files, and where larp and the game are.",
    L"How this launcher looks: font, text size, interface size and the glass.",
};
static float gNavX0 = 0.f, gNavX1 = 0.f, gRightX0 = 0.f;   // for dragging the window by the empty bar

static void NavTabs() {
    float tw[kTabN], total = 0.f;
    for (int i = 0; i < kTabN; i++) { tw[i] = TextW(kTabs[i], 12.5f, 1) + 32.f; total += tw[i] + 6.f; }
    float groupW = total + 10.f, h = 38.f;
    float gx = (WW - groupW) / 2.f, gy = (TOPBAR_H - h) / 2.f;
    gNavX0 = gx; gNavX1 = gx + groupW;

    FillRR(gx, gy, groupW, h, h * 0.5f, Wa(0.05f));
    StrokeRR(gx, gy, groupW, h, h * 0.5f, Wa(0.09f), 1.f);

    float x = gx + 8.f;

    float xs[kTabN];
    for (int i = 0; i < kTabN; i++) { xs[i] = x; x += tw[i] + 6.f; }

    int sel = Clampi(gPage, 0, kTabN - 1);
    float ix = Anim(920001, xs[sel], 18.f), iw = Anim(920002, tw[sel], 18.f);
    float ph = h - 10.f, py = gy + 5.f;
    FillRR(ix, py, iw, ph, ph * 0.5f, Wa(0.17f));           // the lit tab is brighter glass
    StrokeRR(ix, py, iw, ph, ph * 0.5f, Wa(0.26f), 1.f);
    if (gGlSheen) {
        gGlSheen->SetStartPoint(D2D1::Point2F(0, py));
        gGlSheen->SetEndPoint(D2D1::Point2F(0, py + ph * 0.7f));
        gGlSheen->SetOpacity(Clamp01(0.13f * gA));
        gDC->FillRoundedRectangle(D2D1::RoundedRect(Rc(ix, py, iw, ph), ph * 0.5f, ph * 0.5f), gGlSheen);
    }
    for (int i = 0; i < kTabN; i++) {
        float e = Clamp01((gShowT - 0.08f - i * 0.05f) / 0.5f);
        if (e <= 0.f) continue;
        float sa = gA; gA = sa * Ease(e);
        float dy = (1.f - EaseOutBack(e)) * 10.f;
        bool over = In(xs[i], gy + dy, tw[i], h);
        float ht = Hover(910000 + i, over);
        bool on = gPage == i;
        if (!on && ht > 0.01f) FillRR(xs[i], gy + dy + 5.f, tw[i], ph, ph * 0.5f, Wa(0.06f * ht));
        float near_ = Clamp01(1.f - fabsf(ix - xs[i]) / (std::max)(30.f, tw[i]));
        D2D1_COLOR_F c = on ? kCopperB : D2D1::ColorF(
            kDim.r + (kText.r - kDim.r) * ht, kDim.g + (kText.g - kDim.g) * ht, kDim.b + (kText.b - kDim.b) * ht, 1.f);
        if (!on && near_ > 0.02f) c = D2D1::ColorF(c.r, c.g, c.b, 1.f);
        Txt(kTabs[i], xs[i], gy + dy, tw[i], h, 12.5f, 1, c, 1);
        TipRect(xs[i], gy, tw[i], h, kTabTips[i]);
        if (over && gMClick && !on) { gPage = i; gScrollTarget = 0.f; }
        gA = sa;
    }
}

static void TopBar() {
    Card(0, 0, WW, TOPBAR_H, 0.f, false);              // a slab of glass, not a painted strip
    Line(0, TOPBAR_H, WW, TOPBAR_H, Wa(0.07f), 1.f);

    float brandX = 74.f;
    if (ID2D1Bitmap* lg = Logo()) {                    // the logo is the mark
        D2D1_SIZE_U lp = lg->GetPixelSize();
        float lh = 42.f, lw = lh * (float)lp.width / (float)(std::max)(1u, lp.height);
        D2D1_RECT_F r = D2D1::RectF(28.f, (TOPBAR_H - lh) * 0.5f, 28.f + lw, (TOPBAR_H + lh) * 0.5f);
        gDC->DrawBitmap(lg, &r, Clamp01(gA), D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
        brandX = 28.f + lw + 12.f;
    } else Mark(32.f, (TOPBAR_H - 30.f) / 2.f, 30.f);
    TipRect(24.f, 8.f, brandX + 50.f, TOPBAR_H - 16.f, L"Larp Launcher - starts GTA VI through larp, the same way larp's own series-x.cmd does.");
    {   // brand, with the letter-spacing Copperframe uses
        float cx = brandX;
        const wchar_t* nm = L"LARP";
        for (const wchar_t* p = nm; *p; ++p) {
            std::wstring ch(1, *p);
            Txt(ch, cx, 0.f, 30.f, TOPBAR_H, 14.f, 3, kText, 0);
            cx += TextW(ch, 14.f, 3) + 2.4f;
        }
    }
    NavTabs();

    // right cluster: window buttons, the clock, an icon, the pad pill
    float rx = WW - 26.f;
    {   // close
        float s2 = 30.f; rx -= s2;
        float yy = (TOPBAR_H - s2) / 2.f;
        bool over = In(rx, yy, s2, s2);
        float ht = Hover(930010, over);
        if (ht > 0.01f) FillRR(rx, yy, s2, s2, 9.f, D2D1::ColorF(0.941f, 0.416f, 0.416f, 0.75f * ht));
        float cx = rx + s2 / 2.f, cy = TOPBAR_H / 2.f, e = 5.f;
        Line(cx - e, cy - e, cx + e, cy + e, Wa(0.72f + 0.25f * ht), 1.5f);
        Line(cx + e, cy - e, cx - e, cy + e, Wa(0.72f + 0.25f * ht), 1.5f);
        TipRect(rx, yy, s2, s2, gProc ? L"Close the launcher. The game keeps running." : L"Close the launcher (Esc).");
        if (over && gMClick) { gRunning = false; PostMessageW(hWnd, WM_CLOSE, 0, 0); }
        rx -= 4.f;
    }
    {   // minimise
        float s2 = 30.f; rx -= s2;
        float yy = (TOPBAR_H - s2) / 2.f;
        bool over = In(rx, yy, s2, s2);
        float ht = Hover(930011, over);
        if (ht > 0.01f) FillRR(rx, yy, s2, s2, 9.f, Wa(0.10f * ht));
        Line(rx + 10.f, TOPBAR_H / 2.f, rx + s2 - 10.f, TOPBAR_H / 2.f, Wa(0.72f + 0.25f * ht), 1.5f);
        TipRect(rx, yy, s2, s2, L"Minimise the launcher.");
        if (over && gMClick) ShowWindow(hWnd, SW_MINIMIZE);
        rx -= 14.f;
    }
    {
        SYSTEMTIME st; GetLocalTime(&st);
        int hr12 = st.wHour % 12; if (!hr12) hr12 = 12;
        wchar_t cb[32]; swprintf(cb, 32, L"%d:%02d %s", hr12, st.wMinute, st.wHour < 12 ? L"AM" : L"PM");
        float w = TextW(cb, 13.f, 1);
        rx -= w;
        Txt(cb, rx, 0, w + 4.f, TOPBAR_H, 13.f, 1, kText, 0);
        rx -= 14.f;
    }
    {   // fullscreen
        float s2 = 30.f; rx -= s2;
        float yy = (TOPBAR_H - s2) / 2.f;
        bool over = In(rx, yy, s2, s2);
        float ht = Hover(930002, over);
        if (ht > 0.01f) FillRR(rx, yy, s2, s2, 9.f, Wa(0.10f * ht));
        float cx = rx + s2 / 2.f, cy = TOPBAR_H / 2.f, e = 6.f, a = 3.2f;
        D2D1_COLOR_F ic = Wa(0.70f + 0.25f * ht);
        for (int k = 0; k < 4; k++) {                       // four corner brackets
            float sx = (k & 1) ? 1.f : -1.f, sy = (k & 2) ? 1.f : -1.f;
            if (gFull) {                                     // pointing in = leave fullscreen
                Line(cx + sx * e, cy + sy * e, cx + sx * (e - a), cy + sy * e, ic, 1.5f);
                Line(cx + sx * e, cy + sy * e, cx + sx * e, cy + sy * (e - a), ic, 1.5f);
            } else {
                Line(cx + sx * e, cy + sy * e, cx + sx * (e - a), cy + sy * e, ic, 1.5f);
                Line(cx + sx * e, cy + sy * e, cx + sx * e, cy + sy * (e - a), ic, 1.5f);
            }
        }
        if (!gFull) gDC->DrawRectangle(D2D1::RectF(cx - 2.f, cy - 1.5f, cx + 2.f, cy + 1.5f), B(Wa(0.35f + 0.3f * ht)), 1.f);
        TipRect(rx, yy, s2, s2, gFull ? L"Leave fullscreen (Esc, F11 or double-click the bar)." : L"Fullscreen (F11). Fits any screen size without stretching.");
        if (over && gMClick) SetFullscreen(!gFull);
        rx -= 10.f;
    }
    {   // controller pill: click to go to Controls
        static const wchar_t* names[4] = { L"Any controller", L"Keyboard", L"Xbox pad", L"DualSense" };
        const wchar_t* t = names[Clampi(S.controls, 0, 3)];
        float w = TextW(t, 11.5f, 1) + 26.f, h = 26.f, y = (TOPBAR_H - h) / 2.f;
        rx -= w;
        bool over = In(rx, y, w, h);
        float ht = Hover(930020, over);
        FillRR(rx, y, w, h, h * 0.5f, Wa(0.07f + 0.07f * ht));
        StrokeRR(rx, y, w, h, h * 0.5f, Wa(0.12f + 0.16f * ht), 1.f);
        Txt(t, rx, y, w, h, 11.5f, 1, ht > 0.4f ? kCopperB : kDim, 1);
        TipRect(rx, y, w, h, L"What you play with. Click to change it on the Controls tab.");
        if (over && gMClick) { gPage = 3; gScrollTarget = 0.f; }
    }
    gRightX0 = rx - 8.f;
}

// ---- bottom bar ----
static void BottomBar() {
    float y = WH - BOTBAR_H;
    Card(0, y, WW, BOTBAR_H, 0.f, false);
    Line(0, y, WW, y, Wa(0.07f), 1.f);

    std::wstring msg = gMessage, full;
    D2D1_COLOR_F c = gMessageKind == 2 ? kWarn : gMessageKind == 1 ? kCopperB : kDim;
    if (gProc) {                                     // live: what larp is doing right now
        msg = std::wstring(gPlayWindow ? L"Game running  " : L"Starting - building shaders  ") + Elapsed();
        if (!gPlayLine.empty()) msg += L"   |   " + gPlayLine;
        c = kDim;
        full = L"larp writes everything to logs\\play.log. The first launch builds shaders for several minutes with no picture - that is normal.";
    } else if (msg.empty()) {
        if (CanPlay()) msg = L"Ready to play.";
        else if (gScanBusy) msg = L"Looking for larp and the game...";
        else if (!gProblems.empty()) msg = gProblems[0];
    }
    if (full.empty()) full = msg;
    for (auto& ch : msg) if (ch == L'\n') ch = L' ';
    float msgW = (std::max)(200.f, WW - 32.f - 470.f);
    size_t cap = (size_t)(std::max)(30.f, msgW / 6.2f);
    if (msg.size() > cap) msg = msg.substr(0, cap - 3) + L"...";
    Txt(msg, 32.f, y, msgW, BOTBAR_H, 11.5f, 0, c, 0);
    TipRect(32.f, y, msgW, BOTBAR_H, full);

    struct Hint { const wchar_t* k; const wchar_t* t; };
    static const Hint hints[] = { { L"Tab", L"Switch tab" }, { L"Enter", L"Play" }, { L"F11", L"Fullscreen" }, { L"F5", L"Rescan" }, { L"Esc", L"Close" } };
    float x = WW - 32.f;
    for (int i = 4; i >= 0; --i) {
        float tw = TextW(hints[i].t, 10.5f, 0);
        x -= tw; Txt(hints[i].t, x, y, tw + 4.f, BOTBAR_H, 10.5f, 0, kFaint, 0);
        x -= 8.f;
        float kw = TextW(hints[i].k, 9.5f, 3) + 14.f;
        x -= kw;
        FillRR(x, y + (BOTBAR_H - 18.f) / 2.f, kw, 18.f, 6.f, Wa(0.06f));
        Txt(hints[i].k, x, y + (BOTBAR_H - 18.f) / 2.f, kw, 18.f, 9.5f, 3, kDim, 1);
        x -= 16.f;
    }
}

// ---- the toast: slides down under the bar, holds, fades ----
static void DrawToast() {
    if (gToast.empty() || gToastT > 4.4f) return;
    float tin = Clamp01(gToastT / 0.38f), tout = Clamp01((4.4f - gToastT) / 0.5f);
    float sa = gA;
    gA = Ease(tin) * Ease(tout);
    float tw = TextW(gToast, 13.f, 1);
    float w = tw + 76.f, h = 48.f;
    float x = (WW - w) * 0.5f, y = TOPBAR_H + 18.f;
    {
        Shift sh(0.f, -(1.f - EaseOutBack(tin)) * 22.f);   // the pane rests where it lands: no map rebuilds
        Card(x, y, w, h, h * 0.5f, true);
        D2D1_COLOR_F ic = gToastKind == 2 ? kWarn : kGood;
        float cx = x + 27.f, cy = y + h * 0.5f;
        Circle(cx, cy, 13.f, D2D1::ColorF(ic.r, ic.g, ic.b, 0.22f));
        Circle(cx, cy, 10.f, ic);
        if (gToastKind == 2) {
            Line(cx, cy - 5.f, cx, cy + 1.5f, D2D1::ColorF(0.05f, 0.05f, 0.07f, 1.f), 2.2f);
            Circle(cx, cy + 5.f, 1.4f, D2D1::ColorF(0.05f, 0.05f, 0.07f, 1.f));
        } else {
            Line(cx - 4.8f, cy + 0.2f, cx - 1.4f, cy + 3.8f, D2D1::ColorF(0.05f, 0.05f, 0.07f, 1.f), 2.2f);
            Line(cx - 1.4f, cy + 3.8f, cx + 5.f, cy - 3.6f, D2D1::ColorF(0.05f, 0.05f, 0.07f, 1.f), 2.2f);
        }
        Txt(gToast, x + 50.f, y, tw + 12.f, h, 13.f, 1, kText, 0);
    }
    gA = sa;
}

// ---- the tooltip: a small dark glass card by the pointer ----
static void DrawTip() {
    if (gTipCand.empty()) gTipHold = 0.f;
    else {
        if (gTipCand != gTipText) {
            bool warm = gTipA > 0.3f;                // moving between items: switch straight over
            gTipText = gTipCand;
            if (!warm) gTipHold = 0.f;
        }
        gTipHold += gDt;
    }
    bool want = !gTipCand.empty() && gTipHold > 0.45f && !gMDown;
    gTipA = Clamp01(gTipA + (want ? 9.f : -11.f) * gDt);
    if (gTipA < 0.01f || gTipText.empty()) return;

    const float px = 11.5f;
    float tw = (std::min)(330.f, TextW(gTipText, px, 0) + 2.f);
    float th = TextH(gTipText, px, 0, tw);
    float w = tw + 26.f, h = th + 18.f;
    float x = gMx + 14.f, y = gMy + 22.f;
    if (x + w > WW - 8.f) x = WW - 8.f - w;
    if (x < 8.f) x = 8.f;
    if (y + h > WH - 8.f) y = gMy - 12.f - h;
    if (y < 8.f) y = 8.f;
    float e = Ease(gTipA);
    y += (1.f - e) * 5.f;
    float sa = gA; gA = e;
    for (int i = 3; i >= 1; --i)
        FillRR(x - i * 1.5f, y + 3.f - i * 0.5f, w + i * 3.f, h + i * 2.f, 11.f + i, D2D1::ColorF(0, 0, 0, 0.09f));
    FillRR(x, y, w, h, 11.f, D2D1::ColorF(0.055f, 0.065f, 0.085f, 0.95f));
    if (gGlSheen) {
        gGlSheen->SetStartPoint(D2D1::Point2F(0, y));
        gGlSheen->SetEndPoint(D2D1::Point2F(0, y + (std::min)(h, 40.f)));
        gGlSheen->SetOpacity(Clamp01(0.10f * gA));
        gDC->FillRoundedRectangle(D2D1::RoundedRect(Rc(x, y, w, h), 11.f, 11.f), gGlSheen);
    }
    StrokeRR(x, y, w, h, 11.f, Wa(0.20f), 1.f);
    TxtWrap(gTipText, x + 13.f, y + 9.f, tw + 2.f, th + 4.f, px, 0, kText);
    gA = sa;
}

// ---- the library view: hero + carousel ----
static void TileArt(float x, float y, float w, float h, bool selected, bool hasArt) {
    float r = 16.f;
    if (hasArt && gVidBmp) {
        // the live video, cropped to a rounded tile
        ID2D1RoundedRectangleGeometry* geo = nullptr;
        gD2D->CreateRoundedRectangleGeometry(D2D1::RoundedRect(Rc(x, y, w, h), r, r), &geo);
        if (geo) gDC->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), geo), nullptr);
        D2D1_SIZE_F sz = gVidBmp->GetSize();
        float k = (std::max)(w / sz.width, h / sz.height);
        float dw = sz.width * k, dh = sz.height * k;
        gDC->DrawBitmap(gVidBmp, D2D1::RectF(x + (w - dw) / 2.f, y + (h - dh) / 2.f, x + (w - dw) / 2.f + dw, y + (h - dh) / 2.f + dh),
            Clamp01(gA), D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        for (int i = 0; i < 10; i++) {                           // scrim, so the label reads
            float t0 = i / 10.f;
            gDC->FillRectangle(Rc(x, y + h * (0.42f + 0.058f * i), w, h * 0.06f + 1.f),
                B(D2D1::ColorF(0.02f, 0.025f, 0.035f, 0.92f * t0 * t0)));
        }
        if (geo) { gDC->PopLayer(); geo->Release(); }
        StrokeRR(x, y, w, h, r, selected ? Wa(0.85f) : Wa(0.08f), 2.f);
        return;
    } else {
        FillRR(x, y, w, h, r, D2D1::ColorF(0.106f, 0.129f, 0.165f, 0.95f));
        Txt(L"L", x, y, w, h * 0.8f, 44.f, 3, Wa(0.22f), 1);
    }
    FillRR(x, y + h * 0.45f, w, h * 0.55f, 0.f, D2D1::ColorF(0.031f, 0.039f, 0.055f, 0.0f));
    for (int i = 0; i < 10; i++) {                           // scrim, so the label reads
        float t0 = i / 10.f;
        FillRR(x, y + h * (0.42f + 0.058f * i), w, h * 0.06f + 1.f, 0.f,
            D2D1::ColorF(0.031f, 0.039f, 0.055f, 0.92f * t0 * t0));
    }
    StrokeRR(x, y, w, h, r, selected ? kCopperB : Wa(0.08f), selected ? 2.f : 2.f);
}

static void PageLibrary() {
    const float left = PAD_X;
    const float botTop = WH - BOTBAR_H - 22.f;

    // ---------- hero ----------
    ID2D1Bitmap* logo = Logo();
    float logoH = 58.f, logoW = 0.f;
    if (logo) {
        D2D1_SIZE_U lp = logo->GetPixelSize();
        logoH = Clampf(WH * 0.15f, 92.f, 150.f);
        logoW = logoH * (float)lp.width / (float)(std::max)(1u, lp.height);
    }
    const float H = 160.f + logoH;                                  // badges, logo, path, pills, actions
    const float heroBottom = botTop - 212.f;
    float y = heroBottom - 38.f - H;
    std::wstring pth = gGameDir.empty()
        ? std::wstring(gScanBusy ? L"Looking for your game..." : L"Game not found yet - press Scan, or Add Game below")
        : GameExe();
    if (pth.size() > 90) pth = L"..." + pth.substr(pth.size() - 87);
    {   // a slab of glass under the title block: readable over any frame of the video
        float tw = logo ? logoW : TextW(L"Grand Theft Auto VI", 44.f, 3);
        tw = (std::max)(tw, TextW(pth, 12.f, 0));
        tw = (std::max)(tw, 740.f);                                 // room for the badge row and every button
        float cw = Clampf(tw + 64.f, 640.f, WW - 2.f * left + 48.f);
        Card(left - 24.f, y - 24.f, cw, H + 50.f, 24.f, true);
    }

    {   // badges: what the game's own MicrosoftGame.config says
        float x = left, w;
        w = MetaBadge(L"ROCKSTAR GAMES", x, y, kText);
        TipRect(x, y, w, 22.f, L"Grand Theft Auto VI, the Xbox Series build, run on Windows by larp."); x += w + 8.f;
        if (!gGameVer.empty()) {
            w = MetaBadge(L"V" + gGameVer, x, y, kText);
            TipRect(x, y, w, 22.f, L"The game's version, read from MicrosoftGame.config in the game folder."); x += w + 8.f;
        }
        if (!gTitleId.empty()) {
            w = MetaBadge(L"ID " + gTitleId, x, y, kText);
            TipRect(x, y, w, 22.f, L"The game's title ID. larp keeps its saves and settings under data\\" + gTitleId + L"."); x += w + 8.f;
        }
        if (gGpu.vendor) {
            static const wchar_t* vn[4] = { L"", L"NVIDIA", L"AMD", L"INTEL" };
            w = MetaBadge(vn[Clampi(gGpu.vendor, 0, 3)] + (gGpu.vramGB > 0 ? L" " + IntStr(gGpu.vramGB) + L" GB" : std::wstring()), x, y, kText);
            TipRect(x, y, w, 22.f, L"Your graphics card: " + gGpu.name + L". Auto picks the console profile from its memory.");
            x += w + 8.f;
        }
        if (!gLarpVer.empty()) {
            w = MetaBadge(L"LARP " + gLarpVer, x, y, kText);
            TipRect(x, y, w, 22.f, L"The larp package found: " + gLarpBuild);
            x += w + 8.f;
        }
        if (CanPlay()) {                                       // ready: a pill with a live green dot
            float w2 = TextW(L"READY", 10.5f, 3) + 34.f, h = 22.f;
            FillRR(x, y, w2, h, h * 0.5f, D2D1::ColorF(0.365f, 0.827f, 0.620f, 0.16f));
            StrokeRR(x, y, w2, h, h * 0.5f, D2D1::ColorF(0.365f, 0.827f, 0.620f, 0.55f), 1.f);
            float pulse = 0.5f + 0.5f * sinf(gTime * 2.2f);
            Circle(x + 13.f, y + h / 2.f, 3.5f + 3.f * pulse, D2D1::ColorF(0.365f, 0.827f, 0.620f, 0.25f * (1.f - pulse)));
            Circle(x + 13.f, y + h / 2.f, 3.5f, kGood);
            Txt(L"READY", x + 22.f, y, w2 - 26.f, h, 10.5f, 3, kGood, 0);
            TipRect(x, y, w2, h, L"larp.exe and the game were both found. Press Play.");
        }
    }
    y += 32.f;
    if (logo) {
        float e = Ease(Clamp01((gShowT - 0.15f) / 0.7f));          // the logo settles in
        float sc = 0.94f + 0.06f * e;
        float dw = logoW * sc, dh = logoH * sc;
        D2D1_RECT_F r = D2D1::RectF(left, y + (logoH - dh) * 0.5f, left + dw, y + (logoH - dh) * 0.5f + dh);
        gDC->DrawBitmap(logo, &r, Clamp01(gA * e), D2D1_INTERPOLATION_MODE_HIGH_QUALITY_CUBIC, nullptr, nullptr);
        TipRect(left, y, logoW, logoH, L"Grand Theft Auto VI");
    } else {
        Txt(L"Grand Theft Auto VI", left, y, 760.f, 58.f, 44.f, 3, kText, 0);
    }
    y += logoH + 8.f;
    Txt(pth, left, y, 900.f, 18.f, 12.f, 0, kDim, 0);
    TipRect(left, y, TextW(pth, 12.f, 0), 18.f, gGameDir.empty() ? std::wstring(L"The game folder is the one with game_scarlett_master.exe in it.")
                                                             : L"The game larp will run. Change it on the Fixes tab or with the tiles below.");
    y += 28.f;
    {   // quick choices - each one is the same setting as on the Game tab
        float x = left, w;
        bool hit = false;
        std::wstring con = S.preset == 0 ? std::wstring(L"Auto: Series ") + (AutoConsole()[7] == L'x' ? L"X" : L"S")
                                         : (S.preset == 2 ? L"Xbox Series X" : L"Xbox Series S");
        w = PillBtn(NextId(), con, x, y, true, &hit);
        TipRect(x, y, w, 28.f, L"Which Xbox the game thinks it is on. Series X looks sharper and needs more video memory; "
                               L"Series S is lighter and best for 6 to 12 GB cards. Auto picks for your card. Click to change.");
        if (hit) { S.preset = (S.preset + 1) % 3; gDirty = true; }
        x += w + 8.f;
        w = PillBtn(NextId(), std::wstring(kFps[Clampi(S.frameRate, 0, 2)]) + L" FPS", x, y, false, &hit);
        TipRect(x, y, w, 28.f, L"The frame rate the game aims for: 30, 40 or 60 (the game's own is 30). Saved in larp's options.ini. Click to change.");
        if (hit) { S.frameRate = (S.frameRate + 1) % 3; gDirty = true; }
        x += w + 8.f;
        static const wchar_t* dmn[3] = { L"Windowed", L"Borderless", L"Fullscreen" };
        w = PillBtn(NextId(), dmn[Clampi(S.displayMode, 0, 2)], x, y, false, &hit);
        TipRect(x, y, w, 28.f, L"How the game's window opens. Windowed is larp's default; Borderless fills the screen and alt-tabs cleanly. Click to change.");
        if (hit) { S.displayMode = (S.displayMode + 1) % 3; gDirty = true; }
        x += w + 8.f;
        w = PillBtn(NextId(), S.skipIntro ? L"Skip intro" : L"Play intro", x, y, false, &hit);
        TipRect(x, y, w, 28.f, L"Skip intro goes straight to the menu, like larp's own launcher does. Click to change.");
        if (hit) { S.skipIntro = !S.skipIntro; gDirty = true; }
        x += w + 8.f;
        if (!gRoot.empty() && !gProc) {
            bool on = KeroOn();
            w = PillBtn(NextId(), on ? L"Mod menu: on" : L"Mod menu: off", x, y, on, &hit);
            TipRect(x, y, w, 28.f, on ? std::wstring(L"Kerosene loads with the game - F5 opens it. Click to turn it off.")
                                      : KeroInstalled() ? std::wstring(L"Kerosene is off. Click to turn it on.")
                                      : std::wstring(L"Kerosene mod menu. Download Kerosene-...-larp.zip, then click - it finds the zip, checks it and installs it."));
            if (hit) { if (on) KeroSet(false); else KeroTurnOn(hWnd); }
            x += w + 8.f;
        }
        if (gMigrState == 1) {
            w = PillBtn(NextId(), L"Moving to larp " + gMigrVer + L"...", x, y, true, &hit);
            TipRect(x, y, w, 28.f, L"Copying your saves, settings and shader cache into the new larp folder.");
        } else if (!gNewVer.empty() && !gProc) {
            w = PillBtn(NextId(), L"Update to larp " + gNewVer, x, y, true, &hit);
            TipRect(x, y, w, 28.f, L"A newer larp is next to this one:\n" + gNewRoot +
                L"\nClick to switch to it. Your saves (data), shader cache, game folder, keys (controls.ini) and options.ini values come across, as larp's README says to do. The old folder is left in place.");
            if (hit) StartMigration();
        }
    }
    y += 42.f;
    {   // actions
        float x = left;
        if (gProc) {
            float rw = 236.f;
            FillRR(x, y, rw, 50.f, 25.f, Wa(0.08f));
            StrokeRR(x, y, rw, 50.f, 25.f, Wa(0.16f), 1.f);
            for (int i = 0; i < 3; i++) {                              // a soft spinner
                float a = gTime * 4.f + i * 2.094f;
                Circle(x + 25.f + cosf(a) * 7.f, y + 25.f + sinf(a) * 7.f, 2.4f, Wa(0.35f + 0.2f * i));
            }
            Txt(std::wstring(gPlayWindow ? L"Running  " : L"Building shaders  ") + Elapsed(), x + 44.f, y, rw - 52.f, 50.f, 13.5f, 3, kText, 0);
            TipRect(x, y, rw, 50.f, gPlayWindow ? std::wstring(L"The game is open. Close it normally to come back here.")
                                                : L"First launch builds shaders for several minutes before any picture shows - that is normal. Later launches are much faster.");
            x += rw + 12.f;
            bool armed = gTime - gStopArm < 3.f;
            if (Button(NextId(), x, y + 3.f, 150.f, 44.f, armed ? L"Click to confirm" : L"Stop game", armed ? 1 : 0)) {
                if (armed) StopGame(); else gStopArm = gTime;
            }
            TipRect(x, y + 3.f, 150.f, 44.f, L"Force the game closed if it is stuck. Asks for a second click.");
            x += 162.f;
            if (Button(NextId(), x, y + 3.f, 120.f, 44.f, L"Open log")) ShellExecuteW(nullptr, L"open", PlayLog().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            TipRect(x, y + 3.f, 120.f, 44.f, L"Open logs\\play.log - everything larp prints while the game runs.");
        } else {
            float pw = TextW(L"Play", 16.f, 3) + 96.f;
            if (PlayButton(NextId(), x, y, pw, 50.f, L"Play", CanPlayForReal(), true)) StartGame();
            TipRect(x, y, pw, 50.f, CanPlay()
                ? L"Start the game. This runs larp exactly like its own launcher:\nlarp.exe " + PlayArgs()
                : (gProblems.empty() ? std::wstring() : gProblems[0]));
            x += pw + 12.f;
            if (Button(NextId(), x, y + 3.f, 150.f, 44.f, L"Game Options")) { gPage = 1; gScrollTarget = 0.f; }
            TipRect(x, y + 3.f, 150.f, 44.f, L"Console profile, frame rate, display and start-up options.");
            x += 162.f;
            if (Button(NextId(), x, y + 3.f, 120.f, 44.f, gScanBusy ? L"Scanning..." : (CanPlay() ? L"Rescan" : L"Scan"), 0, !gScanBusy)) StartDeepScan();
            TipRect(x, y + 3.f, 120.f, 44.f, L"Search this PC's drives for larp.exe and the game folder, and add them automatically (F5).");
            x += 132.f;
            if (gNvHeapHint && gGpu.vendor == 1) {
                if (Button(NextId(), x, y + 3.f, 190.f, 44.f, L"Run NVIDIA fix", 1)) RunNvFix();
                TipRect(x, y + 3.f, 190.f, 44.f, L"larp warned the NVIDIA shader heap is still at its default 512 MB, which can crash the game after loading. This raises it once (asks for administrator).");
            }
        }
    }

    // ---------- carousel ----------
    float cy = botTop - 190.f;
    Card(left - 24.f, cy - 18.f, WW - 2.f * left + 48.f, 222.f, 24.f, true);
    Kicker(L"GAME LIBRARY", left, cy);
    {
        const wchar_t* meta = gGameDir.empty() ? L"no title" : L"1 title";
        float mw = TextW(meta, 11.f, 1);
        Txt(meta, WW - PAD_X - mw, cy - 2.f, mw + 4.f, 14.f, 11.f, 1, kFaint, 0);
    }
    cy += 22.f;

    float tx = left;
    {   // the game tile
        const float tw = 172.f, th = 172.f;
        bool over = In(tx, cy, tw, th);
        float lift = Hover(940001, over);
        float pop = EaseOutBack(1.f - gAddedPulse) * gAddedPulse;     // a quick swell when added
        float sc = 1.f + 0.05f * lift + 0.10f * pop;
        float dw = tw * sc, dh = th * sc;
        float dx = tx - (dw - tw) / 2.f, dy = cy - (dh - th) / 2.f - 4.f * lift;
        if (lift > 0.02f)
            for (int i = 4; i >= 1; --i)
                FillRR(dx - i * 1.5f, dy + 6, dw + i * 3.f, dh + i * 3.f, 16.f + i * 1.5f, D2D1::ColorF(0, 0, 0, 0.09f * lift));
        if (gAddedPulse > 0.01f)                                   // a ring of light goes out from it
            StrokeRR(dx - 10.f * (1.f - gAddedPulse), dy - 10.f * (1.f - gAddedPulse),
                dw + 20.f * (1.f - gAddedPulse), dh + 20.f * (1.f - gAddedPulse), 20.f, D2D1::ColorF(0.365f, 0.827f, 0.620f, gAddedPulse), 3.f);
        TileArt(dx, dy, dw, dh, true, gVidBmp != nullptr);
        Txt(L"Grand Theft Auto VI", dx + 12.f, dy + dh - 44.f, dw - 24.f, 18.f, 12.f, 3, kText, 0);
        Txt(L"Rockstar Games", dx + 12.f, dy + dh - 26.f, dw - 24.f, 14.f, 9.5f, 0, kCopperB, 0);
        TipRect(tx, cy, tw, th, gGameDir.empty() ? std::wstring(L"Not added yet. Press Scan, or use the tiles to the right.")
                                                 : L"Added: " + gGameDir + L"\nThe green READY badge means Play will work.");
        tx += tw + 16.f;
    }
    for (int k = 0; k < 2; k++) {                            // the two dashed add tiles
        const float tw = 152.f, th = 172.f;
        int id = 940100 + k;
        bool over = In(tx, cy, tw, th);
        float ht = Hover(id, over);
        float dy = cy - 3.f * ht;
        FillRR(tx, dy, tw, th, 16.f, over ? Wa(0.10f) : D2D1::ColorF(0.071f, 0.086f, 0.114f, 0.55f));
        // a dashed edge, drawn by hand
        {
            D2D1_COLOR_F dc = over ? kCopper : Wa(0.16f);
            const float dash = 7.f, gap = 6.f, r = 16.f;
            for (float px = tx + r; px < tx + tw - r; px += dash + gap) {
                Line(px, dy, (std::min)(px + dash, tx + tw - r), dy, dc, 1.6f);
                Line(px, dy + th, (std::min)(px + dash, tx + tw - r), dy + th, dc, 1.6f);
            }
            for (float py = dy + r; py < dy + th - r; py += dash + gap) {
                Line(tx, py, tx, (std::min)(py + dash, dy + th - r), dc, 1.6f);
                Line(tx + tw, py, tx + tw, (std::min)(py + dash, dy + th - r), dc, 1.6f);
            }
        }
        D2D1_COLOR_F fg = over ? kCopperB : kDim;
        float cxm = tx + tw / 2.f, cym = dy + th / 2.f - 12.f;
        if (k == 0) {
            Line(cxm - 11.f, cym, cxm + 11.f, cym, fg, 2.f);
            Line(cxm, cym - 11.f, cxm, cym + 11.f, fg, 2.f);
        } else {
            StrokeRR(cxm - 13.f, cym - 10.f, 26.f, 20.f, 4.f, fg, 1.8f);
            Line(cxm - 13.f, cym - 10.f, cxm - 5.f, cym - 15.f, fg, 1.8f);
            Line(cxm - 4.f, cym, cxm + 4.f, cym, fg, 1.8f);
            Line(cxm, cym - 4.f, cxm, cym + 4.f, fg, 1.8f);
        }
        bool have = !gGameDir.empty();
        Txt(k == 0 ? (have ? L"Change exe" : L"Add Game (.exe)") : (have ? L"Change folder" : L"Add Game Folder"),
            tx, dy + th - 44.f, tw, 16.f, 11.f, 1, fg, 1);
        TipRect(tx, cy, tw, th, k == 0 ? L"Pick game_scarlett_master.exe yourself, if Scan didn't find it."
                                       : L"Pick the game folder yourself - the one with game_scarlett_master.exe inside.");
        if (over && gMClick) {
            std::wstring pick;
            bool got = (k == 0) ? PickExeFile(hWnd, pick) : PickFolder(hWnd, pick);
            if (got) {
                std::wstring dir = (k == 0) ? ParentOf(pick) : pick;
                if (IsGameFolder(dir)) { SetGameDir(dir); gMessage = L"Game added."; gMessageKind = 1; Toast(L"Added Grand Theft Auto VI", 1); }
                else { gMessage = L"That isn't the game - look for game_scarlett_master.exe."; gMessageKind = 2; Toast(L"That isn't the game - pick game_scarlett_master.exe", 2); }
                Preflight();
            }
        }
        tx += tw + 16.f;
    }

    if (gScanBusy) {                                         // the sweep, shown where the tiles are
        std::wstring where;
        EnterCriticalSection(&gScanCS);
        where = gScanWhere;
        LeaveCriticalSection(&gScanCS);
        float bx = tx + 8.f, bw = WW - PAD_X - bx;
        if (bw > 120.f) {
            Txt(L"Searching your drives...", bx, cy + 60.f, bw, 18.f, 11.5f, 1, kText, 0);
            Txt(where, bx, cy + 80.f, bw, 16.f, 9.5f, 0, kFaint, 0);
            float d = fmodf(gTime * 1.6f, 1.f);
            FillRR(bx, cy + 104.f, bw, 4.f, 2.f, Wa(0.08f));
            FillRR(bx + (bw - 70.f) * d, cy + 104.f, 70.f, 4.f, 2.f, Wa(0.42f));
        }
    }
}

// ---- shared scrolling panel for the other views ----
static float gRowY = 0.f, gRowL = 0.f, gRowW = 0.f, gRowTop = 0.f;

static void RowHead(const std::wstring& t) {
    gRowY += 12.f;
    Kicker(t, gRowL, gRowY);
    gRowY += 24.f;
}
static float RowStart(const std::wstring& name, const std::wstring& note) {
    float y = gRowY;
    gRowTop = y;
    Txt(name, gRowL, y, gRowW * 0.54f, 20.f, 12.5f, 1, kText);
    if (!note.empty()) Txt(note, gRowL, y + 19.f, gRowW * 0.58f, 16.f, 10.5f, 0, kFaint);
    return y;
}
static void RowEnd(bool tall) {
    gRowY += tall ? 50.f : 44.f;
    Line(gRowL, gRowY - 10.f, gRowL + gRowW, gRowY - 10.f, Wa(0.05f), 1.f);
    if (!gRowTip.empty()) {                      // the whole row explains itself on hover
        float ht = Hover(990000 + NextId(), In(gRowL - 10.f, gRowTop - 8.f, gRowW + 20.f, gRowY - gRowTop - 2.f));
        if (ht > 0.01f) FillRR(gRowL - 10.f, gRowTop - 8.f, gRowW + 20.f, gRowY - gRowTop - 4.f, 10.f, Wa(0.025f * ht));
        TipRect(gRowL - 10.f, gRowTop - 8.f, gRowW + 20.f, gRowY - gRowTop - 2.f, gRowTip);
        gRowTip.clear();
    }
}
static void RowToggle(const std::wstring& name, const std::wstring& note, bool& v) {
    float y = RowStart(name, note);
    bool before = v;
    Toggle(NextId(), gRowL + gRowW - 46.f, y + (note.empty() ? 0.f : 6.f), v);
    if (v != before) gDirty = true;
    RowEnd(!note.empty());
}
static void RowSeg(const std::wstring& name, const std::wstring& note, const wchar_t* const* lab, int n, int& v, float w = 330.f) {
    float y = RowStart(name, note);
    int before = v;
    w = (std::min)(w, gRowW * 0.52f);
    Segmented(NextId(), gRowL + gRowW - w, y + (note.empty() ? -3.f : 3.f), w, 32.f, lab, n, v);
    if (v != before) gDirty = true;
    RowEnd(!note.empty());
}
static void RowSlider(const std::wstring& name, const std::wstring& note, float& v, float mn, float mx, const std::wstring& shown) {
    float y = RowStart(name, note);
    float w = (std::min)(250.f, gRowW * 0.34f);
    float before = v;
    Txt(shown, gRowL + gRowW - w - 98.f, y + (note.empty() ? 0.f : 6.f), 90.f, 20.f, 12.f, 1, kCopperB, 2);
    Slider(NextId(), gRowL + gRowW - w, y + (note.empty() ? 0.f : 6.f), w, v, mn, mx);
    if (v != before) gDirty = true;
    RowEnd(!note.empty());
}
static void RowSliderI(const std::wstring& name, const std::wstring& note, int& v, int mn, int mx, const std::wstring& shown, int step = 1) {
    float f = (float)v;
    RowSlider(name, note, f, (float)mn, (float)mx, shown);
    int nv = Clampi((int)lroundf(f / step) * step, mn, mx);
    if (nv != v) { v = nv; gDirty = true; }
}
// A line of plain explanation inside a page.
static void RowInfo(const std::wstring& t) {
    float h = TextH(t, 11.f, 0, gRowW);
    FillRR(gRowL - 10.f, gRowY - 6.f, gRowW + 20.f, h + 16.f, 10.f, Wa(0.04f));
    TxtWrap(t, gRowL + 4.f, gRowY + 2.f, gRowW - 8.f, h + 4.f, 11.f, 0, kDim);
    gRowY += h + 24.f;
}

// Opens a scrolling page with a heading, and returns the content rectangle.
static float gPanelL = 36.f, gPanelW = 1208.f;
static void ViewBegin(const std::wstring& title, const std::wstring& sub, float& outH) {
    const float T = TOPBAR_H + 26.f;
    const float W = (std::min)(WW - 72.f, 1180.f);
    const float L = (WW - W) * 0.5f;
    gPanelL = L; gPanelW = W;
    outH = WH - BOTBAR_H - T - 26.f;
    Card(L, T, W, outH, 18.f);
    gDC->PushAxisAlignedClip(Rc(L + 2.f, T + 2.f, W - 4.f, outH - 4.f), D2D1_ANTIALIAS_MODE_ALIASED);
    gClipOn = true; gClipX = L + 2.f; gClipY = T + 2.f; gClipW = W - 4.f; gClipH = outH - 4.f;
    gRowL = L + 26.f;
    gRowW = W - 52.f - 10.f;
    gRowY = T + 22.f - gScroll;
    Txt(title, gRowL, gRowY, gRowW, 32.f, 24.f, 3, kText, 0);
    if (!sub.empty()) Txt(sub, gRowL, gRowY + 32.f, gRowW, 18.f, 11.5f, 0, kFaint, 0);
    gRowY += sub.empty() ? 44.f : 60.f;
}
static void ViewEnd(float startY, float h) {
    float contentH = gRowY - startY + 24.f;
    gScrollMax = (std::max)(0.f, contentH - h);
    gDC->PopAxisAlignedClip();
    gClipOn = false;
    if (gScrollMax > 1.f) {
        float tx = gPanelL + gPanelW - 14.f, ty = TOPBAR_H + 36.f, th = h - 20.f;
        FillRR(tx, ty, 4.f, th, 2.f, Wa(0.07f));
        float kh = (std::max)(40.f, th * (h / (std::max)(h, contentH)));
        float kt = ty + (th - kh) * Clamp01(gScroll / gScrollMax);
        FillRR(tx, kt, 4.f, kh, 2.f, Wa(0.30f));
    }
}

// Every installed font, each name set in its own face. Scrolls on its own.
static float gFontScroll = 0.f, gFontScrollT = 0.f;
static void FontList(float x, float y, float w, float h) {
    const float rowH = 36.f;
    const int count = (int)gFonts.size() + 1;               // row 0 is Automatic
    float maxS = (std::max)(0.f, count * rowH - h);
    bool over = In(x, y, w, h);
    if (over && fabsf(gWheelAvail) > 0.01f) {                // claim the wheel
        gFontScrollT = Clampf(gFontScrollT - gWheelAvail * rowH * 3.f, 0.f, maxS);
        gWheelAvail = 0.f;
    }
    gFontScrollT = Clampf(gFontScrollT, 0.f, maxS);
    gFontScroll += (gFontScrollT - gFontScroll) * (1.f - expf(-16.f * gDt));

    FillRR(x, y, w, h, 14.f, D2D1::ColorF(0.02f, 0.025f, 0.035f, 0.45f));
    StrokeRR(x, y, w, h, 14.f, Wa(0.10f), 1.f);
    gDC->PushAxisAlignedClip(Rc(x + 1.f, y + 1.f, w - 2.f, h - 2.f), D2D1_ANTIALIAS_MODE_ALIASED);
    int first = (std::max)(0, (int)(gFontScroll / rowH));
    int last = (std::min)(count - 1, (int)((gFontScroll + h) / rowH) + 1);
    for (int i = first; i <= last; i++) {
        float ry = y + i * rowH - gFontScroll;
        std::wstring fam = i == 0 ? std::wstring() : gFonts[i - 1];
        bool sel = (i == 0) ? S.fontFamily.empty() : (_wcsicmp(fam.c_str(), S.fontFamily.c_str()) == 0);
        bool ov = over && In(x, ry, w, rowH) && gMy >= y && gMy <= y + h;
        float ht = Hover(970000 + i, ov);
        if (sel) FillRR(x + 5.f, ry + 3.f, w - 10.f, rowH - 6.f, 9.f, Wa(0.16f));
        else if (ht > 0.01f) FillRR(x + 5.f, ry + 3.f, w - 10.f, rowH - 6.f, 9.f, Wa(0.07f * ht));
        if (i == 0) {
            Txt(L"Automatic", x + 16.f, ry, w - 60.f, rowH, 13.f, 1, kText, 0);
            Txt(gFamAuto, x + 112.f, ry, w - 160.f, rowH, 11.f, 0, kFaint, 0);
        } else if (IDWriteTextLayout* l = FontPreview(fam)) {
            TxtL(l, x + 16.f, ry + 1.f, sel ? kText : kDim);
        }
        if (sel) {                                           // a check on the chosen one
            float cx = x + w - 24.f, cy = ry + rowH * 0.5f;
            Line(cx - 5.f, cy, cx - 1.5f, cy + 3.5f, kGood, 2.f);
            Line(cx - 1.5f, cy + 3.5f, cx + 5.f, cy - 3.5f, kGood, 2.f);
        }
        if (ov && gMClick && !sel) {
            S.fontFamily = fam;
            FontApply();
            gDirty = true;
        }
    }
    gDC->PopAxisAlignedClip();
    if (maxS > 1.f) {                                        // its own little scrollbar
        float th = h - 16.f, kh = (std::max)(28.f, th * (h / (count * rowH)));
        float kt = y + 8.f + (th - kh) * Clamp01(gFontScroll / maxS);
        FillRR(x + w - 7.f, y + 8.f, 3.f, th, 1.5f, Wa(0.06f));
        FillRR(x + w - 7.f, kt, 3.f, kh, 1.5f, Wa(0.32f));
    }
}

// A settings row for one of the game's settings.ini options.
static void RowGame(int i) {
    GInit();
    Tip(kG[i].tip);
    int v = gG[i].idx;
    RowSeg(kG[i].name, kG[i].note, gG[i].labp.data(), (int)gG[i].labp.size(), v, kG[i].w);
    if (v != gG[i].idx) SetGameOpt(i, v);
}

// ---------------------------------------------------------------- Graphics
static void PageGraphics() {
    float h; ViewBegin(L"Graphics", L"The game's own picture settings - the same ones the F10 menu shows in game.", h);
    float y0 = gRowY;
    if (gRoot.empty()) {
        RowInfo(L"Find larp first (Library, Scan) - these settings are saved in larp's folder.");
        ViewEnd(y0, h);
        return;
    }
    RowInfo(L"Saved to larp's data\\" + (gTitleId.empty() ? std::wstring(L"7952987A") : gTitleId) +
            L"\\settings.ini, the file the F10 menu writes, so the two always agree. Default means larp's own choice.");

    RowHead(L"OUTPUT");
    RowGame(G_RES);

    RowHead(L"UPSCALING");
    RowGame(G_UPS);
    RowGame(G_UPMODE);
    RowGame(G_SHARP);

    RowHead(L"FRAME GENERATION");
    RowGame(G_FG);
    RowGame(G_FGEN);
    Tip(L"Frame generation leaves the HUD and menus out of the generated frames so text stays sharp. Turn off only if the interface flickers.");
    RowToggle(L"Keep the HUD sharp", L"On by default in larp", S.fgHudless);
    if (gGpu.vendor == 1) {
        RowGame(G_REFLEX);
        Tip(L"Lets RTX 30 series cards use DLSS frame generation. Needs MFGUnlocker placed in larp's mfg folder.");
        RowToggle(L"Unlock DLSS frame generation", L"RTX 30 series, needs MFGUnlocker", S.mfgUnlocker);
    }

    RowHead(L"PICTURE");
    RowGame(G_EXPO);
    RowGame(G_MBLUR);
    RowGame(G_TEXDET);
    RowGame(G_HUDSCALE);
    RowGame(G_HUDPLACE);

    RowHead(L"QUALITY");
    {
        float y = RowStart(L"Set all quality options", L"One click for every row below");
        static const wchar_t* lab[5] = { L"Default", L"Low", L"Medium", L"High", L"Ultra" };
        float bw = 84.f, x = gRowL + gRowW - 5.f * (bw + 6.f);
        for (int k = 0; k < 5; k++) {
            if (Button(NextId(), x, y, bw, 32.f, lab[k]))
                for (int i = G_Q0; i < kGCount; i++) SetGameOpt(i, k);
            x += bw + 6.f;
        }
        Tip(L"Sets every quality option below at once. Lower is faster; Default is the console's own.");
        RowEnd(true);
    }
    for (int i = G_Q0; i < kGCount; i++) RowGame(i);

    ViewEnd(y0, h);
}

// ---------------------------------------------------------------- Game
static void PageGame() {
    float h; ViewBegin(L"Game", L"How the game starts. Hover any row to see what it does.", h);
    float y0 = gRowY;

    RowHead(L"CONSOLE AND FRAME RATE");
    {
        static const wchar_t* lab[3] = { L"Automatic", L"Series S", L"Series X" };
        Tip(L"Which Xbox the game believes it runs on - this sets its whole quality preset.\n"
            L"Series X: sharper textures and effects, needs a card with more than 12 GB.\n"
            L"Series S: lighter, the one larp recommends for 6 to 12 GB cards.\n"
            L"Automatic picks for your card (" + std::wstring(AutoConsole()) + L" here).");
        RowSeg(L"Console profile", std::wstring(L"Automatic picks ") + AutoConsole() +
            (gGpu.vramGB > 0 ? L" for your " + IntStr(gGpu.vramGB) + L" GB card" : std::wstring(L" for your card")), lab, 3, S.preset);
    }
    {
        static const wchar_t* lab[3] = { L"30", L"40", L"60" };
        Tip(L"The frame rate the game aims for. The game's own is 30; 40 suits 120 Hz screens; 60 needs a strong PC.\n"
            L"Saved in larp's options.ini, so larp's own series-x.cmd uses it too. It wins over the cap in the F10 menu.");
        RowSeg(L"Frame rate", L"Frames per second. Saved to larp's options.ini", lab, 3, S.frameRate, 240.f);
    }

    RowHead(L"DISPLAY");
    {
        static const wchar_t* lab[3] = { L"Windowed", L"Borderless", L"Fullscreen" };
        Tip(L"Windowed: larp's default - a normal window.\nBorderless: fills the screen and alt-tabs instantly. Best for most people.\n"
            L"Fullscreen: exclusive fullscreen, lets you pick a refresh rate.");
        RowSeg(L"Window mode", L"Borderless is the easy choice on most PCs", lab, 3, S.displayMode);
    }
    if (S.displayMode == 2) {
        Tip(L"The refresh rate exclusive fullscreen asks your monitor for. Desktop keeps whatever Windows uses now.");
        RowSliderI(L"Refresh rate", L"Only used in exclusive fullscreen", S.refresh, 0, 360,
            S.refresh < 24 ? std::wstring(L"Desktop") : IntStr(S.refresh) + L" Hz");
    }
    Tip(L"HDR10 output. Turn Windows HDR on for this monitor first (Settings, System, Display, Use HDR).");
    RowToggle(L"HDR", L"Needs Windows HDR switched on for this display", S.hdr);
    if (S.hdr) {
        Tip(L"How bright menus, subtitles and the HUD are in HDR. 150 nits is a good start; raise it in a bright room.");
        RowSliderI(L"HDR paper white", L"Brightness of the menus and HUD, in nits", S.paperWhite, 80, 500, IntStr(S.paperWhite) + L" nits", 5);
        Tip(L"The brightest your display can go. Display uses the figure Windows reports, which is right for most screens.");
        RowSliderI(L"HDR peak", L"0 uses the figure the display reports", S.hdrMaxNits, 0, 4000,
            S.hdrMaxNits == 0 ? std::wstring(L"Display") : IntStr(S.hdrMaxNits) + L" nits", 50);
    }
    {
        static const wchar_t* lab[3] = { L"Follow Windows", L"Dark", L"Light" };
        Tip(L"The colour of the game window's title bar when it is windowed.");
        RowSeg(L"Window title bar", L"", lab, 3, S.darkTitle);
    }

    RowHead(L"START-UP");
    Tip(L"Goes straight to the menu instead of playing the opening video - the same as larp's own launcher (-skipToIIS).");
    RowToggle(L"Skip the intro", L"Straight to the menu, like larp's own launcher", S.skipIntro);
    RowGame(G_LANG);

    RowHead(L"EXTRAS");
    RowGame(G_FP);
    Tip(L"Lets trainers and mods that need larp's trainer page work. larp's own launcher always turns this on.");
    RowToggle(L"Trainer support", L"On in larp's own launcher too", S.trainer);
    Tip(L"Starts without loading anything from the mods folder. Use it to check whether a mod is causing a problem.");
    RowToggle(L"Start without mods", L"Ignores the .dll and .asi files in mods\\", S.noMods);
    Tip(L"Stops larp printing its start-up advice (like the NVIDIA shader heap warning) into the log.");
    RowToggle(L"Hide larp's start-up advice", L"The shader heap and RAM speed tips in the log", S.noAdvisor);

    RowHead(L"KEROSENE MOD MENU");
    if (gRoot.empty()) {
        RowInfo(L"Find larp first (Library, Scan).");
    } else if (!KeroInstalled()) {
        if (gTime >= gKeroZipNext) { gKeroZipNext = gTime + 2.f; gKeroZip = FindKeroZip(); }
        bool want = false;
        Tip(L"Flip it on and the launcher finds Kerosene-...-larp.zip in your Downloads (or on the Desktop), checks it holds only Kerosene's own files, "
            L"installs it into the Larp folder and switches it on. After that this just turns it on and off. F5 opens it in game.");
        RowToggle(L"Kerosene mod menu", gKeroZip.empty() ? std::wstring(L"Download Kerosene-...-larp.zip, then flip this on")
                                                       : L"Found " + gKeroZip.substr(gKeroZip.find_last_of(L'\\') + 1) + L" - flip on to install", want);
        if (want) KeroTurnOn(hWnd);
        float y = RowStart(L"Get Kerosene", L"Story-mode mod menu, offline only - download the zip ending in -larp.zip");
        if (Button(NextId(), gRowL + gRowW - 330.f, y + 2.f, 160.f, 32.f, L"Download page"))
            ShellExecuteW(nullptr, L"open", kKeroUrl, nullptr, nullptr, SW_SHOWNORMAL);
        if (Button(NextId(), gRowL + gRowW - 160.f, y + 2.f, 160.f, 32.f, L"Pick zip...", 0, !gProc)) {
            std::wstring z; if (PickZipFile(hWnd, z)) KeroInstallZip(z);
        }
        Tip(L"Download page opens Kerosene's official GitHub releases. Pick zip... is for a zip saved somewhere other than Downloads or the Desktop.");
        RowEnd(true);
    } else {
        bool on = KeroOn(), want = on;
        Tip(L"On: the mod menu loads with the game - press F5 in game to open it (RB + d-pad left on a controller). "
            L"Off: the game starts without it. Works by renaming Kerosene's loader (bin\\xinput1_4.dll); nothing is deleted.");
        RowToggle(L"Kerosene mod menu", on ? L"On - press F5 in game" : L"Off - the game starts without it", want);
        if (want != on) KeroSet(want);
        {
            float y = RowStart(L"Kerosene files", Join(gRoot, L"mods"));
            static float armRemove = -99.f;
            bool armed = gTime - armRemove < 3.f;
            if (Button(NextId(), gRowL + gRowW - 450.f, y + 2.f, 140.f, 32.f, L"Open folder")) OpenFolder(Join(gRoot, L"mods"));
            if (Button(NextId(), gRowL + gRowW - 300.f, y + 2.f, 140.f, 32.f, L"Update", 0, !gProc)) {
                std::wstring z = FindKeroZip();
                if (!z.empty() || PickZipFile(hWnd, z)) KeroInstallZip(z);
            }
            if (Button(NextId(), gRowL + gRowW - 150.f, y + 2.f, 150.f, 32.f, armed ? L"Click to confirm" : L"Remove", armed ? 1 : 0, !gProc)) {
                if (armed) { KeroRemove(); armRemove = -99.f; } else armRemove = gTime;
            }
            Tip(L"Open folder shows Kerosene's files (its settings are in mods\\Kerosene\\settings.ini). Update installs the newest Kerosene-...-larp.zip from your Downloads over this one. "
                L"Remove sends Kerosene's files to the Recycle Bin.");
            RowEnd(true);
        }
        RowInfo(L"In game: F5 opens Kerosene (F7 stays larp's first-person view). Kerosene is alpha software and story mode only. "
                L"If the game crashes with 'GPU device removed', run the NVIDIA fix on the Fixes tab.");
    }

    RowHead(L"IN THE GAME");
    RowInfo(L"F10 opens larp's settings menu: upscaler (DLSS or FSR), frame generation, Reflex, sharpening and the frame cap - changes apply live, and show up on the Graphics tab here. "
            L"F9 shows the performance panel (frame rate, video memory). F7 switches first-person view.");

    ViewEnd(y0, h);
}

// ---------------------------------------------------------------- Controls
static void PageControls() {
    float h; ViewBegin(L"Controls", L"Keyboard and mouse work out of the box, and so do controllers.", h);
    float y0 = gRowY;

    RowHead(L"PLAYING WITH");
    {
        static const wchar_t* lab[4] = { L"Automatic", L"Keyboard + mouse", L"Xbox pad", L"PlayStation" };
        Tip(L"Automatic: what larp's own launcher does - whatever you touch works, and the on-screen buttons follow it.\n"
            L"Pick one only to lock the game to it and its button icons.");
        RowSeg(L"Input", L"Automatic switches as you use them", lab, 4, S.controls, 520.f);
    }

    if (S.controls <= 1) {
        RowHead(L"MOUSE AND KEYBOARD");
        Tip(L"How fast the camera turns with the mouse. Saved in larp's controls.ini.");
        RowSlider(L"Mouse sensitivity", L"Saved in controls.ini", S.mouseSens, 0.1f, 5.f, F2Str(S.mouseSens) + L"x");
        Tip(L"Moving the mouse up looks down. Saved in controls.ini.");
        RowToggle(L"Invert mouse Y", L"", S.invertY);
        Tip(L"Flips which way the scroll wheel cycles weapons and radio stations. Saved in controls.ini.");
        RowToggle(L"Invert the scroll wheel", L"Weapon and radio cycling", S.wheelInvert);
        Tip(L"In a vehicle, the camera swings back behind you on its own. Off keeps it where you left it. Saved in controls.ini.");
        RowToggle(L"Vehicle camera auto-centre", L"Off keeps the camera where you left it", S.vehicleAutoCenter);
        Tip(L"Raw 1:1 mouse aiming: no stick deadzone or smoothing, like a PC shooter. Off by default in larp.");
        RowToggle(L"Direct 1:1 mouse camera", L"No deadzone or smoothing - feels like a PC game", S.directMouse);
        if (S.directMouse) {
            Tip(L"How far the camera turns per mouse count with the direct camera. 1.50 is larp's default.");
            RowSlider(L"Direct camera speed", L"1.50 is larp's default", S.mouseCamSens, 0.0002f, 0.0080f, F2Str(S.mouseCamSens * 1000.f));
        }
        Tip(L"On the world map: click sets a waypoint, drag pans, the wheel zooms.");
        RowToggle(L"Mouse on the world map", L"Click for a waypoint, drag to pan, wheel to zoom", S.mapMouse);
        if (gLarpNewCtl) {
            Tip(L"At the wheel of a car, boat or bike: W and S are gas and brake, Shift and Ctrl lean, the mouse buttons are LB and RB. Saved in controls.ini.");
            RowToggle(L"Keyboard driving", L"W / S are gas and brake at the wheel", S.keyboardDriving);
            Tip(L"Look speed while aiming a weapon, as a multiplier of the normal speed. 1.00 is no change. Saved in controls.ini.");
            RowSlider(L"Aiming sensitivity", L"Look speed while aiming - 1.00 is no change", S.adsSens, 0.1f, 2.f, F2Str(S.adsSens) + L"x");
            Tip(L"With no weapon out, the left mouse button punches too. Saved in controls.ini.");
            RowToggle(L"Left click punches", L"Unarmed on foot", S.lmbMelee);
            if (gLarpFlight) {
                Tip(L"In a plane or helicopter's pilot seat, the mouse flies (pitch and roll) instead of turning the camera. "
                    L"Needs flight keys bound - the Classic PC profile (F10, Controls) binds them. Saved in controls.ini. (larp 1.2+)");
                RowToggle(L"Fly with the mouse", L"Planes and helicopters - needs the Classic PC profile", S.flightMouse);
            }
            if (gLarpDrag) {
                Tip(L"For slide, drag, turn and dial puzzles: hold Mouse4 (back button) and move the mouse to steer the left stick, "
                    L"Mouse5 (forward button) for the right stick. The camera pauses while held. "
                    L"This takes those two buttons from the weapon wheel and RB. Saved in controls.ini. (larp 1.2+)");
                RowToggle(L"Puzzle drag on the side mouse buttons", L"Hold Mouse4 / Mouse5 and move the mouse", S.puzzleDrag);
            }
            {
                std::wstring pr = S.ctlProfile.empty() ? std::wstring(L"modern (built-in)") : S.ctlProfile;
                RowStart(L"Controls profile", L"Now: " + pr + L" - change it in game with F10, Controls");
                Tip(L"Modern is larp's built-in layout, Classic is the classic PC layout, Custom is your own bindings. "
                    L"Pick it in the game's F10 menu under Controls - picking a preset there replaces every binding in controls.ini.");
                RowEnd(true);
            }
        }
        {
            float y = RowStart(L"Key bindings", FileThere(ControlsIni()) ? L"Your controls.ini" : L"Makes controls.ini from larp's example");
            if (Button(NextId(), gRowL + gRowW - 170.f, y + 2.f, 170.f, 34.f, L"Edit key bindings", 0, !gRoot.empty())) {
                if (!FileThere(ControlsIni())) {
                    std::string t; ReadBytes(Join(gRoot, L"controls.example.ini"), t);
                    if (!t.empty()) WriteBytes(ControlsIni(), t);
                    SyncLarpFiles();
                }
                ShellExecuteW(nullptr, L"open", L"notepad.exe", (L"\"" + ControlsIni() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
            }
            Tip(L"Opens larp's controls.ini in Notepad to change any key: movement, sprint, jump, cover and the rest. Save it and press Play.");
            RowEnd(true);
        }
    }
    if (S.controls == 0 || S.controls == 3) {
        RowHead(L"DUALSENSE");
        if (!gRoot.empty() && !gLarpHasSdl)
            RowInfo(L"This larp package has no bin\\SDL3.dll, so DualSense and DualShock 4 only work through Steam Input or DS4Windows. "
                    L"Put SDL3.dll (from libsdl.org) in larp's bin folder for native support with triggers, rumble and light bar.");
        Tip(L"The PS5 controller's triggers push back when you shoot or brake. Works over USB and Bluetooth. On in larp's own launcher.");
        RowToggle(L"Adaptive triggers", L"Over USB and Bluetooth", S.dsTriggers);
        Tip(L"Rumble is felt in the triggers as well as the grips.");
        RowToggle(L"Rumble in the triggers", L"", S.dsRumble);
        static const wchar_t* lab[6] = { L"Default", L"Off", L"Red", L"Green", L"Purple", L"White" };
        Tip(L"The colour of the light bar on the controller.");
        RowSeg(L"Light bar", L"", lab, 6, S.dsLightbar, 440.f);
    }
    if (S.controls == 2) {
        RowInfo(L"Nothing to set for an Xbox controller - plug it in or pair it and it just works.");
    }

    ViewEnd(y0, h);
}

// ---------------------------------------------------------------- Performance
static void PagePerformance() {
    float h; ViewBegin(L"Performance", L"Leave these alone unless the game stutters or runs out of video memory.", h);
    float y0 = gRowY;

    RowHead(L"VIDEO MEMORY");
    Tip(L"How much video memory the game may use for streamed textures and buildings, in MB. Default uses the console's own figure "
        L"(6236 as a Series X, 3977 as a Series S). Lower it if the F9 panel shows video memory full - textures get a bit softer. "
        L"Saved in larp's options.ini.");
    RowSliderI(L"Streaming budget", L"Lower it if video memory fills up. Saved to options.ini", S.streamBudget, 0, 6200,
        S.streamBudget == 0 ? std::wstring(L"Default") : IntStr(S.streamBudget) + L" MB", 100);
    {
        static const wchar_t* lab[4] = { L"Default", L"256 MB", L"512 MB", L"1024 MB" };
        Tip(L"Caps how much extra texture detail larp keeps in video memory. 512 MB is larp's suggestion for 8 to 12 GB cards that run out of "
            L"video memory or stutter; textures may sharpen a little later. Default leaves it to larp. (larp 1.1.11+, older builds ignore it.)");
        RowSeg(L"Kept texture detail", gGpu.vramGB > 0 && gGpu.vramGB <= 12 ? std::wstring(L"512 MB helps 8-12 GB cards like yours")
                                                                         : std::wstring(L"For 8-12 GB cards that run out of memory"), lab, 4, S.keptMips, 400.f);
    }

    RowHead(L"SHADERS AND LOADING");
    {
        MEMORYSTATUSEX ms{}; ms.dwLength = sizeof ms; GlobalMemoryStatusEx(&ms);
        int ramGB = (int)((ms.ullTotalPhys + (512ull << 20)) >> 30);
        GInit();
        int v = gG[G_KEEPPIPE].idx;
        Tip(kG[G_KEEPPIPE].tip);
        RowSeg(kG[G_KEEPPIPE].name, std::wstring(L"For 64 GB of RAM or more - this PC has ") + IntStr(ramGB) + L" GB",
               gG[G_KEEPPIPE].labp.data(), (int)gG[G_KEEPPIPE].labp.size(), v, 300.f);
        if (v != gG[G_KEEPPIPE].idx) SetGameOpt(G_KEEPPIPE, v);
    }
    if (!gRoot.empty()) {
        std::string cur = GetGameKey("pipeline_cache_dir");
        std::wstring shown;
        if (cur.empty() || cur == "default") shown = L"Default: " + Join(CacheDir(), L"pipelines");
        else for (char c : cur) shown.push_back((wchar_t)c);
        float y = RowStart(L"Shader cache folder", shown);
        if (Button(NextId(), gRowL + gRowW - 230.f, y + 2.f, 120.f, 32.f, L"Choose...")) {
            std::wstring pick;
            if (PickFolder(hWnd, pick)) {
                bool ascii = true;
                for (wchar_t c : pick) if (c > 126 || c == L';' || c == L'#') ascii = false;
                if (!ascii) { gMessage = L"That folder's path has a ; # or non-English letter, which settings.ini can't hold. Pick another."; gMessageKind = 2; }
                else { SetGameKey("pipeline_cache_dir", Narrow(pick)); Toast(L"Shader cache folder set - takes effect next start", 1); }
            }
        }
        if (Button(NextId(), gRowL + gRowW - 100.f, y + 2.f, 100.f, 32.f, L"Default", 0, !(cur.empty() || cur == "default")))
            SetGameKey("pipeline_cache_dir", "default");
        Tip(L"Where the built shaders are kept (about 2.5 GB, 75,000 files). Put it on your fastest drive - an NVMe SSD - for quicker loading. "
            L"Takes effect at the next start; the shaders are built again in the new place. (larp 1.1.12+, older builds ignore it.)");
        RowEnd(true);
    }
    {
        static const wchar_t* lab[5] = { L"Default", L"Low", L"Medium", L"High", L"Max" };
        Tip(L"How many CPU threads build shaders. More is faster to build but can stutter while playing. Default is larp's own choice.");
        RowSeg(L"Shader build threads", L"Default is larp's own choice", lab, 5, S.preloadThreads, 400.f);
    }
    Tip(L"Lets each frame wait a few milliseconds for a shader to finish instead of skipping the effect. Trades a small hitch for fewer pop-ins.");
    RowSliderI(L"Shader wait per frame", L"0 is off", S.pipelineWaitMs, 0, 30,
        S.pipelineWaitMs == 0 ? std::wstring(L"Off") : IntStr(S.pipelineWaitMs) + L" ms");
    Tip(L"Threads that load game files from disk. Auto uses one per CPU core.");
    RowSliderI(L"Loading threads", L"Auto uses one per core", S.dstorageWorkers, 0, 64,
        S.dstorageWorkers == 0 ? std::wstring(L"Auto") : IntStr(S.dstorageWorkers));
    Tip(L"Memory used for loading from disk. Larger can help on a fast NVMe drive.");
    RowSliderI(L"Loading buffer", L"Larger helps a fast NVMe drive", S.dstorageStaging, 16, 512, IntStr(S.dstorageStaging) + L" MiB", 16);
    if (gGpu.vendor == 1) {
        RowHead(L"NVIDIA");
        RowGame(G_CVV);
    }
    if (gGpu.vendor == 2) RowHead(L"RADEON");
    if (gGpu.vendor == 2) {
        Tip(L"Radeon only: keeps the breakable-glass shader that is switched off on AMD because it can crash the driver.");
        RowToggle(L"Keep the breakable-glass shader", L"Off on Radeon by default: it can crash the driver", S.amdGlassPrepass);
    }

    ViewEnd(y0, h);
}

// ---------------------------------------------------------------- Fixes
static void PageFixes() {
    float h; ViewBegin(L"Fixes", L"If the game crashes or won't start, the answer is usually on this page.", h);
    float y0 = gRowY;

    const float cw = (gRowW - 16.f) / 2.f;
    struct Tool { const wchar_t* head; const wchar_t* body; const wchar_t* btn; int act; bool on; const wchar_t* tip; };
    Tool tools[5] = {
        { L"NVIDIA SHADER HEAP", L"The NVIDIA driver caps the shader heap at 512 MB, which crashes the game right after the loading screen. Run this once; Windows asks for administrator.",
          gGpu.vendor == 1 ? L"Run the fix" : L"NVIDIA cards only", 0, gGpu.vendor == 1,
          L"Runs larp.exe nv-profile to raise the NVIDIA shader heap for the game. Only needed once per driver install." },
        { L"SHADER CACHE", L"The turn-it-off-and-on-again button, and the fix for a shader compiler crash (0xC0000005). Your saves are not touched.",
          L"Rebuild shader cache", 1, gProc == nullptr,
          L"Deletes the cache folder in the Larp folder. The next launch builds shaders again, which takes a few minutes." },
        { L"WRONG GRAPHICS CHIP", L"On a laptop Windows may run the game on the built-in chip, which crashes on start. Set larp.exe to High Performance.",
          L"Open Graphics settings", 2, true,
          L"Opens Windows graphics settings. Add bin\\larp.exe, then set it to High performance." },
        { L"LOGS", L"Bundle the logs for a bug report with your Windows username taken out, or read the last run yourself.",
          L"Bundle logs", 3, true,
          L"Runs larp.exe zip-logs and opens the logs folder with the ZIP in it - attach that to a bug report." },
        { L"FASTER FIRST LAUNCH", L"The first start writes about 75,000 small shader files. Excluding that one folder from Windows Defender stops it scanning each one. Optional; asks for administrator.",
          L"Add Defender exclusion", 4, !gRoot.empty(),
          L"Runs larp's 2b-Optional-Defender-Exclusion-RunAsAdmin.bat: excludes only cache\\pipelines (compiled shader data, no programs). Press 1 in the window to add it, 2 to remove it." },
    };
    for (int i = 0; i < 5; i++) {
        float x = gRowL + (i % 2) * (cw + 16.f);
        float y = gRowY + (i / 2) * 176.f;
        bool hot = i == 0 && gNvHeapHint && gGpu.vendor == 1;
        FillRR(x, y, cw, 160.f, 12.f, D2D1::ColorF(0.051f, 0.063f, 0.086f, 0.72f));
        StrokeRR(x, y, cw, 160.f, 12.f, hot ? Wa(0.55f) : Wa(0.08f), hot ? 1.6f : 1.f);
        Kicker(hot ? L"NVIDIA SHADER HEAP  -  LARP RECOMMENDS THIS" : tools[i].head, x + 18.f, y + 16.f);
        TxtWrap(tools[i].body, x + 18.f, y + 40.f, cw - 36.f, 70.f, 11.f, 0, kDim);
        float bw = (std::min)(220.f, cw - 36.f);
        if (Button(NextId(), x + 18.f, y + 110.f, bw, 34.f, tools[i].btn, hot ? 1 : 0, tools[i].on)) {
            switch (tools[i].act) {
            case 0: RunNvFix(); break;
            case 1: RebuildCache(); break;
            case 2: ShellExecuteW(nullptr, L"open", L"ms-settings:display-advancedgraphics", nullptr, nullptr, SW_SHOWNORMAL); break;
            case 4: RunDefenderFix(); break;
            default: ZipLogs(); break;
            }
        }
        TipRect(x + 18.f, y + 110.f, bw, 34.f, tools[i].tip);
        if (i == 3) {
            float bx = x + 18.f + bw + 10.f;
            if (Button(NextId(), bx, y + 110.f, 110.f, 34.f, L"Open log", 0, FileThere(PlayLog())))
                ShellExecuteW(nullptr, L"open", PlayLog().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            TipRect(bx, y + 110.f, 110.f, 34.f, L"Open logs\\play.log - what larp printed during the last game.");
        }
    }
    gRowY += 3 * 176.f + 8.f;

    RowHead(L"WHERE THINGS ARE");
    {
        float y = RowStart(gLarpVer.empty() ? std::wstring(L"Larp") : L"Larp " + gLarpVer, gRoot.empty() ? (gScanBusy ? L"Looking..." : L"Not found") : LarpExe());
        if (Button(NextId(), gRowL + gRowW - 110.f, y + 2.f, 110.f, 32.f, L"Change...")) {
            std::wstring pick;
            if (PickFolder(hWnd, pick)) {
                std::wstring r, e;
                if (LarpIn(pick, r, e) || LarpIn(ParentOf(pick), r, e)) {
                    gRoot = r; gLarpExePath = e; SaveLarpRoot(); LoadLarpFiles(); Preflight();
                    gMessage = L"Larp folder set."; gMessageKind = 1; Toast(L"Larp folder set", 1);
                    if (gVidPath.empty()) VidStart(FindBackdrop());
                } else { gMessage = L"No larp.exe in that folder."; gMessageKind = 2; Toast(L"No larp.exe in that folder", 2); }
            }
        }
        Tip(L"The Larp folder (the one with bin\\larp.exe, options.ini and series-x.cmd). Found automatically; Change picks it by hand.");
        RowEnd(true);
    }
    {
        float y = RowStart(L"Game", gGameDir.empty() ? (gScanBusy ? L"Looking..." : L"Not found") : GameExe());
        if (Button(NextId(), gRowL + gRowW - 110.f, y + 2.f, 110.f, 32.f, L"Change...")) {
            std::wstring pick;
            if (PickExeFile(hWnd, pick)) {
                std::wstring dir = ParentOf(pick);
                if (IsGameFolder(dir)) { SetGameDir(dir); Preflight(); gMessage = L"Game set."; gMessageKind = 1; Toast(L"Added Grand Theft Auto VI", 1); }
                else { gMessage = L"That isn't the game - look for game_scarlett_master.exe."; gMessageKind = 2; Toast(L"That isn't the game - pick game_scarlett_master.exe", 2); }
            }
        }
        Tip(L"game_scarlett_master.exe. Also written to larp's game-dir.txt, so configure.cmd and series-x.cmd agree.");
        RowEnd(true);
    }
    {
        std::wstring cmd = L"larp.exe " + PlayArgs();
        float y = RowStart(L"What Play runs", cmd);
        Tip(L"The exact command Play starts, with the working folder set to the Larp folder and the same settings larp's bin\\launch.ps1 uses. "
            L"Output goes to logs\\play.log.");
        (void)y;
        RowEnd(true);
    }
    {
        float x = gRowL;
        if (Button(NextId(), x, gRowY, 150.f, 34.f, L"Open Larp folder", 0, !gRoot.empty())) OpenFolder(gRoot);
        TipRect(x, gRowY, 150.f, 34.f, L"Open the Larp folder in Explorer.");
        x += 160.f;
        if (Button(NextId(), x, gRowY, 150.f, 34.f, L"Open game folder", 0, !gGameDir.empty())) OpenFolder(gGameDir);
        TipRect(x, gRowY, 150.f, 34.f, L"Open the game folder in Explorer.");
        x += 160.f;
        if (Button(NextId(), x, gRowY, 140.f, 34.f, L"Show paths", 0, !gProc && FileThere(LarpExe()))) RunTool(L"config", L"config", L"larp's own view of the paths.");
        TipRect(x, gRowY, 140.f, 34.f, L"Runs larp.exe config and saves what larp itself sees to a log - useful for a bug report.");
        x += 150.f;
        if (Button(NextId(), x, gRowY, 140.f, 34.f, gScanBusy ? L"Scanning..." : L"Scan again", 0, !gScanBusy)) StartDeepScan();
        TipRect(x, gRowY, 140.f, 34.f, L"Search the drives again for larp and the game (F5).");
    }
    gRowY += 52.f;

    if (!gProblems.empty()) {
        RowHead(L"NEEDS SORTING OUT");
        for (auto& p : gProblems) {
            TxtWrap(p, gRowL, gRowY, gRowW, 40.f, 11.5f, 0, kWarn);
            gRowY += (std::min)(40.f, TextH(p, 11.5f, 0, gRowW)) + 8.f;
        }
    }
    for (auto& n : gNotes) {
        RowInfo(n);
    }

    RowHead(L"DIAGNOSTICS");
    Tip(L"Microsoft's D3D12 debug layer: records GPU errors in the log. Very slow. Needs the Windows 'Graphics Tools' optional feature.");
    RowToggle(L"D3D12 debug layer", L"Very slow - only for a bug report", S.d3d12Debug);

    ViewEnd(y0, h);
}

// ---------------------------------------------------------------- Appearance
static void PageAppearance() {
    float h; ViewBegin(L"Appearance", L"The launcher's own look. Everything changes as you drag it.", h);
    float y0 = gRowY;

    RowHead(L"TEXT");
    {
        float y = RowStart(L"Font", std::wstring(L"Scroll the list - ") + IntStr((long long)gFonts.size()) + L" fonts on this PC");
        const float lw = (std::min)(420.f, gRowW * 0.45f), lh = 260.f;
        Txt(L"The quick brown fox jumps over the lazy dog", gRowL, y + 48.f, gRowW - lw - 40.f, 30.f, 17.f, 0, kText, 0);
        Txt(L"0123456789  Grand Theft Auto VI", gRowL, y + 80.f, gRowW - lw - 40.f, 24.f, 12.f, 0, kDim, 0);
        TipRect(gRowL, y, gRowW - lw - 20.f, lh, L"Pick any font installed on this PC. Automatic uses Segoe UI.");
        FontList(gRowL + gRowW - lw, y, lw, lh);
        gRowY += lh + 14.f;
        Line(gRowL, gRowY - 10.f, gRowL + gRowW, gRowY - 10.f, Wa(0.05f), 1.f);
    }
    {
        int before = S.textPct;
        Tip(L"Makes every piece of text bigger or smaller. Tight spots shrink to fit.");
        RowSliderI(L"Text size", L"Everything grows or shrinks; tight spots shrink to fit", S.textPct, 80, 150, IntStr(S.textPct) + L"%");
        if (S.textPct != before) gTextPending = true;
    }
    {
        bool before = S.textHeavy;
        Tip(L"Uses one weight bolder for all text - easier to read over the video.");
        RowToggle(L"Heavier text", L"One weight up everywhere", S.textHeavy);
        if (S.textHeavy != before) gTextReset = true;
    }
    Tip(L"A soft dark shadow under light text so it reads over bright parts of the video.");
    RowToggle(L"Text shadows", L"Firm shadows under light text", S.textShadow);

    RowHead(L"INTERFACE");
    {
        static const int pct[6] = { 0, 80, 90, 100, 115, 130 };
        static const wchar_t* lab[6] = { L"Auto", L"80%", L"90%", L"100%", L"115%", L"130%" };
        int idx = 0;
        for (int i = 0; i < 6; i++) if (pct[i] == S.uiPct) idx = i;
        int before = idx;
        Tip(L"The size of the whole launcher. Auto fits any screen: it shrinks on small laptops and grows in fullscreen on big monitors.");
        RowSeg(L"Interface size", std::wstring(L"Auto fits any screen - now ") + IntStr((long long)lroundf(gZoom * 100.f)) + L"%", lab, 6, idx, 420.f);
        if (idx != before) { S.uiPct = pct[idx]; gRefitReq = true; gDirty = true; }
    }
    Tip(L"Plays the backdrop video. Off shows a still frame, which uses less power on a laptop.");
    RowToggle(L"Moving backdrop", L"Off shows a still picture", S.animate);

    RowHead(L"GLASS");
    { static const wchar_t* lab[4] = { L"Clear", L"Regular", L"Thick", L"Tinted" };
      Tip(L"The overall style of the glass panels.");
      RowSeg(L"Look", L"", lab, 4, S.glassLook, 380.f); }
    Tip(L"How brightly the video shows through the glass.");
    RowSliderI(L"See-through", L"How brightly the backdrop shows through", S.glassAmt, 0, 100, IntStr(S.glassAmt));
    Tip(L"How blurry the video looks behind each panel.");
    RowSliderI(L"Frost", L"Scales the blur behind each panel", S.glassFrost, 0, 100, IntStr(S.glassFrost));
    Tip(L"Fine noise on the glass, like real frosted glass.");
    RowSliderI(L"Grain", L"Fine noise across the glass", S.glassGrain, 0, 100, IntStr(S.glassGrain));
    Tip(L"Darkens the panels so text stays readable over bright video.");
    RowSliderI(L"Panel wash", L"Darkens panels so text stays readable", S.glassPanel, 0, 100, IntStr(S.glassPanel));
    Tip(L"How strongly the edges of each panel bend the video behind them.");
    RowSliderI(L"Refraction", L"How hard the rim bends what is behind it", S.glassRefr, 0, 300, IntStr(S.glassRefr));
    Tip(L"The soft light around the Play button and the logo mark.");
    RowSliderI(L"Glow", L"Halo around the Play button", S.glow, 0, 100, IntStr(S.glow));

    if (S.glassLook == 3) {
        float y = RowStart(L"Tint colour", L"Used by the tinted look");
        static const unsigned sw[7] = { 0x202030u, 0x2A1030u, 0x101E30u, 0x0E2A22u, 0x301A10u, 0x300F18u, 0x0A0A0Au };
        float bx = gRowL + gRowW - 7.f * 34.f;
        for (int i = 0; i < 7; i++) {
            float cx = bx + i * 34.f;
            bool over = In(cx, y + 2.f, 28.f, 28.f);
            float ht = Hover(960000 + i, over);
            unsigned cur = (unsigned)S.glassTint & 0xFFFFFFu;
            FillRR(cx, y + 2.f, 28.f, 28.f, 9.f, Cc((sw[i] >> 16) & 255, (sw[i] >> 8) & 255, sw[i] & 255, 1.f));
            StrokeRR(cx, y + 2.f, 28.f, 28.f, 9.f, cur == sw[i] ? kCopperB : Wa(0.14f + 0.2f * ht), cur == sw[i] ? 2.f : 1.f);
            if (over && gMClick) { S.glassTint = (int)(((unsigned)S.glassTint & 0xFF000000u) | sw[i]); gDirty = true; }
        }
        Tip(L"The colour mixed into tinted glass.");
        RowEnd(true);
        int strength = ((unsigned)S.glassTint >> 24) & 255;
        Tip(L"How strong the tint colour is.");
        RowSliderI(L"Tint strength", L"", strength, 0, 255, IntStr(strength));
        S.glassTint = (int)((((unsigned)strength & 255u) << 24) | ((unsigned)S.glassTint & 0xFFFFFFu));
    }

    gRowY += 10.f;
    if (Button(NextId(), gRowL, gRowY, 180.f, 36.f, L"Back to defaults")) {
        S.glassLook = 1; S.glassAmt = 60; S.glassFrost = 38; S.glassGrain = 20;
        S.glassPanel = 16; S.glassRefr = 60; S.glassTint = 0x40202030; S.glow = 35;
        gDirty = true;
    }
    TipRect(gRowL, gRowY, 180.f, 36.f, L"Put the glass back how it came. Text and interface size are kept.");
    gRowY += 50.f;

    ViewEnd(y0, h);
}
// ================================================================== device
// Works out where the 1280x800 canvas sits inside whatever window we have.
static float WindowDpiScale() {
    UINT dpi = 96;
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32 && hWnd) {
        typedef UINT(WINAPI* PFN_GDFW)(HWND);
        auto f = (PFN_GDFW)(void*)GetProcAddress(u32, "GetDpiForWindow");
        if (f) dpi = f(hWnd);
    }
    return Clampf((float)dpi / 96.f, 1.f, 4.f);
}
// Interface size: 0 = automatic, else a fixed percentage.
static float UserZoom() { return S.uiPct > 0 ? S.uiPct / 100.f : 1.f; }

// The windowed size: 1280x800 at this screen's density and the chosen interface
// size, but never more than 94% of the screen's free area - so it always fits,
// from a 1366x768 laptop to a 4K monitor.
static void WindowedSize(int& pw, int& ph, int& ax, int& ay) {
    float sc = (hWnd ? WindowDpiScale() : gS) * UserZoom();
    pw = (int)(BASE_W * sc + 0.5f); ph = (int)(BASE_H * sc + 0.5f);
    HMONITOR mon = hWnd ? MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST) : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{}; mi.cbSize = sizeof mi;
    ax = 0; ay = 0;
    if (GetMonitorInfoW(mon, &mi)) {
        int ww = mi.rcWork.right - mi.rcWork.left, wh = mi.rcWork.bottom - mi.rcWork.top;
        float k = (std::min)(1.f, (std::min)(ww * 0.94f / pw, wh * 0.94f / ph));   // keep the shape, just smaller
        pw = (int)(pw * k); ph = (int)(ph * k);
        ax = mi.rcWork.left + (ww - pw) / 2; ay = mi.rcWork.top + (wh - ph) / 2;
    }
}

// The layout runs in DIPs at the screen's real pixel density times a zoom, and
// reflows to whatever size the window is. Nothing is ever stretched:
//  - too small for 1280x800 (a small laptop, a big Windows scale): it zooms out to fit;
//  - fullscreen on a big screen: it zooms in a little so it is not lost in the middle;
//  - any shape, ultrawide included, just gets more room.
static void ApplyLayout() {
    RECT rc; GetClientRect(hWnd, &rc);
    float cw = (float)(std::max)(1L, rc.right), ch = (float)(std::max)(1L, rc.bottom);
    float dpi = WindowDpiScale();
    float cwd = cw / dpi, chd = ch / dpi;
    float fit = (std::min)(cwd / BASE_W, chd / BASE_H);
    float want = S.uiPct > 0 ? UserZoom()
               : gFull ? Clampf((std::min)(cwd / 1600.f, chd / 1000.f), 1.f, 1.5f) : 1.f;
    gZoom = Clampf((std::min)(want, fit), 0.45f, 3.f);
    gS = dpi * gZoom;
    WW = (std::max)(320.f, cw / gS);
    WH = (std::max)(240.f, ch / gS);
    gViewW = WW; gViewH = WH;
    gCanX = gCanY = 0.f;
}

static void ResizeGraphics();
// Window changes are queued and applied between frames, never inside one:
// resizing the swap chain mid-draw released the device under the frame still
// being painted - the fullscreen crash, and the torn, stretched look before it.
static int  gFullReq = -1;            // -1 nothing asked, 0 leave, 1 enter
static bool gResizePending = false;
static void SetFullscreen(bool on) { gFullReq = on ? 1 : 0; }
static void ApplyFullscreen(bool on) {
    if (on == gFull || !hWnd) return;
    if (on) {
        GetWindowRect(hWnd, &gRestore);
        gFull = true;                                   // before the move, so the size limits let go
        HMONITOR mon = MonitorFromWindow(hWnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{}; mi.cbSize = sizeof mi;
        if (GetMonitorInfoW(mon, &mi))
            SetWindowPos(hWnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        gFull = false;
        int pw, ph, ax, ay;
        WindowedSize(pw, ph, ax, ay);
        int lx = gRestore.right > gRestore.left ? gRestore.left : ax;
        int ly = gRestore.bottom > gRestore.top ? gRestore.top : ay;
        SetWindowPos(hWnd, nullptr, lx, ly, pw, ph, SWP_NOZORDER | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    gResizePending = true;
    gPageT = 0.f;                                       // ease the new layout in
}

static bool CreateSwapTarget() {
    ApplyLayout();
    SafeRelease(gTarget);
    IDXGISurface* surf = nullptr;
    if (FAILED(gSwap->GetBuffer(0, __uuidof(IDXGISurface), (void**)&surf))) return false;
    D2D1_BITMAP_PROPERTIES1 bp = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.f * gS, 96.f * gS);
    HRESULT hr = gDC->CreateBitmapFromDxgiSurface(surf, &bp, &gTarget);
    surf->Release();
    if (FAILED(hr)) return false;
    gDC->SetTarget(gTarget);
    gDC->SetDpi(96.f * gS, 96.f * gS);
    return true;
}

static void ReleaseGraphics() {
    GlFree();
    FreeBackdropRes();
    for (auto& kv : gLay) SafeRelease(kv.second);
    gLay.clear();
    for (auto& kv : gFmt) SafeRelease(kv.second);
    gFmt.clear();
    SafeRelease(gBr);
    SafeRelease(gTarget);
    if (gDC) gDC->SetTarget(nullptr);
    SafeRelease(gDC);
    SafeRelease(gD2DDev);
    SafeRelease(gSwap);
    SafeRelease(gD3D);
    if (gSwapWait) { CloseHandle(gSwapWait); gSwapWait = nullptr; }
}

static bool CreateGraphics() {
    UINT fl = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL lv[] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0 };
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, fl, lv, 4, D3D11_SDK_VERSION, &gD3D, nullptr, nullptr);
    if (FAILED(hr)) hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, fl, lv + 1, 3, D3D11_SDK_VERSION, &gD3D, nullptr, nullptr);
    if (FAILED(hr)) hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, fl, lv + 1, 3, D3D11_SDK_VERSION, &gD3D, nullptr, nullptr);
    if (FAILED(hr)) return false;

    IDXGIDevice1* dx = nullptr; IDXGIAdapter* ad = nullptr; IDXGIFactory2* fac = nullptr;
    hr = gD3D->QueryInterface(__uuidof(IDXGIDevice1), (void**)&dx);
    if (SUCCEEDED(hr)) hr = dx->GetAdapter(&ad);
    if (SUCCEEDED(hr)) hr = ad->GetParent(__uuidof(IDXGIFactory2), (void**)&fac);

    RECT rc; GetClientRect(hWnd, &rc);
    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Width = (UINT)(std::max)(1L, rc.right);
    d.Height = (UINT)(std::max)(1L, rc.bottom);
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    // A latency-waitable chain: we start each frame only when the GPU can take it,
    // so hover and drags answer within one refresh instead of several.
    d.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (SUCCEEDED(hr)) {
        hr = fac->CreateSwapChainForHwnd(gD3D, hWnd, &d, nullptr, nullptr, &gSwap);
        if (FAILED(hr)) { d.Flags = 0; hr = fac->CreateSwapChainForHwnd(gD3D, hWnd, &d, nullptr, nullptr, &gSwap); }
    }
    if (SUCCEEDED(hr) && d.Flags) {
        IDXGISwapChain2* s2 = nullptr;
        if (SUCCEEDED(gSwap->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&s2)) && s2) {
            s2->SetMaximumFrameLatency(1);
            gSwapWait = s2->GetFrameLatencyWaitableObject();
            s2->Release();
        }
    }
    if (SUCCEEDED(hr)) fac->MakeWindowAssociation(hWnd, DXGI_MWA_NO_ALT_ENTER);
    if (SUCCEEDED(hr)) hr = gD2D->CreateDevice(dx, &gD2DDev);
    if (SUCCEEDED(hr)) hr = gD2DDev->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &gDC);
    SafeRelease(dx); SafeRelease(ad); SafeRelease(fac);
    if (FAILED(hr)) { ReleaseGraphics(); return false; }

    gDC->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (!CreateSwapTarget()) { ReleaseGraphics(); return false; }
    if (FAILED(gDC->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &gBr))) { ReleaseGraphics(); return false; }
    MakeBackdropRes();
    return true;
}

static void ResizeGraphics() {
    if (!gSwap || !gDC) return;
    RECT rc; GetClientRect(hWnd, &rc);
    if (rc.right <= 0 || rc.bottom <= 0) return;
    gDC->SetTarget(nullptr);
    SafeRelease(gTarget);
    GlFree();
    UINT fl = gSwapWait ? (UINT)DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0u;
    if (FAILED(gSwap->ResizeBuffers(0, (UINT)rc.right, (UINT)rc.bottom, DXGI_FORMAT_UNKNOWN, fl))) { ReleaseGraphics(); return; }
    CreateSwapTarget();
}

// ================================================================== the frame
static void Frame() {
    if (!gDC || !gTarget) {
        ReleaseGraphics();
        if (!CreateGraphics()) { Sleep(200); return; }
    }
    PollGame();

    static float since = 99.f;
    since += gDt;
    if (since > 0.5f) { since = 0.f; Preflight(); }

    gWheelAvail = gWheel;                     // a list under the pointer may claim it this frame
    gWheel = 0.f;
    if (gPage == 0) { gScroll = gScrollTarget = 0.f; gScrollMax = 0.f; }
    gScrollTarget = Clampf(gScrollTarget, 0.f, gScrollMax);
    gScroll += (gScrollTarget - gScroll) * (1.f - expf(-16.f * gDt));   // glides, never jerks

    gRipT = Clamp01(gRipT + gDt * 2.3f);
    // the backdrop leans away from the pointer
    float tpx = (gMx > -500.f) ? (gMx - WW / 2.f) * -0.035f : 0.f;
    float tpy = (gMy > -500.f) ? (gMy - WH / 2.f) * -0.035f : 0.f;
    gPx += (tpx - gPx) * (1.f - expf(-3.2f * gDt));
    gPy += (tpy - gPy) * (1.f - expf(-3.2f * gDt));

    gShowT = Clamp01(gShowT + gDt * 1.7f);                 // the window eases itself in
    static int pageShown = -1;
    if (pageShown != gPage) { pageShown = gPage; gPageT = 0.f; if (gPage == 1 || gPage == 2) LoadGameIni(); }
    gPageT = Clamp01(gPageT + gDt * 3.6f);

    {   // pick up whatever the sweep has found so far - it fills in live
        std::wstring g, r, e;
        EnterCriticalSection(&gScanCS);
        g = gScanGame; r = gScanRoot; e = gScanLarpExe;
        LeaveCriticalSection(&gScanCS);
        bool changed = false, gotLarp = false, gotGame = false;
        if (!r.empty() && r != gRoot) {
            gRoot = r; gLarpExePath = e; SaveLarpRoot(); LoadLarpFiles();
            if (gGameDir.empty()) { std::wstring t = ReadGameDirTxt(gRoot); if (!t.empty() && IsGameFolder(t)) { SetGameDir(t); gotGame = true; } }
            if (gVidPath.empty()) VidStart(FindBackdrop());
            changed = gotLarp = true;
        }
        if (!g.empty() && g != gGameDir) { SetGameDir(g); changed = gotGame = true; }
        if (changed) {
            gScanAddedAny = true;
            Preflight();
            gMessage = CanPlay() ? L"Ready to play." : L"Found part of it - still looking...";
            gMessageKind = CanPlay() ? 1 : 0;
            if (gotGame) Toast(L"Added Grand Theft Auto VI", 1);
            else if (gotLarp) Toast(L"Found larp", 1);
        }
    }
    if (gScanFinished) {
        InterlockedExchange(&gScanFinished, 0);
        Preflight();
        if (!gScanStop) {
            if (CanPlay() && !gScanAddedAny) Toast(L"Already set up - Grand Theft Auto VI is ready to play", 1);
            else if (!CanPlay()) {
                gMessage = L"Couldn't find everything. Use Add Game, or pick the Larp folder on the Fixes tab.";
                gMessageKind = 2;
                Toast(gGameDir.empty() ? L"Couldn't find the game - use Add Game" : L"Couldn't find larp - set it on the Fixes tab", 2);
            }
        }
    }
    {   // a newer larp beside this one? (checked when the folder changes, and every 20 s)
        static std::wstring checked; static float next = 0.f;
        if (checked != gRoot || gTime >= next) {
            checked = gRoot; next = gTime + 20.f;
            if (gMigrState == 0) FindNewerLarp();
            if (!gNewVer.empty() && gNewToasted != gNewRoot) {
                gNewToasted = gNewRoot;
                Toast(L"larp " + gNewVer + L" found - press Update on the Library tab", 1);
            }
        }
        LONG ms = gMigrState;
        if (ms == 2 || ms == 3) {
            InterlockedExchange(&gMigrState, 0);
            if (ms == 2) {
                gRoot = gMigrTo; gLarpExePath = gMigrToExe; SaveLarpRoot(); LoadLarpFiles();
                gNewRoot.clear(); gNewVer.clear();
                Preflight();
                gMessage = L"Now using larp " + gMigrVer + L". Your saves, settings, keys and shader cache came across."; gMessageKind = 1;
                Toast(L"Updated to larp " + gMigrVer, 1);
            } else {
                gMessage = L"Some files could not be copied to the new larp, so the launcher is still using the old one. Close the game and anything using those folders, then press Update again.";
                gMessageKind = 2;
                Toast(L"Update didn't finish - see the message at the bottom", 2);
            }
        }
    }
    gToastT += gDt;
    gAddedPulse = (std::max)(0.f, gAddedPulse - gDt * 1.1f);
    if (gDirty && !gMDown) { SaveSettings(); SyncLarpFiles(); gDirty = false; }   // never mid-drag

    gIdSeed = 0;
    gTipCand.clear();
    gDC->BeginDraw();
    gDC->SetTransform(D2D1::Matrix3x2F::Identity());

    const float t = S.animate ? gTime : 7.f;
    D2D1_SIZE_U ps = gTarget->GetPixelSize();
    gGlFrame = false;
    if (GlMakeRes(ps, 96.f * gS)) {
        gDC->SetTarget(gGlBack);                       // paint the backdrop aside, to bend it
        gDC->Clear(D2D1::ColorF(0, 0, 0, 1));
        PaintBackdrop(gViewW, gViewH, t);
        gDC->SetTarget(gTarget);
        gDC->DrawBitmap(gGlBack, D2D1::RectF(0, 0, gViewW, gViewH), 1.f, D2D1_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
        gGlFrame = GlPrepare(gViewW, gViewH);
    } else {
        gDC->Clear(D2D1::ColorF(0.06f, 0.07f, 0.11f, 1.f));
        PaintBackdrop(gViewW, gViewH, t);
    }
    {   // the hero scrims fade in with the Library view; other views get an even shade
        float lib = (gPage == 0) ? Ease(gPageT) : 0.f;
        if (gScrimL && lib > 0.01f) {
            gScrimL->SetStartPoint(D2D1::Point2F(0, 0)); gScrimL->SetEndPoint(D2D1::Point2F(WW * 0.64f, 0));
            gScrimL->SetOpacity(lib);
            gDC->FillRectangle(D2D1::RectF(0, 0, WW, WH), gScrimL);
        }
        if (gScrimB && lib > 0.01f) {
            gScrimB->SetStartPoint(D2D1::Point2F(0, WH * 0.30f)); gScrimB->SetEndPoint(D2D1::Point2F(0, WH));
            gScrimB->SetOpacity(lib);
            gDC->FillRectangle(D2D1::RectF(0, 0, WW, WH), gScrimB);
        }
        if (gPage != 0) gDC->FillRectangle(D2D1::RectF(0, 0, WW, WH), B(D2D1::ColorF(0, 0, 0, 0.22f * Ease(gPageT))));
    }
    gDC->SetTransform(D2D1::Matrix3x2F::Translation(gCanX, gCanY));

    const float show = Ease(gShowT);
    gA = show;
    {   // the bar drops in from just above
        Shift hs(0.f, -(1.f - EaseOutBack(Clamp01(gShowT * 1.5f))) * 26.f);
        TopBar();
    }
    {   // the view slides across and fades up on every tab change
        const float pe = Ease(gPageT);
        float sa = gA;
        gA = show * (0.10f + 0.90f * pe);
        Shift ps((1.f - pe) * 36.f, (1.f - EaseOutBack(Clamp01(gShowT * 1.15f))) * 26.f);
        if (gPage == 0)      PageLibrary();
        else if (gPage == 1) PageGame();
        else if (gPage == 2) PageGraphics();
        else if (gPage == 3) PageControls();
        else if (gPage == 4) PagePerformance();
        else if (gPage == 5) PageFixes();
        else                 PageAppearance();
        gA = sa;
    }
    gA = show;
    {
        Shift bs(0.f, (1.f - EaseOutBack(Clamp01(gShowT * 1.5f))) * 26.f);
        BottomBar();
    }
    gA = 1.f;
    DrawToast();
    gA = 1.f;
    DrawTip();
    gA = 1.f;

    if (fabsf(gWheelAvail) > 0.01f) {          // unclaimed: it scrolls the page
        gScrollTarget = Clampf(gScrollTarget - gWheelAvail * 76.f, 0.f, gScrollMax);
        gWheelAvail = 0.f;
    }
    HRESULT hr = gDC->EndDraw();
    if (SUCCEEDED(hr)) hr = gSwap->Present(1, 0);
    if (hr == (HRESULT)D2DERR_RECREATE_TARGET || hr == (HRESULT)DXGI_ERROR_DEVICE_REMOVED || hr == (HRESULT)DXGI_ERROR_DEVICE_RESET) {
        ReleaseGraphics();
    }
    gMClick = false;
}

// ================================================================== window
// The window moves itself instead of handing the drag to Windows: Windows' own
// move loop stops this program's frame loop for as long as the button is held,
// which is what made dragging feel heavy. Here the window follows the cursor
// once per frame, at the display's refresh, and everything keeps animating.
static bool  gDragging = false;
static POINT gDragCur0{}, gDragWin0{};
static bool OnDragBar(float x, float y) {
    if (gFull || y < 0.f || y >= TOPBAR_H) return false;
    bool onNav = (x > gNavX0 - 4.f && x < gNavX1 + 4.f);
    return !onNav && x < gRightX0;
}
static void DragBegin() {
    RECT wr; GetWindowRect(hWnd, &wr);
    GetCursorPos(&gDragCur0);
    gDragWin0.x = wr.left; gDragWin0.y = wr.top;
    gDragging = true;
    SetCapture(hWnd);
}
static void DragStep() {
    if (!gDragging) return;
    if (!(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) { gDragging = false; ReleaseCapture(); return; }
    POINT p; GetCursorPos(&p);
    int nx = gDragWin0.x + (p.x - gDragCur0.x), ny = gDragWin0.y + (p.y - gDragCur0.y);
    RECT wr; GetWindowRect(hWnd, &wr);
    if (wr.left != nx || wr.top != ny)
        SetWindowPos(hWnd, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_NCCALCSIZE:
        if (w) return 0;                      // no frame of our own
        break;
    case WM_NCHITTEST: {
        POINT pt = { (short)LOWORD(l), (short)HIWORD(l) };
        ScreenToClient(h, &pt);
        (void)pt;
        return HTCLIENT;                                   // the bar drag is handled by DragBegin
    }
    case WM_MOUSEMOVE:
        if (gDragging) return 0;                           // the window is moving under the pointer
        gMx = (short)LOWORD(l) / gS - gCanX;
        gMy = (short)HIWORD(l) / gS - gCanY;
        return 0;
    case WM_MOUSELEAVE:
        gMx = gMy = -999.f;
        return 0;
    case WM_LBUTTONDOWN:
        gMx = (short)LOWORD(l) / gS - gCanX;
        gMy = (short)HIWORD(l) / gS - gCanY;
        if (OnDragBar(gMx, gMy)) { DragBegin(); return 0; }
        SetCapture(h);
        gMDown = true; gMClick = true;
        return 0;
    case WM_LBUTTONDBLCLK: {
        // a double click is still a click for the controls...
        SetCapture(h);
        gMx = (short)LOWORD(l) / gS - gCanX;
        gMy = (short)HIWORD(l) / gS - gCanY;
        gMDown = true; gMClick = true;
        // ...and on the empty part of the bar it toggles fullscreen
        bool onNav = (gMx > gNavX0 - 4.f && gMx < gNavX1 + 4.f);
        if (gMy >= 0.f && gMy < TOPBAR_H && !onNav && gMx < gRightX0) {
            gMDown = false; gMClick = false; gDragging = false;
            SetFullscreen(!gFull);
        }
        return 0;
    }
    case WM_LBUTTONUP:
        gDragging = false;
        ReleaseCapture();
        gMDown = false; gActive = 0;
        return 0;
    case WM_CAPTURECHANGED:
        if ((HWND)l != h) { gDragging = false; gMDown = false; }
        return 0;
    case WM_MOUSEWHEEL:
        gWheel += (float)GET_WHEEL_DELTA_WPARAM(w) / 120.f;
        return 0;
    case WM_KEYDOWN:
        if (w == VK_ESCAPE) { if (gFull) SetFullscreen(false); else { gRunning = false; PostMessageW(h, WM_CLOSE, 0, 0); } }
        else if (w == VK_F11) SetFullscreen(!gFull);
        else if (w == VK_TAB) { gPage = (gPage + 1) % kTabN; gScrollTarget = 0.f; }
        else if (w == VK_RETURN && !gProc && gPage == 0) { if (CanPlayForReal()) StartGame(); }
        else if (w == VK_F5) { DetectGpu(); StartDeepScan(); Preflight(); }
        return 0;
    case WM_SIZE:
        if (w != SIZE_MINIMIZED) gResizePending = true;  // applied before the next frame
        return 0;
    case WM_DPICHANGED: {
        RECT* r = (RECT*)l;
        if (!gFull) {
            SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
            if (gDragging) {                               // dragged onto a screen with other scaling: keep following
                GetCursorPos(&gDragCur0);
                gDragWin0.x = r->left; gDragWin0.y = r->top;
            } else gRefitReq = true;                       // then settle on the right size for this screen
        }
        gResizePending = true;
        return 0;
    }
    case WM_GETMINMAXINFO: {
        if (gFull) return DefWindowProcW(h, m, w, l);
        MINMAXINFO* mm = (MINMAXINFO*)l;
        int pw, ph, ax, ay;
        WindowedSize(pw, ph, ax, ay);
        mm->ptMinTrackSize.x = mm->ptMaxTrackSize.x = pw;
        mm->ptMinTrackSize.y = mm->ptMaxTrackSize.y = ph;
        return 0;
    }
    case WM_NCLBUTTONDBLCLK:
        if (w == HTCAPTION) { SetFullscreen(!gFull); return 0; }
        break;
    case WM_SYSKEYDOWN:
        if (w == VK_RETURN) { SetFullscreen(!gFull); return 0; }
        if (w == VK_F4) break;
        return 0;
    case WM_CLOSE:
        SaveSettings();
        gRunning = false;
        DestroyWindow(h);
        return 0;
    case WM_DESTROY:
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

// Settings live in %APPDATA%, so moving or rebuilding the exe never loses them.
static void SetupIni() {
    wchar_t ad[MAX_PATH] = L"";
    if (GetEnvironmentVariableW(L"APPDATA", ad, MAX_PATH) && ad[0]) {
        std::wstring dir = Join(ad, L"LarpLauncher");
        EnsureDir(dir);
        gIni = Join(dir, L"launcher.ini");
    } else {
        wchar_t me[MAX_PATH] = L"";
        GetModuleFileNameW(nullptr, me, MAX_PATH);
        gIni = Join(ParentOf(me), L"launcher.ini");
    }
}
// Known places only - instant. Anything still missing is swept for afterwards.
static void ResolveKnown() {
    wchar_t me[MAX_PATH] = L"";
    GetModuleFileNameW(nullptr, me, MAX_PATH);
    std::wstring d = ParentOf(me);
    for (int up = 0; up < 3 && !d.empty() && gRoot.empty(); up++) {
        std::wstring r, e;
        if (LarpIn(d, r, e)) { gRoot = r; gLarpExePath = e; }
        d = ParentOf(d);
    }
    if (gRoot.empty()) {
        wchar_t b1[1024] = L"", b2[1024] = L"";
        GetPrivateProfileStringW(L"Launcher", L"larp_root", L"", b1, 1024, gIni.c_str());
        GetPrivateProfileStringW(L"Launcher", L"larp_exe", L"", b2, 1024, gIni.c_str());
        if (b2[0] && FileThere(b2)) { gRoot = b1[0] ? b1 : ParentOf(ParentOf(b2)); gLarpExePath = b2; }
        else if (b1[0]) { std::wstring r, e; if (LarpIn(b1, r, e)) { gRoot = r; gLarpExePath = e; } }
    }
    if (!gRoot.empty()) SaveLarpRoot();
    if (!gRoot.empty()) ReadPlayLog();               // picks up larp's last advice, e.g. the NVIDIA heap

    wchar_t g[1024] = L"";
    GetPrivateProfileStringW(L"Launcher", L"game_dir", L"", g, 1024, gIni.c_str());
    if (g[0] && IsGameFolder(g)) SetGameDir(g);
    else {
        std::wstring t = ReadGameDirTxt(gRoot);
        if (!t.empty() && IsGameFolder(t)) SetGameDir(t);
    }
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    gInst = inst;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);

    // per-monitor DPI where the OS has it
    typedef BOOL(WINAPI* PFN_SPDAC)(void*);
    typedef UINT(WINAPI* PFN_GDFS)(void);
    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        auto spdac = (PFN_SPDAC)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (spdac) spdac((void*)-4);          // per-monitor aware v2
        else SetProcessDPIAware();
        auto gdfs = (PFN_GDFS)GetProcAddress(u32, "GetDpiForSystem");
        if (gdfs) gS = (float)gdfs() / 96.f;
    } else SetProcessDPIAware();
    gS = Clampf(gS, 1.f, 3.f);

    InitializeCriticalSection(&gScanCS);
    SetupIni();
    LoadSettings();
    ResolveKnown();
    LoadLarpFiles();
    DetectGpu();
    // Whatever is still missing is found on a worker thread - the window opens now.
    StartDeepScan(gGameDir.empty(), gRoot.empty());
    VidStart(FindBackdrop());
    Preflight();

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = WndProc;
    wc.style = CS_DBLCLKS;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    // the logo as the window's icon: taskbar, Alt+Tab and the exe in Explorer
    wc.hIcon = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
    wc.hIconSm = (HICON)LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
    wc.lpszClassName = L"LarpLauncherWnd";
    wc.hbrBackground = nullptr;
    RegisterClassExW(&wc);

    int pw, ph, sx, sy;
    WindowedSize(pw, ph, sx, sy);
    hWnd = CreateWindowExW(0, wc.lpszClassName, L"Larp Launcher",
        WS_POPUP | WS_SYSMENU | WS_MINIMIZEBOX, sx, sy, pw, ph,
        nullptr, nullptr, inst, nullptr);
    if (!hWnd) return 1;

    // dark title bar and rounded corners on Windows 11
    BOOL dark = TRUE;
    DwmSetWindowAttribute(hWnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof dark);
    int corner = 2 /*DWMWCP_ROUND*/;
    DwmSetWindowAttribute(hWnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &corner, sizeof corner);

    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), nullptr, (void**)&gD2D)) ||
        FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&gDW))) {
        MessageBoxW(nullptr, L"This PC could not start Direct2D, so the launcher cannot draw its window.",
            L"Larp Launcher", MB_OK | MB_ICONERROR);
        return 1;
    }
    if (SUCCEEDED(gD2D->CreatePathGeometry(&gTri)) && gTri) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(gTri->Open(&sink)) && sink) {
            sink->BeginFigure(D2D1::Point2F(0.f, 0.f), D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(D2D1::Point2F(1.f, 0.5f));
            sink->AddLine(D2D1::Point2F(0.f, 1.f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            sink->Release();
        }
    }
    gD2D->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &gRound);

    // prefer the nicer face when it is installed
    {
        IDWriteFontCollection* sys = nullptr;
        if (SUCCEEDED(gDW->GetSystemFontCollection(&sys, FALSE)) && sys) {
            UINT32 idx = 0; BOOL ex = FALSE;
            if (SUCCEEDED(sys->FindFamilyName(L"Segoe UI Variable Display", &idx, &ex)) && ex)
                gFam = gFamAuto = L"Segoe UI Variable Display";
            sys->Release();
        }
    }

    FontsInit();
    if (!CreateGraphics()) {
        MessageBoxW(nullptr, L"This PC could not create a Direct3D device, so the launcher cannot draw its window.",
            L"Larp Launcher", MB_OK | MB_ICONERROR);
        return 1;
    }

    ShowWindow(hWnd, SW_SHOW);
    UpdateWindow(hWnd);

    LARGE_INTEGER freq, prev;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&prev);

    MSG msg;
    while (gRunning) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) { gRunning = false; break; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (!gRunning) break;

        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        gDt = Clampf((float)((double)(now.QuadPart - prev.QuadPart) / (double)freq.QuadPart), 0.0005f, 0.1f);
        prev = now;
        gTime += gDt;

        bool iconic = IsIconic(hWnd) != 0;
        // while the game runs, the launcher gets out of its way: no video decoding,
        // and only a few frames a second - enough to notice when the game closes
        InterlockedExchange(&gVidPause, (iconic || gProc || gDragging) ? 1 : 0);
        if (iconic) { Sleep(60); if (gProc) PollGame(); continue; }
        if (gProc) Sleep(90);
        if (gDragging) {
            // While the window is carried, nothing is drawn: the last frame stays on
            // screen and the compositor moves it. One move per compositor refresh,
            // from the freshest cursor position, paced by DwmFlush - the same thing
            // Windows' own title bars do, with the GPU left entirely to the move.
            DragStep();
            if (FAILED(DwmFlush())) Sleep(1);
            continue;
        }
        // between frames: the only place the window or swap chain ever changes size
        if (gFullReq >= 0) { int want = gFullReq; gFullReq = -1; ApplyFullscreen(want == 1); }
        if (gRefitReq) {
            gRefitReq = false;
            if (!gFull) {
                int pw, ph, ax, ay; WindowedSize(pw, ph, ax, ay);
                RECT wr; GetWindowRect(hWnd, &wr);
                SetWindowPos(hWnd, nullptr, wr.left + ((wr.right - wr.left) - pw) / 2, wr.top + ((wr.bottom - wr.top) - ph) / 2,
                    pw, ph, SWP_NOZORDER | SWP_NOACTIVATE);
            }
            gResizePending = true;
        }
        if (gResizePending) { gResizePending = false; ResizeGraphics(); }
        {   // a size drag rebuilds text about 8 times a second, and once more on release
            static float lastText = -1.f;
            if (gTextPending && (!gMDown || gTime - lastText > 0.12f)) { gTextReset = true; gTextPending = false; lastText = gTime; }
        }
        TextTrim();                                          // text caches change only here
        if (gSwapWait) WaitForSingleObjectEx(gSwapWait, 100, TRUE);   // paced to the display, never queued
        Frame();
    }

    SaveSettings();
    StopDeepScan();
    if (gScanThread) { WaitForSingleObject(gScanThread, 4000); CloseHandle(gScanThread); gScanThread = nullptr; }
    DeleteCriticalSection(&gScanCS);
    if (gProc) CloseHandle(gProc);
    if (gProcLog) CloseHandle(gProcLog);
    ReleaseGraphics();
    VidStopThread();
    VidFree();
    for (auto& kv : gFontPreview) SafeRelease(kv.second);
    gFontPreview.clear();
    if (gVidCSInit) { DeleteCriticalSection(&gVidCS); gVidCSInit = false; }
    if (gMfUp) { MFShutdown(); gMfUp = false; }
    SafeRelease(gLogoSrc);
    SafeRelease(gTri);
    SafeRelease(gRound);
    SafeRelease(gDW);
    SafeRelease(gD2D);
    CoUninitialize();
    return 0;
}
