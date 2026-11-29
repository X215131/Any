// GTA SA Android (arm64-v8a, v2.10) native port of two CLEO scripts:
//   - gtasa.carboost.csa             -> vehicle speed boost
//   - gtasa.dynamic_shaking_effect   -> speed-dependent camera shake
// Built as an Android Mod Loader (AML) mod. Symbols and the one struct offset used
// were verified against libGTASA.so (arm64, 2.10) by disassembly. Symbols are still
// resolved at runtime and logged; a missing one disables the plugin instead of crashing.
#include <mod/amlmod.h>
#include <mod/logger.h>
#include <dlfcn.h>
#include <time.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>

MYMOD(net.shubham.carboost_shake, GTASA CarBoost + Dynamic Shake, 1.0.0, Shubham)
NEEDGAME(com.rockstargames.gtasa)


// ---- file log: written next to the game's data so it can be read without adb
static void FLog(const char* fmt, ...)
{
    char msg[300];
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    logger->Info("%s", msg);
    const char* paths[] = {
        "/sdcard/Android/data/com.rockstargames.gtasa/files/carboost_shake.log",
        "/storage/emulated/0/Android/data/com.rockstargames.gtasa/files/carboost_shake.log",
        "/sdcard/Android/data/com.rockstargames.gtasa/mods/carboost_shake.log" };
    for (auto p : paths) { FILE* f = fopen(p, "a"); if (f) { fprintf(f, "%s\n", msg); fclose(f); return; } }
}

struct CVector { float x, y, z; };   // 3 floats = HFA on AArch64 (passed/returned in s0-s2)

// ---------------------------------------------------------------- settings
// Optional file: <mods folder>/carboost_shake.ini   (key=value, # comments)
static struct {
    int   boostWidget  = -1;     // used when boostTrigger=5: on-screen widget id (see log 'touched widgets')
    float boostMul     = 1.5f;   // script: speed += speed * 0.5
    int   boostPeriod  = 100;    // script: wait 100 ms between boosts
    int   boostTrigger = 6;      // 1 = horn, 2 = always on, 3 = handbrake, 4 = nitro button, 5 = widget id (boostWidget), 6 = red POWER button (default), 7 = red POWER button or horn (script's key 0x26 has no touch equivalent)
    float shakeDiv     = 24.0f;  // script: intensity = speed / 24
    float shakeMax     = 2.7f;   // script: clamp 2.7
    bool  debug        = false;  // true: log touched widgets + live pad values (costs a little FPS)
    bool  enableBoost  = true;
    bool  enableShake  = true;
} S;

static void LoadIni()
{
    const char* paths[] = {
        "/sdcard/Android/data/com.rockstargames.gtasa/mods/carboost_shake.ini",
        "/sdcard/Android/data/com.rockstargames.gtasa/files/mods/carboost_shake.ini" };
    for (auto p : paths) {
        FILE* f = fopen(p, "r"); if (!f) continue;
        char line[128];
        while (fgets(line, sizeof line, f)) {
            char* eq = strchr(line, '='); if (!eq || line[0] == '#') continue;
            *eq = 0; float v = (float)atof(eq + 1);
            if (!strcmp(line, "boostMul")) S.boostMul = v;
            else if (!strcmp(line, "boostWidget")) S.boostWidget = (int)v;
            else if (!strcmp(line, "boostPeriod")) S.boostPeriod = (int)v;
            else if (!strcmp(line, "boostTrigger")) S.boostTrigger = (int)v;
            else if (!strcmp(line, "shakeDiv")) S.shakeDiv = v;
            else if (!strcmp(line, "shakeMax")) S.shakeMax = v;
            else if (!strcmp(line, "debug")) S.debug = v != 0;
            else if (!strcmp(line, "enableBoost")) S.enableBoost = v != 0;
            else if (!strcmp(line, "enableShake")) S.enableShake = v != 0;
        }
        fclose(f); FLog("ini loaded: %s", p); return;
    }
}

// ---------------------------------------------------------------- game API
typedef void* (*FindPlayerVehicle_t)(int playerNum, bool includeRemote);
typedef CVector (*GetSpeed_t)(void* physical, CVector point);       // CPhysical::GetSpeed
typedef void (*AddShakeSimple_t)(void* cam, float time, int type, float intensity); // CCamera::AddShakeSimple = opcode 099C
typedef void* (*GetPad_t)(int);
typedef int (*PadHorn_t)(void* pad, bool);       // CPad::GetHorn: returns CTouchInterface::IsTouched() value, NOT a clean bool
typedef int (*IsTouched_t)(int widget, void* pos, int a);   // CTouchInterface::IsTouched (a=0 -> no side effects)
typedef int (*PadBtn_t)(void* pad);              // CPad::GetHandBrake / GetNitroFired

static FindPlayerVehicle_t FindPlayerVehicle;
static GetSpeed_t          GetSpeedFn;
static AddShakeSimple_t    AddShakeSimpleFn;
static uintptr_t           trainVtbl;   // &_ZTV6CTrain + 16
static GetPad_t            GetPadFn;
static PadHorn_t           PadHornFn;
static PadBtn_t            PadHandBrakeFn, PadNitroFn;
static IsTouched_t         IsTouchedFn;
typedef void (*SetEnabled_t)(void* widget, bool on);   // CWidget::SetEnabled
static SetEnabled_t        SetEnabledFn;
static void**              pWidgets;                  // CTouchInterface::m_pWidgets[190]
static const int WIDGET_ARCADE_POWER_OFF = 38;        // the red POWER button (texture ArcadeButton_ExitDown)
static bool                g_redShown;
static const int NUM_WIDGETS = 190;   // sizeof(CTouchInterface::m_pWidgets)/8 in this libGTASA
static void*               pTheCamera;

static uintptr_t Sym(void* h, std::initializer_list<const char*> names)
{
    for (auto n : names) {
        uintptr_t a = aml->GetSym(h, n);
        if (a) { FLog("sym ok  : %s", n); return a; }
    }
    FLog("sym MISSING: %s (+%d alternatives)", *names.begin(), (int)names.size() - 1);
    return 0;
}

// CPhysical::m_vecMoveSpeed is at +0x68 in 2.10 arm64 (read from CPhysical::GetSpeed).
static const int MOVE_SPEED_OFF = 0x68;
static bool g_speedChecked, g_speedOk;

// One-time sanity check against the game's own getter before we ever write to the struct.
static bool VerifyOffset(void* veh)
{
    const float* mv = (const float*)((uintptr_t)veh + MOVE_SPEED_OFF);
    if (mv[0]*mv[0] + mv[1]*mv[1] + mv[2]*mv[2] < 0.01f) return true;   // too slow to judge yet; retry later
    CVector v = GetSpeedFn(veh, CVector{0, 0, 0});
    g_speedOk = fabsf(v.x-mv[0]) < 0.05f && fabsf(v.y-mv[1]) < 0.05f && fabsf(v.z-mv[2]) < 0.05f;
    g_speedChecked = true;
    FLog("move-speed offset 0x%x %s", MOVE_SPEED_OFF, g_speedOk ? "verified" : "FAILED check, plugin disabled");
    return g_speedOk;
}

// ---------------------------------------------------------------- per-frame logic
static uint64_t NowMs() { timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000ull + t.tv_nsec / 1000000; }
static uint64_t g_lastBoost;


// Show/hide the game's own red POWER button (arcade exit button) while driving.
static void ShowRedButton(bool on)
{
    if (!pWidgets || !SetEnabledFn || g_redShown == on) return;
    void* w = pWidgets[WIDGET_ARCADE_POWER_OFF];
    if (!w) return;
    SetEnabledFn(w, on); g_redShown = on;
}
static void KeepRedButtonOn()   // the game may switch it off again, so re-assert each frame
{
    if (!pWidgets || !SetEnabledFn) return;
    void* w = pWidgets[WIDGET_ARCADE_POWER_OFF];
    if (w) {
        SetEnabledFn(w, true); g_redShown = true;
        *(uint8_t*)((uintptr_t)w + 0x58) = 255;   // CWidget alpha byte; Draw() returns early when it is 0
    }
}
static void DumpWidget(const char* tag, int id)
{
    if (!pWidgets || !pWidgets[id]) { FLog("%s: widget %d is NULL", tag, id); return; }
    const uint8_t* b = (const uint8_t*)pWidgets[id];
    const float* r = (const float*)(b + 0x2c);
    FLog("%s: id=%d tex=%p alpha=%u en=%u flags=0x%x rect=[%.1f %.1f %.1f %.1f]",
         tag, id, *(void* const*)(b + 0x10), b[0x58], b[0x59], *(const uint32_t*)(b + 0x8c), r[0], r[1], r[2], r[3]);
}
static bool RedButtonHeld()
{
    return IsTouchedFn && IsTouchedFn(WIDGET_ARCADE_POWER_OFF, nullptr, 0) != 0;
}
static uint64_t g_lastDiag; static bool g_firstTick;
static void Tick()
{
    if (!g_firstTick) { g_firstTick = true; FLog("Tick running (frame hook works)"); }
    if (!FindPlayerVehicle || !GetSpeedFn) return;
    void* veh = FindPlayerVehicle(-1, false);                 // script: player driving a car
    const bool wantRed = S.enableBoost && (S.boostTrigger == 6 || S.boostTrigger == 7);
    if (!veh) { if (wantRed) ShowRedButton(false); return; }
    if (wantRed) KeepRedButtonOn();
    uint64_t dn = NowMs();
    if (S.debug && dn - g_lastDiag > 3000) {
        g_lastDiag = dn;
        DumpWidget("red", WIDGET_ARCADE_POWER_OFF);
        DumpWidget("horn", 7);
        const float* d = (const float*)((uintptr_t)veh + MOVE_SPEED_OFF);
        FLog("in vehicle: speed_vec=%.3f %.3f %.3f checked=%d ok=%d horn=%d handbrake=%d nitro=%d trigger=%d",
             d[0], d[1], d[2], (int)g_speedChecked, (int)g_speedOk,
             (int)(GetPadFn && PadHornFn ? PadHornFn(GetPadFn(0), false) : -1), (int)(GetPadFn && PadHandBrakeFn ? (PadHandBrakeFn(GetPadFn(0)) & 0xff) : -1), (int)(GetPadFn && PadNitroFn ? (PadNitroFn(GetPadFn(0)) & 0xff) : -1), S.boostTrigger);
    }

    if (S.debug && IsTouchedFn) {   // learn mode: log which on-screen widgets are being touched (only when the set changes)
        static char last[200]; char cur[200]; int n = 0; cur[0] = 0;
        for (int w = 0; w < NUM_WIDGETS && n < 180; ++w)
            if (IsTouchedFn(w, nullptr, 0) != 0) n += snprintf(cur + n, sizeof cur - n, "%d ", w);
        if (strcmp(cur, last)) { strcpy(last, cur); FLog("touched widgets: [ %s]", cur); }
    }

    if (!g_speedChecked) { if (!VerifyOffset(veh)) return; if (!g_speedChecked) return; }
    if (!g_speedOk) return;

    float* mv = (float*)((uintptr_t)veh + MOVE_SPEED_OFF);     // game units/frame (script speed = *50 m/s)
    float speed = sqrtf(mv[0]*mv[0] + mv[1]*mv[1] + mv[2]*mv[2]) * 50.0f;   // 02E3
    if (!(speed > 0.0f) || !isfinite(speed)) return;

    // ---- dynamic_shaking_effect: not a train; intensity = min(speed/24, 2.7); 099C 1 100.0 intensity
    bool isTrain = trainVtbl && *(uintptr_t*)veh == trainVtbl;
    if (S.enableShake && !isTrain && AddShakeSimpleFn && pTheCamera) {
        float inten = fminf(speed / S.shakeDiv, S.shakeMax);
        AddShakeSimpleFn(pTheCamera, 100.0f, 1, inten);
    }

    // ---- carboost: while trigger held, every 100 ms speed *= 1.5 (script: v += v*0.5; 04BA)
    if (S.enableBoost) {
        bool held = false;
        void* pad = GetPadFn ? GetPadFn(0) : nullptr;
        if (S.boostTrigger == 2) held = true;
        else if (pad && S.boostTrigger == 1 && PadHornFn)      held = PadHornFn(pad, false) != 0;
        else if (pad && S.boostTrigger == 3 && PadHandBrakeFn) held = (PadHandBrakeFn(pad) & 0xff) != 0;
        else if (pad && S.boostTrigger == 4 && PadNitroFn)     held = (PadNitroFn(pad) & 0xff) != 0;
        else if (S.boostTrigger == 6) held = RedButtonHeld();
        else if (S.boostTrigger == 7) held = RedButtonHeld() || (pad && PadHornFn && PadHornFn(pad, false) != 0);
        else if (S.boostTrigger == 5 && IsTouchedFn && S.boostWidget >= 0 && S.boostWidget < NUM_WIDGETS)
            held = IsTouchedFn(S.boostWidget, nullptr, 0) != 0;
        uint64_t now = NowMs();
        if (held && now - g_lastBoost >= (uint64_t)S.boostPeriod) {
            g_lastBoost = now;
            mv[0] *= S.boostMul; mv[1] *= S.boostMul; mv[2] *= S.boostMul;
        }
    }
}

// ---------------------------------------------------------------- hook
static void (*CTimer_Update_orig)();
static void CTimer_Update_hook() { CTimer_Update_orig(); Tick(); }

ON_MOD_PRELOAD() { logger->SetTag("CarBoostShake"); FLog("preload: plugin file was loaded by AML"); }

ON_MOD_LOAD()
{
    LoadIni();
    void* h = aml->GetLibHandle("libGTASA.so");
    if (!h) { FLog("libGTASA.so not found"); return; }

    FindPlayerVehicle = (FindPlayerVehicle_t)Sym(h, {"_Z17FindPlayerVehicleib"});
    GetSpeedFn        = (GetSpeed_t)Sym(h, {"_ZN9CPhysical8GetSpeedE7CVector"});
    AddShakeSimpleFn  = (AddShakeSimple_t)Sym(h, {"_ZN7CCamera14AddShakeSimpleEfif"});
    { uintptr_t t = Sym(h, {"_ZTV6CTrain"}); trainVtbl = t ? t + 16 : 0; }
    pTheCamera        = (void*)Sym(h, {"TheCamera"});
    GetPadFn          = (GetPad_t)Sym(h, {"_ZN4CPad6GetPadEi"});
    PadHornFn         = (PadHorn_t)Sym(h, {"_ZN4CPad7GetHornEb"});
    PadHandBrakeFn    = (PadBtn_t)Sym(h, {"_ZN4CPad12GetHandBrakeEv"});
    PadNitroFn        = (PadBtn_t)Sym(h, {"_ZN4CPad13GetNitroFiredEv"});
    SetEnabledFn      = (SetEnabled_t)Sym(h, {"_ZN7CWidget10SetEnabledEb"});
    pWidgets          = (void**)Sym(h, {"_ZN15CTouchInterface10m_pWidgetsE"});
    IsTouchedFn       = (IsTouched_t)Sym(h, {"_ZN15CTouchInterface9IsTouchedENS_9WidgetIDsEP9CVector2Di"});

    uintptr_t upd = Sym(h, {"_ZN6CTimer6UpdateEv"});
    if (!upd) { FLog("no per-frame hook point, plugin idle"); return; }
    aml->Hook((void*)upd, (void*)CTimer_Update_hook, (void**)&CTimer_Update_orig);
    FLog("loaded");
}
