// CjBridge - Skyrim SE (1.6.1170) host side of the cross-game pixel bridge.
//
// Guest  : Xash3D + CS 1.6. It renders from a camera published here and exports its colour
//          buffer to shared memory (see engine/client/bridge.h on that side).
// Host   : this plugin publishes the camera and composites the guest frame over Skyrim.
//
// History that matters, so it is not redone:
//   - creating a second D3D11 device inside the process crashed the game; the swap chain is taken
//     from RE::BSGraphics::Renderer instead and Present is hooked with MinHook on the code address
//   - drawing only the buffer reported by GetCurrentBackBufferIndex made the two games alternate
//     frames, so every back buffer of the chain is filled
//   - PlayerCamera::cameraRoot->world reads back as identity/(0,0,128) on this runtime, so the
//     basis comes from the player's 3D node
#include <SKSE/SKSE.h>
#include <RE/Skyrim.h>

#include <windows.h>
#include <tlhelp32.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <MinHook.h>
#include "viewmodel.h"
#include "gunrender.h"
#include "crosshair.h"
#include "glow.h"
#include "flashfx.h"
#include "viewmodel_inject.h"
#include <REL/Relocation.h>
#include <SKSE/Trampoline.h>

#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <thread>
#include <atomic>
#include <io.h>
#include <fcntl.h>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

// ---------------------------------------------------------------- shared memory
// Must match engine/client/bridge.h on the guest side.
#define BRIDGE_MAP_NAME "CJBRIDGE_v1"
#define BRIDGE_MAGIC    0x4A42434A
#define BRIDGE_W        1280
#define BRIDGE_H        800
#define BRIDGE_HDR      256
#define BRIDGE_COLOR    ((size_t)BRIDGE_W * BRIDGE_H * 4)
#define BRIDGE_DEPTH    ((size_t)BRIDGE_W * BRIDGE_H * 4)
#define BRIDGE_TOTAL    (BRIDGE_HDR + BRIDGE_COLOR + BRIDGE_DEPTH)

struct BridgeHeader
{
    uint32_t magic, version, camSeq, camValid;
    float    camPos[3];
    float    camRot[9];
    float    fovX;
    uint32_t frameSeq, frameValid, width, height, frameCount;
    uint32_t pad[4];
};

static uint8_t*         g_bridge = nullptr;
static FILE*            g_log = nullptr;
static std::atomic<bool> g_inWorld{ false };

static void Log(const char* fmt, ...)
{
    if (!g_log) {
        // Shared open, so the log can be read while the game is running (fopen locks it).
        HANDLE h = CreateFileA("D:\\Janimemod\\CjBridge\\cjbridge.log", FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return;
        int fd = _open_osfhandle((intptr_t)h, _O_APPEND);
        if (fd < 0) { CloseHandle(h); return; }
        g_log = _fdopen(fd, "a");
        if (!g_log) return;
    }
    SYSTEMTIME st{};
    GetLocalTime(&st);
    fprintf(g_log, "[%02d:%02d:%02d] ", st.wHour, st.wMinute, st.wSecond);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

static bool OpenBridge()
{
    if (g_bridge) return true;
    HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)BRIDGE_TOTAL, BRIDGE_MAP_NAME);
    if (!map) { Log("CreateFileMapping failed %lu", GetLastError()); return false; }
    g_bridge = (uint8_t*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!g_bridge) { Log("MapViewOfFile failed %lu", GetLastError()); return false; }
    BridgeHeader* h = (BridgeHeader*)g_bridge;
    if (h->magic != BRIDGE_MAGIC) {
        memset(g_bridge, 0, BRIDGE_TOTAL);
        h->magic = BRIDGE_MAGIC;
        h->version = 1;
        h->width = BRIDGE_W;
        h->height = BRIDGE_H;
    }
    Log("bridge attached (%dx%d)", BRIDGE_W, BRIDGE_H);
    return true;
}

// Fusion view: Skyrim is only the camera and the world here, so pin the view to first person and
// keep the player's own body and arms out of the picture (the guest supplies the hands and gun).
// Re-applied every camera tick because the engine resets culling while it updates the scene.
// Skyrim's own combat controls fight us: a left click swings the equipped weapon and shifts the
// camera. While fusion is active the fighting control group is switched off (state not stored, so
// leaving the game restores it). Pattern taken from SkyDoom's host plugin.
static bool g_fightingOff = false;

// Game.ShowFirstPersonGeometry is the engine's own switch for the first-person arms (the same native
// the Papyrus function calls). Unlike CullNode it is a state the engine restores itself, so hiding
// the arms never leaves the model permanently invisible.
static bool g_fpGeometryHidden = false;
static uint32_t g_fpGeomAt = 0;
static void CjbShowFirstPersonGeometry(bool a_show)
{
    if (g_fpGeometryHidden == !a_show) return;
    auto* vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
    if (!vm) return;
    const bool showArg = a_show;
    auto args = RE::MakeFunctionArguments(static_cast<bool>(showArg));
    RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback;
    const bool ok = vm->DispatchStaticCall("Game", "ShowFirstPersonGeometry", args, callback);
    Log("view: first-person geometry %s -> dispatch %s", a_show ? "shown" : "hidden", ok ? "ok" : "FAILED");
    if (ok) g_fpGeometryHidden = !a_show;
}


static void SetFightingControls( bool a_enable )
{
    auto* cm = RE::ControlMap::GetSingleton();
    if ( !cm ) return;
    if ( !a_enable ) {
        if ( cm->IsFightingControlsEnabled() ) {
            cm->ToggleControls( RE::ControlMap::UEFlag::kFighting, false, false );
            g_fightingOff = true;
            Log("controls: fighting disabled");
        }
    } else if ( g_fightingOff ) {
        cm->ToggleControls( RE::ControlMap::UEFlag::kFighting, true, false );
        g_fightingOff = false;
        Log("controls: fighting restored");
    }
}
static void RestoreFusionView();

// Off by default: the game boots in the normal view using the player's own weapon handling.
static std::atomic<bool> g_gunMode{ false };

// View helpers. IsInFirstPerson()/IsInThirdPerson() only match one exact state each; aiming
// (kIronSights) and the transition state match neither, so asking them "are we third person?" during
// a blend gives the wrong answer and every push restarts the blend.
static bool camIsThirdPerson()
{
    auto* cam = RE::PlayerCamera::GetSingleton();
    return cam && cam->IsCurrentState(RE::CameraState::kThirdPerson, RE::CameraState::kVRThirdPerson);
}

static bool camIsFirstPersonView()
{
    auto* cam = RE::PlayerCamera::GetSingleton();
    if (!cam) return false;
    return cam->IsCurrentState(RE::CameraState::kFirstPerson, RE::CameraState::kVR) ||
           cam->IsCurrentState(RE::CameraState::kIronSights, RE::CameraState::kVR);
}

// The dump showed the first-person skeleton with culled=0 while the camera was in third person, so the
// engine is not hiding it in this setup. Keep that one node in sync with the camera and nothing else.
static void CjbSyncFirstPersonModel()
{
    auto* pl = RE::PlayerCharacter::GetSingleton();
    auto* first = pl ? pl->Get3D(true) : nullptr;
    if (!first) return;
    const bool show = camIsFirstPersonView() && !g_gunMode.load();
    first->CullNode(!show);
    first->local.scale = 1.0f;
    if (auto* node = netimmerse_cast<RE::NiNode*>(first)) {
        for (auto& child : node->GetChildren()) {
            if (auto* c = child.get()) c->CullNode(!show);
        }
    }
}

// Forcing the camera is a hard state switch: the engine rebuilds the first-person model and swaps
// camera states, which costs a visible flash. Calling it every frame (the state reads "third person"
// for several frames while the switch animates in) turned one flash into a stutter, so it is issued
// at most once per cooldown window and only when the camera is actually in the wrong state.
static uint32_t g_lastCamForce = 0;
static uint32_t g_camPushAt = 0;
static bool g_camPushPending = false;
static bool CjbEnsureCamera(bool a_firstPerson)
{
    auto* cam = RE::PlayerCamera::GetSingleton();
    if (!cam) return false;
    const bool wrong = a_firstPerson ? cam->IsInThirdPerson() : cam->IsInFirstPerson();
    if (!wrong) { g_camPushPending = false; return false; }

    const uint32_t now = GetTickCount();
    if (!g_camPushPending) {
        // PushCameraState is the path the POV key takes: the engine animates the transition instead
        // of hard-cutting, which is what made ForceFirstPerson/ForceThirdPerson flash the screen.
        cam->PushCameraState(a_firstPerson ? RE::CameraState::kFirstPerson : RE::CameraState::kThirdPerson);
        g_camPushPending = true;
        g_camPushAt = now;
        Log("camera: pushed %s", a_firstPerson ? "first person" : "third person");
        return true;
    }
    // The transition needs a few frames. If it has not landed in 250 ms, fall back to the hard switch
    // so a mode can never get stuck in the wrong view.
    if (now - g_camPushAt > 250 && now - g_lastCamForce > 400) {
        g_lastCamForce = now;
        g_camPushPending = false;
        if (a_firstPerson) cam->ForceFirstPerson();
        else cam->ForceThirdPerson();
        Log("camera: force fallback %s", a_firstPerson ? "first person" : "third person");
        return true;
    }
    return false;
}

static void ApplyFusionView()
{
    // Only take over the view while the guest is actually producing frames, and never while a menu
    // is open: culling the player there emptied the inventory/character preview, which is what made
    // the appearance overhaul look like it had been removed.
    if (auto* uiMenu = RE::UI::GetSingleton()) {
        if (uiMenu->GameIsPaused()) { RestoreFusionView(); return; }
    }
    {
        static uint32_t lastCount = 0, lastSeen = 0;
        const uint32_t now = GetTickCount();
        uint32_t count = 0;
        if (g_bridge) count = ((BridgeHeader*)g_bridge)->frameCount;
        if (count != lastCount) { lastCount = count; lastSeen = now; }
        if (!count || now - lastSeen > 1500) { RestoreFusionView(); return; }   // guest gone
    }

    auto* pl = RE::PlayerCharacter::GetSingleton();
    if (!pl)
        return;
    // SkyDoom uses CullNode (not SetAppCulled) and repeats it every tick, because Skyrim rebuilds
    // the first-person model on animation/equipment/camera changes. Culling before the camera switch
    // means the rebuilt model is already hidden instead of flashing for a frame.
    if (auto* third = pl->Get3D())
        third->CullNode(true);
    if (auto* first = pl->Get3D(true))
        first->CullNode(true);

    CjbEnsureCamera(true);



}

// Plain vanilla view: both node sets visible, camera untouched. Used whenever the bridge is not in
// gun mode, so the player can draw their own weapon and pick first or third person freely.
static void RestoreVanillaView()
{
    auto* pl = RE::PlayerCharacter::GetSingleton();
    if (!pl)
        return;
    if (auto* third = pl->Get3D())
        { third->CullNode(false); third->SetAppCulled(false); }
    if (auto* first = pl->Get3D(true))
        { first->CullNode(false); first->SetAppCulled(false); }
}

static void RestoreFusionView()
{
    auto* pl = RE::PlayerCharacter::GetSingleton();
    if (!pl)
        return;
    // The third-person body comes back, the first-person one does not: un-culling both is what left a
    // pair of floating hands and a quiver hanging in front of the third-person camera.
    if (auto* third = pl->Get3D())
        { third->CullNode(false); third->SetAppCulled(false); }
    if (auto* first = pl->Get3D(true))
        first->CullNode(true);



}
// ---------------------------------------------------------------- camera publish
static float g_lastCam[3] = { 0, 0, 0 };   // camera position, used to project hit sparks
static float g_lastFwd[3] = { 1, 0, 0 };
static float g_lastRight[3] = { 0, 1, 0 };
static float g_lastUp[3] = { 0, 0, 1 };
static float g_lastFov = 80.0f;
static float g_lastPitch = 0.0f;
static CjGlow g_glow;          // procedural glow: base primitive for the hit effects

static constexpr float           kBulletDamage = 120.0f;   // per shot
static constexpr float           kBulletRange  = 12000.0f;   // game units (~170 m)
static constexpr float           kBulletCone   = 0.985f;     // ~10 degrees
static constexpr uint32_t        kFireIntervalMs = 100;      // 10 rounds per second
static uint32_t                  g_lastFireMs = 0;
static bool                      g_triggerWasDown = false;
static uint32_t                  g_flashMs = 0;      // host-drawn muzzle flash timestamp
static bool                      g_fireHeld = false;
// Per-weapon behaviour, taken from the guest's own table (source/src/server.h, guninfo guns[]):
//   damage / attackdelay / isauto / spread. Ranges in the guest are unlimited hitscan, so a long
//   constant stands in for "no falloff". Damage is scaled because Skyrim health pools are larger.
struct CjGunStats { float damage; uint32_t intervalMs; bool autoFire; int pellets; float range; };

static const CjGunStats kGunStats[9] = {
    /* knife   */ {  25.0f, 500, false, 1,   150.0f },
    /* pistol  */ {  54.0f, 160, false, 1, 12000.0f },   // AC 18
    /* carbine */ { 120.0f, 720, false, 1, 12000.0f },   // AC 40
    /* shotgun */ {  30.0f, 880, false, 9,  6000.0f },   // AC 1 x 9 pellets
    /* subgun  */ {  48.0f,  80, true,  1, 12000.0f },   // AC 16, automatic
    /* sniper  */ { 400.0f, 1500, false, 1, 20000.0f },  // AC 82, raised: the engine lands ~25% of
                                                         // a hand-filled HitData, so a sniper hit has
                                                         // to one-shot past that multiplier
    /* assault */ {  66.0f, 120, true,  1, 12000.0f },   // AC 22, automatic
    /* grenade */ { 200.0f, 650, false, 1, 12000.0f },
    /* akimbo  */ {  54.0f,  80, true,  1, 12000.0f },   // AC 18, automatic
};

static CjGunStats GunFor(uint32_t slot) { return kGunStats[slot < 9 ? slot : 6]; }
static void                      HandleFire();            // defined below
// External programs (the tracer caught msedge.exe) can warp the system pointer while Skyrim runs.
// Clipping the pointer to the game window each frame keeps any such warp inside the window and
// stops it from tugging at the aim; menus unclip so the cursor behaves normally there.
static void CjbClipCursor(bool inWorld, bool menuOpen)
{
    static bool clipped = false;
    static RECT lastClip{};   // ClipCursor was being called 60x/s; only touch the system when it changes
    HWND hwnd = nullptr;
    if (auto* rw = RE::BSGraphics::Renderer::GetCurrentRenderWindow())
        hwnd = reinterpret_cast<HWND>(rw->hWnd);

    if (inWorld && !menuOpen && hwnd && IsWindow(hwnd)) {
        RECT rc{};
        if (GetClientRect(hwnd, &rc)) {
            POINT tl{ rc.left, rc.top }, br{ rc.right, rc.bottom };
            ClientToScreen(hwnd, &tl);
            ClientToScreen(hwnd, &br);
            RECT clip{ tl.x, tl.y, br.x, br.y };
            if (!clipped || !EqualRect(&clip, &lastClip)) {
                ClipCursor(&clip);
                lastClip = clip;
            }
            clipped = true;
            return;
        }
    }
    if (clipped) { ClipCursor(nullptr); clipped = false; }
}

// Project a world point to NDC; returns false when it is behind the camera.
static bool CjbProject(const RE::NiPoint3& p, float& nx, float& ny)
{
    const RE::NiPoint3 rel{ p.x - g_lastCam[0], p.y - g_lastCam[1], p.z - g_lastCam[2] };
    const float z = rel.x * g_lastFwd[0] + rel.y * g_lastFwd[1] + rel.z * g_lastFwd[2];
    if (z <= 1.0f) return false;
    const float tanX = std::tan(g_lastFov * 3.14159265f / 360.0f);
    nx = (rel.x * g_lastRight[0] + rel.y * g_lastRight[1] + rel.z * g_lastRight[2]) / z / tanX;
    ny = (rel.x * g_lastUp[0] + rel.y * g_lastUp[1] + rel.z * g_lastUp[2]) / z / (tanX * 0.5625f);
    return true;
}



// ---- hit fx: particles + hit marker + native flesh impact --------------------------------------
// The engine only tells us where a bullet landed; how it looks is ours. Blood is heavy and dark,
// sparks are fast and bright, and both are drawn with the glow shader so they read as light instead
// of as quads. P3 (native damage handling) is deliberately not here yet.
static bool  g_hitMarker    = false;   // [Hit] Marker - off: not a vanilla-looking element
static bool  g_nativeImpact = true;    // [Hit] Impact
static bool  g_decal        = true;    // [Hit] Decal - the blood splat the engine leaves behind
static bool  g_corpseNative = true;    // [Hit] CorpseNative - corpses use the engine's hit, not our particle
static float g_zoomFov = 25.0f;        // [Aim] ZoomFOV - sniper scope magnification (Skyrim's own FOV)
static bool  g_zoomWeaponOnly = true;  // [Aim] ZoomWeaponOnly - only the sniper scopes
static bool  g_stagger      = true;    // [Hit] Stagger - drive the behaviour graph's own stagger
static float g_staggerMag   = 0.6f;    // [Hit] StaggerMag
static int   g_fxBlood      = 0;       // [Hit] Blood - off: the race impact set does the blood
static int   g_fxSparks     = 0;       // [Hit] Sparks
static float g_fxScale      = 1.0f;    // [Hit] Scale
static float g_damageScale  = 1.0f;    // [Hit] DamageScale - the engine applies difficulty scaling
static float g_dmgMult      = 1.0f;    // observed engine multiplier (difficulty), self-calibrating
static uint32_t g_hitMs     = 0;
static bool     g_hitKill   = false;

struct CjFx
{
    RE::NiPoint3 pos, vel;
    uint32_t     born = 0;
    float        life = 0.0f, size = 0.0f, gravity = 0.0f;
    float        r = 1.0f, g = 1.0f, b = 1.0f, intensity = 1.0f, falloff = 2.0f;
};
static constexpr int kFxMax = 192;
static CjFx g_fx[kFxMax]{};
static int  g_fxNext = 0;
static uint32_t g_rng = 0x9E3779B9u;

static float CjbRand01()
{
    g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5;
    return (float)(g_rng & 0xFFFFFFu) / 16777215.0f;
}
static float CjbRandS() { return CjbRand01() * 2.0f - 1.0f; }

static void CjbSpawn(const RE::NiPoint3& p, const RE::NiPoint3& v, float life, float size,
                     float grav, float r, float g, float b, float intensity, float falloff)
{
    CjFx& f = g_fx[g_fxNext++ % kFxMax];
    f.pos = p; f.vel = v;
    f.born = GetTickCount();
    f.life = life; f.size = size; f.gravity = grav;
    f.r = r; f.g = g; f.b = b; f.intensity = intensity; f.falloff = falloff;
}

// Blood splashes back out of the wound, sparks spray forward along the bullet.
static void CjbSpawnHitFx(const RE::NiPoint3& p, const RE::NiPoint3& dir)
{
    const float s = g_fxScale;
    for (int i = 0; i < g_fxBlood; ++i) {
        const float back = 30.0f + 120.0f * CjbRand01();
        const RE::NiPoint3 v{ -dir.x * back + CjbRandS() * 70.0f,
                              -dir.y * back + CjbRandS() * 70.0f,
                              -dir.z * back + CjbRandS() * 70.0f + 40.0f };
        CjbSpawn(p, v, 0.35f + 0.3f * CjbRand01(), (0.004f + 0.006f * CjbRand01()) * s, 900.0f,
                 0.85f, 0.10f, 0.06f, 1.7f, 2.2f);
    }
    for (int i = 0; i < g_fxSparks; ++i) {
        const RE::NiPoint3 v{
            dir.x * (120.0f + 320.0f * CjbRand01()) + CjbRandS() * 120.0f,
            dir.y * (120.0f + 320.0f * CjbRand01()) + CjbRandS() * 120.0f,
            dir.z * (120.0f + 320.0f * CjbRand01()) + CjbRandS() * 120.0f + 60.0f };
        CjbSpawn(p, v, 0.10f + 0.14f * CjbRand01(), (0.003f + 0.003f * CjbRand01()) * s, 320.0f,
                 1.0f, 0.72f, 0.32f, 2.4f, 1.6f);
    }
}

static void CjbDrawFx(ID3D11DeviceContext* ctx, float dt)
{
    if (!g_glow.ready || dt <= 0.0f) return;
    const uint32_t now = GetTickCount();
    for (int i = 0; i < kFxMax; ++i) {
        CjFx& f = g_fx[i];
        if (!f.born) continue;
        const float age = (now - f.born) * 0.001f;
        if (age > f.life) { f.born = 0; continue; }

        f.pos.x += f.vel.x * dt; f.pos.y += f.vel.y * dt; f.pos.z += f.vel.z * dt;
        f.vel.z -= f.gravity * dt;

        float nx, ny;
        if (!CjbProject(f.pos, nx, ny)) continue;
        const RE::NiPoint3 rel{ f.pos.x - g_lastCam[0], f.pos.y - g_lastCam[1], f.pos.z - g_lastCam[2] };
        const float z = rel.x * g_lastFwd[0] + rel.y * g_lastFwd[1] + rel.z * g_lastFwd[2];
        float scale = 400.0f / z;
        if (scale < 0.25f) scale = 0.25f;
        if (scale > 3.0f) scale = 3.0f;
        const float size = f.size * scale;
        const float fade = 1.0f - age / f.life;
        CjDrawGlow(ctx, g_glow, nullptr, nx - size, ny - size, nx + size, ny + size,
                   f.r, f.g, f.b, fade * f.intensity, f.falloff, 1.0f);
    }
}

// Four ticks around the reticle, punched outward on hit; red on a killing blow.
static void CjbDrawHitMarker(ID3D11DeviceContext* ctx)
{
    if (!g_hitMarker || !g_hitMs || !g_glow.ready) return;
    const uint32_t age = GetTickCount() - g_hitMs;
    constexpr uint32_t kDur = 180;
    if (age >= kDur) { g_hitMs = 0; return; }

    const float t = (float)age / (float)kDur;
    const float fade = 1.0f - t;
    const float gap = 0.020f + 0.035f * t;
    const float len = 0.014f;
    const float r = g_hitKill ? 1.8f : 1.25f;
    const float g = g_hitKill ? 0.18f : 1.20f;
    const float b = g_hitKill ? 0.12f : 1.05f;
    for (int i = 0; i < 4; ++i) {
        const float sx = (i & 1) ? 1.0f : -1.0f;
        const float sy = (i & 2) ? 1.0f : -1.0f;
        const float cx = sx * gap, cy = sy * gap;
        CjDrawGlow(ctx, g_glow, nullptr, cx - len, cy - len, cx + len, cy + len, r, g, b, fade, 2.4f, 1.0f);
    }
}

// Nearest bone to the impact, so blood comes out of the place that was actually hit.
static RE::NiNode* CjbNearestBone(RE::NiAVObject* obj, const RE::NiPoint3& p, float& best, int depth = 0)
{
    if (!obj || depth > 8) return nullptr;
    RE::NiNode* found = nullptr;
    const auto& t = obj->world.translate;
    const float d = (t.x - p.x) * (t.x - p.x) + (t.y - p.y) * (t.y - p.y) + (t.z - p.z) * (t.z - p.z);
    if (d < best) { best = d; if (auto* n = obj->AsNode()) found = n; }

    auto* node = obj->AsNode();
    if (!node) return found;
    for (std::uint32_t i = 0; i < node->children.size(); ++i) {
        auto* child = node->children[i].get();
        if (!child) continue;
        if (auto* deeper = CjbNearestBone(child, p, best, depth + 1)) found = deeper;
    }
    return found;
}


// ---- native hit pipeline ----------------------------------------------------------------------
// DoDamage only subtracts health: the engine never learns "player hit this actor", so there is no
// hit reaction, no aggro and no crime report (no bounty). AhShitRim solves this by calling the
// routine Skyrim's own melee hit hands its HitData to; its address is found from the call inside the
// melee hit function (RELOCATION_ID(37673, 38627) + offset, E8 <rel32>). Same recipe here, with
// DoDamage as the fallback when that call site is not where it is expected.
using CjProcessHitFn = void (*)(RE::Actor*, RE::HitData&);
static CjProcessHitFn g_processHit = nullptr;
static bool           g_processHitTried = false;

static CjProcessHitFn CjbResolveProcessHit()
{
    if (g_processHitTried) return g_processHit;
    g_processHitTried = true;
    REL::Relocation<std::uintptr_t> caller{ RELOCATION_ID(37673, 38627) };
    const auto site = caller.address() + REL::Relocate(0x3C0, 0x4A8);
    const auto* code = reinterpret_cast<const std::uint8_t*>(site);
    if (code[0] != 0xE8) {
        Log("native hit: no CALL at %p, falling back to DoDamage (no crime/aggro)", (void*)site);
        return nullptr;
    }
    std::int32_t rel = 0;
    std::memcpy(&rel, code + 1, sizeof(rel));
    g_processHit = reinterpret_cast<CjProcessHitFn>(site + 5 + rel);
    Log("native hit: ProcessHit resolved at %p", (void*)g_processHit);
    return g_processHit;
}

static void CjbTryDecal(RE::Actor* target, const RE::NiPoint3& at, const RE::NiPoint3& dir,
                        RE::BGSImpactData* imp);   // defined below, next to the impact code


// A corpse gets no impact from the engine (processHit does nothing for dead actors), and a hand-placed
// particle is the wrong shape anyway. What vanilla has for "this body is bleeding" is an effect shader,
// and TESObjectREFR::ApplyEffectShader is the engine call for it. The shader itself is picked at runtime
// from the loaded effect shaders by name, because there is no fixed form id to hardcode.
static RE::TESEffectShader* CjbBloodShader()
{
    static RE::TESEffectShader* cached = nullptr;
    static bool tried = false;
    if (tried) return cached;
    tried = true;
    auto* dh = RE::TESDataHandler::GetSingleton();
    if (!dh) return nullptr;
    auto& shaders = dh->GetFormArray<RE::TESEffectShader>();
    int dumped = 0;
    for (auto* form : shaders) {
        auto* shader = form ? form->As<RE::TESEffectShader>() : nullptr;
        if (!shader) continue;
        const char* name = shader->GetName();
        if (dumped < 40) {
            Log("fxshader[%d] '%s' 0x%08X bloodGeom=%d skinOnly=%d", dumped, name ? name : "",
                shader->GetFormID(),
                (int)shader->data.flags.any(RE::EffectShaderData::Flags::kUseBloodGeometry),
                (int)shader->data.flags.any(RE::EffectShaderData::Flags::kSkinOnly));
            ++dumped;
        }
    }
    int logged = 0;
    for (auto* form : shaders) {
        auto* shader = form ? form->As<RE::TESEffectShader>() : nullptr;
        if (!shader) continue;
        const char* name = shader->GetName();
        // No vanilla effect shader carries "blood" in its name (measured: none found), but the ones
        // that draw blood geometry set this flag.
        const bool bloodGeom = shader->data.flags.any(RE::EffectShaderData::Flags::kUseBloodGeometry);
        std::string lower(name ? name : "");
        for (auto& ch : lower) ch = (char)std::tolower((unsigned char)ch);
        const bool named = lower.find("blood") != std::string::npos;
        if (!bloodGeom && !named) continue;
        if (logged < 8) {
            Log("blood shader candidate: '%s' 0x%08X bloodGeom=%d", name ? name : "", shader->GetFormID(), (int)bloodGeom);
            ++logged;
        }
        if (!cached || (bloodGeom && named)) cached = shader;
    }
    Log("blood shader: %s", cached ? cached->GetName() : "none found");
    return cached;
}


// ---- world raycast: bullets hit the world too ---------------------------------------------------
// Havok-level cast (hkpWorld::CastRay), the same call AhShitRim's shots use. It needs no bhkPickData
// and therefore none of the init that made TES::Pick crash here. This is what puts dust on walls,
// ground and clutter, and it also stops a bullet that hits a wall before the actor behind it.
struct CjWorldHit
{
    bool                hit = false;
    float               distance = 0.0f;
    RE::NiPoint3         at{};
    RE::NiPoint3         normal{};
    RE::TESObjectREFR*   ref = nullptr;
    RE::BGSMaterialType* material = nullptr;
    RE::COL_LAYER        layer = RE::COL_LAYER::kUnidentified;
};

static CjWorldHit CjbWorldRay(const RE::NiPoint3& from, const RE::NiPoint3& to)
{
    CjWorldHit result;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* cell = player ? player->GetParentCell() : nullptr;
    auto* bhk = cell ? cell->GetbhkWorld() : nullptr;
    auto* world = bhk ? bhk->GetWorld1() : nullptr;
    if (!world) return result;

    RE::NiPoint3 dir = to - from;
    const float length = dir.Unitize();
    if (!(length > 1e-3f)) return result;

    const float scale = RE::bhkWorld::GetWorldScale();
    RE::hkpWorldRayCastInput input;
    input.filterInfo.SetCollisionLayer(RE::COL_LAYER::kProjectile);
    input.to = RE::hkVector4(to.x * scale, to.y * scale, to.z * scale, 0.0f);
    input.from = RE::hkVector4(from.x * scale, from.y * scale, from.z * scale, 0.0f);

    // CastRay reports one hit. Retry past unresolved hits to look for a surface.
    RE::NiPoint3 origin = from;
    float travelled = 0.0f;
    for (int attempt = 0; attempt < 8; ++attempt) {
        RE::NiPoint3 seg = to - origin;
        const float segLen = seg.Unitize();
        if (!(segLen > 1e-3f)) break;

        input.from = RE::hkVector4(origin.x * scale, origin.y * scale, origin.z * scale, 0.0f);
        input.to = RE::hkVector4(to.x * scale, to.y * scale, to.z * scale, 0.0f);
        RE::hkpWorldRayCastOutput output;
        {
            RE::BSReadLockGuard lock(bhk->worldLock);
            world->CastRay(input, output);
        }
        if (!output.HasHit()) break;

        CjWorldHit attemptHit;
        attemptHit.hit = true;
        attemptHit.distance = travelled + segLen * output.hitFraction;
        attemptHit.at = origin + seg * (segLen * output.hitFraction);
        attemptHit.normal = RE::NiPoint3(output.normal.quad.m128_f32[0], output.normal.quad.m128_f32[1],
                                         output.normal.quad.m128_f32[2]);
        if (attemptHit.normal.Unitize() < 1e-3f)
            attemptHit.normal = RE::NiPoint3{ -seg.x, -seg.y, -seg.z };
        if (output.rootCollidable) {
            attemptHit.layer = output.rootCollidable->GetCollisionLayer();
            attemptHit.ref = RE::TESHavokUtilities::FindCollidableRef(*output.rootCollidable);
            if (const auto* shape = output.rootCollidable->GetShape()) {
                auto* owner = netimmerse_cast<RE::bhkShape*>(static_cast<RE::NiObject*>(shape->userData));
                if (owner) attemptHit.material = RE::BGSMaterialType::GetMaterialType(owner->materialID);
            }
        }

        if (attemptHit.ref || attemptHit.material) {
            result = attemptHit;
            break;
        }
        Log("ray: skipped unresolved hit at %.0f attempt=%d", attemptHit.distance, attempt + 1);
        origin = attemptHit.at + seg * 2.0f;                 // 2 units past, to leave the collider
        travelled = attemptHit.distance + 2.0f;
        if (travelled >= length) break;
    }
    return result;
}

// The surface's material, so a bullet in a wall gets dust while one in a crate gets splinters: the
// material comes off the hit shape, the impact data for it comes out of a vanilla bow's impact set
// (the same one arrows use).
static RE::BGSImpactData* CjbBloodImpactFromSet(RE::BGSImpactDataSet* set)
{
    if (!set) return nullptr;
    RE::BGSImpactData* first = nullptr;
    for (auto it = set->impactMap.begin(); it != set->impactMap.end(); ++it) {
        auto* candidate = (*it).second;
        if (!candidate) continue;
        if (!first) first = candidate;
        const char* model = candidate->GetModel();
        if (!model || !*model) continue;
        std::string name(model);
        for (auto& ch : name) ch = (char)std::tolower((unsigned char)ch);
        if (name.find("blood") != std::string::npos || name.find("flesh") != std::string::npos ||
            name.find("meat") != std::string::npos) return candidate;
    }
    return first;
}

// Surfaces must never borrow a flesh entry: the first entry of a bow's set is a blood one, which is
// why shooting the ground sprayed blood. Match by material first, then by a surface-ish model name.
static RE::BGSImpactData* CjbImpactForCollidable(RE::BGSImpactDataSet* set, RE::BGSMaterialType* material)
{
    if (!set) return nullptr;
    if (material) {
        auto found = set->impactMap.find(material);
        if (found != set->impactMap.end() && (*found).second) return (*found).second;
    }
    RE::BGSImpactData* fallback = nullptr;
    for (auto it = set->impactMap.begin(); it != set->impactMap.end(); ++it) {
        auto* candidate = (*it).second;
        if (!candidate) continue;
        const char* model = candidate->GetModel();
        if (!model || !*model) continue;
        std::string name(model);
        for (auto& ch : name) ch = (char)std::tolower((unsigned char)ch);
        const bool flesh = name.find("blood") != std::string::npos || name.find("flesh") != std::string::npos ||
                           name.find("meat") != std::string::npos;
        if (flesh) continue;
        if (name.find("dirt") != std::string::npos || name.find("dust") != std::string::npos ||
            name.find("stone") != std::string::npos || name.find("rock") != std::string::npos ||
            name.find("gravel") != std::string::npos || name.find("wood") != std::string::npos) {
            return candidate;
        }
        if (!fallback) fallback = candidate;
    }
    return fallback;
}

static RE::BGSImpactDataSet* CjbSurfaceImpactSet()
{
    static RE::BGSImpactDataSet* cached = nullptr;
    static bool tried = false;
    if (!tried) {
        tried = true;
        constexpr RE::FormID kHuntingBow = 0x00013985;   // vanilla arrows: the reference for bullets
        if (auto* bow = RE::TESForm::LookupByID<RE::TESObjectWEAP>(kHuntingBow)) cached = bow->impactDataSet;
        Log("surface impacts: %s", cached ? "from Hunting Bow" : "NOT FOUND");
    }
    return cached;
}


// A corpse does not take a skin decal, so the blood goes where it would land: raycast down from the
// impact point and stamp the blood decal on the surface it lands on.
static void CjbBloodOnGround(const RE::NiPoint3& at, RE::BGSImpactData* imp, const RE::NiPoint3& dir)
{
    if (!g_decal || !imp) return;
    if (!imp->decalTextureSet) { Log("blood decal: impact data 0x%08X has no decal texture set", imp->GetFormID()); return; }
    const RE::NiPoint3 down{ at.x, at.y, at.z + 120.0f };
    const RE::NiPoint3 to{ at.x, at.y, at.z - 400.0f };
    const CjWorldHit ground = CjbWorldRay(down, to);
    if (!ground.hit) { Log("blood decal: no ground under the hit"); return; }
    auto* mgr = RE::BGSDecalManager::GetSingleton();
    auto* cell = RE::PlayerCharacter::GetSingleton() ? RE::PlayerCharacter::GetSingleton()->GetParentCell() : nullptr;
    if (!mgr || !cell) return;
    RE::DECAL_CREATION_DATA data{};
    data.origin = ground.at;
    data.direction = dir;
    data.surfaceNormal = ground.normal;
    data.texSet = imp->decalTextureSet;
    data.texSet2 = imp->decalTextureSet2;
    data.objRef = ground.ref ? ground.ref->GetHandle() : RE::ObjectRefHandle{};
    data.parentCell = cell;
    mgr->ApplyDecal(data, true);
    Log("blood decal: stamped on ground at (%.0f %.0f %.0f)", ground.at.x, ground.at.y, ground.at.z);
}

static void CjbSpawnSurfaceImpact(const CjWorldHit& h, const RE::NiPoint3& dir)
{
    if (!h.hit) return;
    auto* cell = RE::PlayerCharacter::GetSingleton() ? RE::PlayerCharacter::GetSingleton()->GetParentCell() : nullptr;
    if (!cell) return;
    // A material carries its own impact set (dirt, wood, metal), which is what vanilla uses for a
    // surface: prefer it, and only fall back to the bow's filtered set when the material is unknown
    // (terrain collidables do not resolve one).
    RE::BGSImpactDataSet* set = (h.material && h.material->havokImpactDataSet) ? h.material->havokImpactDataSet
                                                                              : CjbSurfaceImpactSet();
    auto* imp = CjbImpactForCollidable(set, h.material);
    if (!imp) { Log("surface impact: no impact data for this material"); return; }
    Log("surface impact: material '%s' -> 0x%08X", h.material ? h.material->GetName() : "none",
        imp->GetFormID());
    if (const char* model = imp->GetModel(); model && *model) {
        const float dur = imp->data.effectDuration > 0.0f ? imp->data.effectDuration : 1.0f;
        RE::NiPoint3 rot{ h.normal.x, h.normal.y, h.normal.z };
        RE::BSTempEffectParticle::Spawn(cell, dur, model, rot, h.at, 1.0f, 7, nullptr);
        Log("surface impact: particle '%s' at (%.0f %.0f %.0f)", model, h.at.x, h.at.y, h.at.z);
    }
    if (imp->decalTextureSet && g_decal) {
        auto* mgr = RE::BGSDecalManager::GetSingleton();
        if (mgr) {
            RE::DECAL_CREATION_DATA data{};
            data.origin = h.at;
            data.direction = dir;
            data.surfaceNormal = h.normal;
            data.texSet = imp->decalTextureSet;
            data.texSet2 = imp->decalTextureSet2;
            data.parentCell = cell;
            mgr->ApplyDecal(data, true);
        }
    }
}


// Blood the way the arrows do it: spawn the impact data's own particle nif at the hit point. The
// BGSImpactManager route produced nothing on this setup, so the particle is spawned directly.
static void CjbSpawnImpact(RE::Actor* target, const RE::NiPoint3& at, const RE::NiPoint3& dir)
{
    if (!g_nativeImpact || !target) return;
    auto* race = target->GetRace();
    if (!race || !race->impactDataSet) return;
    auto* cell = target->GetParentCell();
    if (!cell) return;

    // The impact set is keyed by material; taking whichever entry comes first gave dust, which is
    // why a corpse puffed smoke instead of blood. Prefer the entry whose particle model is a blood
    // one, and only fall back to the first entry when the set has none.
    RE::BGSImpactData* imp = nullptr;
    RE::BGSImpactData* firstEntry = nullptr;
    auto& map = race->impactDataSet->impactMap;
    for (auto it = map.begin(); it != map.end(); ++it) {
        auto* candidate = (*it).second;
        if (!candidate) continue;
        if (!firstEntry) firstEntry = candidate;
        const char* model = candidate->GetModel();
        if (!model || !*model) continue;
        std::string name(model);
        for (auto& ch : name) ch = (char)std::tolower((unsigned char)ch);
        // Flesh impacts are not always named "blood": Skyrim ships {Blood, Flesh, Meat} variants.
        if (name.find("blood") != std::string::npos || name.find("flesh") != std::string::npos ||
            name.find("meat") != std::string::npos) { imp = candidate; break; }
    }
    if (!imp) imp = firstEntry;
    if (!imp) return;

    if (const char* model = imp->GetModel(); model && *model) {
        const float dur = imp->data.effectDuration > 0.0f ? imp->data.effectDuration : 1.0f;
        RE::NiPoint3 rot{ -dir.x, -dir.y, -dir.z };
        RE::BSTempEffectParticle::Spawn(cell, dur, model, rot, at, 2.5f, 7, target->Get3D());
        Log("hit fx: impact particle '%s'", model);
    }
    CjbTryDecal(target, at, dir, imp);
}

// Vanilla stagger is a behaviour-graph state driven by two float variables; FixedStrings exposes the
// exact BSFixedStrings the engine feeds them with (FixedStrings.h 0x4A8/0x4B0). Pushing them makes
// the actor play its real flinch animation instead of us faking anything.
static void CjbNativeStagger(RE::Actor* actor, const RE::NiPoint3& attackerPos)
{
    if (!g_stagger || !actor) return;
    auto* fs = RE::FixedStrings::GetSingleton();
    if (!fs) return;

    const RE::NiPoint3 a = actor->GetPosition();
    const float heading = std::atan2(attackerPos.x - a.x, attackerPos.y - a.y) * 57.29578f;
    float rel = heading - actor->GetAngleZ() * 57.29578f;
    while (rel < 0.0f) rel += 360.0f;
    while (rel >= 360.0f) rel -= 360.0f;   // 0 = hit from the front

    actor->SetGraphVariableFloat(fs->staggerMagnitude, g_staggerMag);
    actor->SetGraphVariableFloat(fs->staggerDirection, rel);
    Log("hit fx: stagger mag=%.2f dir=%.0f deg", g_staggerMag, rel);
}

// Blood that stays: the impact data also carries a decal texture set, and BGSDecalManager::ApplyDecal
// is the call every vanilla decal goes through. The splat is projected onto the body node that was
// hit, so it lands on the actor rather than floating.
static void CjbTryDecal(RE::Actor* target, const RE::NiPoint3& at, const RE::NiPoint3& dir,
                        RE::BGSImpactData* imp)
{
    if (!g_decal || !target || !imp) return;
    if (!imp->decalTextureSet) {
        static bool warned = false;
        if (!warned) { warned = true; Log("decal: this impact data has no decal texture set"); }
        return;
    }
    auto* mgr = RE::BGSDecalManager::GetSingleton();
    auto* cell = target->GetParentCell();
    if (!mgr || !cell) return;

    RE::DECAL_CREATION_DATA data{};
    data.origin = at;
    data.direction = dir;
    data.surfaceNormal = RE::NiPoint3{ -dir.x, -dir.y, -dir.z };
    data.objRef = target->GetHandle();
    // Project onto the bone that is nearest the impact: on a corpse the root node is at the pelvis and
    // a decal cast from there misses the rest of the body.
    if (auto* body = target->Get3D()) {
        float best = 3.4e38f;
        RE::NiAVObject* node = CjbNearestBone(body, at, best);
        data.avObj = RE::NiPointer<RE::NiAVObject>(node ? node : body);
    }
    data.texSet = imp->decalTextureSet;
    data.texSet2 = imp->decalTextureSet2;
    data.parentCell = cell;
    mgr->ApplyDecal(data, true);
    static bool logged = false;
    if (!logged) {
        logged = true;
        Log("decal: applied texSet 0x%08X on '%s'", imp->decalTextureSet->GetFormID(), target->GetName());
    }
}

// Plays the game's own flesh impact - the same data set an arrow uses on this race.
static void CjbNativeImpact(RE::Actor* actor, const RE::NiPoint3& hitPoint, const RE::NiPoint3& dir)
{
    if (!g_nativeImpact || !actor) return;
    auto* race = actor->GetRace();
    if (!race || !race->impactDataSet) return;                 // constructs and machines have none
    auto* mgr = RE::BGSImpactManager::GetSingleton();
    if (!mgr) return;

    const char* nodeName = "";
    float best = 3.4e38f;
    if (auto* root = actor->Get3D()) {
        if (auto* bone = CjbNearestBone(root, hitPoint, best))
            if (!bone->name.empty()) nodeName = bone->name.c_str();
    }
    RE::NiPoint3 d = dir;
    mgr->PlayImpactEffect(actor, race->impactDataSet, nodeName, d, 100.0f, false, false);
    Log("hit fx: race impact 0x%08X at node '%s'", race->impactDataSet->GetFormID(), nodeName);
}

static void CjbDrawFlash(ID3D11DeviceContext* ctx, CjCrosshair& cross)
{
    const uint32_t age = g_flashMs ? GetTickCount() - g_flashMs : 9999u;
    if (age >= 70) return;
    const float fade = 1.0f - (float)age / 70.0f;
    const float cx = 0.0f, cy = -0.06f;
    const float sz = 0.05f * (0.55f + 0.45f * fade);
    const float col[4] = { 4.0f * fade, 3.2f * fade, 1.8f * fade, fade };
    CjDrawQuad(ctx, cross, cx - sz, cy - sz, cx + sz, cy + sz, col);
}
// ---- aim drift guard ------------------------------------------------------------------------
// Something outside Skyrim keeps tugging at the camera: the trace tool caught msedge.exe warping the
// pointer, and a precision touchpad / pen tablet can inject the odd sample. Skyrim turns its own look
// from whatever those deltas are, so the aim creeps even when the mouse is untouched, and the host has
// no way to tell a warp from a hand. Raw input is the ground truth - a software warp cannot fake it.
// Rule: if no raw mouse sample arrived, any small change in the player's yaw/pitch is drift and is put
// back. Anything big (menu, teleport, scripted turn) is accepted untouched. Angles here are radians.
static bool g_aimLog = false;                    // [Aim] Log: per-frame yaw/pitch to aim.log
static FILE* g_aimFile = nullptr;
static void CjAimLogTick()
{
    if (!g_aimLog) return;
    auto* pl = RE::PlayerCharacter::GetSingleton();
    if (!pl) return;
    if (!g_aimFile) return;
    static unsigned n = 0;
    // The player's angle is NOT what the player sees: the rendered view comes from PlayerCamera, which
    // keeps its own yaw and takes rotation input (rotationInput) before the actor is updated. Log both,
    // plus the camera's pending look input, or a drift that lives only in the camera looks like "no drift".
    float camYaw = 0.0f, rotInX = 0.0f, rotInY = 0.0f;
    if (auto* cam = RE::PlayerCamera::GetSingleton()) {
        camYaw = cam->GetRuntimeData2().yaw;
        rotInX = cam->rotationInput.x;
        rotInY = cam->rotationInput.y;
    }
    fprintf(g_aimFile, "%llu,%.6f,%.6f,%.6f,%.6f,%.6f\n",
        (unsigned long long)GetTickCount64(),
        pl->GetAngleZ(), pl->GetAngleX(),          // actor yaw / pitch (rad)
        camYaw, rotInX, rotInY);                   // camera heading target + pending rotation input
    if ((++n % 120) == 0) fflush(g_aimFile);
}

static std::atomic<long long> g_rawMoves{ 0 };   // raw mouse samples since the last inspected frame
static std::atomic<long long> g_rawTotal{ 0 };   // monotonic: proof that raw input reaches this process
static bool   g_killDrift   = false;             // [Aim] KillDrift - OFF: see the note in ApplyDriftGuard
// Bisect switches ([Test] section, all default 1). Vanilla Skyrim does not drift; these let the
// suspect parts of this plugin be taken out one at a time without a rebuild.
static bool g_testHooks = true;    // low-level keyboard/mouse hooks
static bool g_respawnGuest = true; // [Test] GuestRespawn: relaunch the guest when it stalls
static void CjKillGuest();
static void CjbRestartGuest();
static void CjbStartGuest();
static bool CjbGuestRunning();
static bool  g_autoStartGuest = true;   // [Guest] AutoStart
static char  g_guestDir[MAX_PATH] = "D:\\Janimemod\\ac";
static char  g_guestArgs[MAX_PATH] = "ac_douze";
// Cached once per frame on the game thread. A low-level hook runs on the input pipeline: querying
// RE::UI there (two singletons + menuStack per event) is what makes Windows throttle a hook.
static std::atomic<bool> g_menuOpenCache{ false };
static bool g_testClip = true;     // ClipCursor
static bool g_testFusion = true;   // ApplyFusionView + SetFightingControls (camera/control map)
static float  g_driftYaw = 0.0f, g_driftPitch = 0.0f;
static unsigned g_driftFrames = 0;

static DWORD WINAPI CjRawInputThread(void*)
{
    WNDCLASSA wc{};
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "CjBridgeRawInput";
    RegisterClassA(&wc);
    HWND hwnd = CreateWindowExA(0, wc.lpszClassName, "", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    if (!hwnd) { Log("drift guard: no raw input window"); return 1; }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01;
    rid.usUsage = 0x02;              // mouse (touchpads and tablets that report as a mouse included)
    rid.dwFlags = RIDEV_INPUTSINK;   // keep receiving while Skyrim is the foreground window
    rid.hwndTarget = hwnd;
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) { Log("drift guard: raw input register failed %lu", GetLastError()); return 1; }
    Log("drift guard: raw input listening");

    MSG msg{};
    while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_INPUT) {
            RAWINPUT raw{};
            UINT sz = sizeof(raw);
            if (GetRawInputData((HRAWINPUT)msg.lParam, RID_INPUT, &raw, &sz, sizeof(RAWINPUTHEADER)) == sz &&
                raw.header.dwType == RIM_TYPEMOUSE) {
                const RAWMOUSE& m = raw.data.mouse;
                if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) || m.lLastX || m.lLastY) {
                    ++g_rawMoves;
                    ++g_rawTotal;
                }
            }
        }
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}
static void CjStartRawInput()
{
    static bool started = false;
    if (started) return;
    started = true;
    CloseHandle(CreateThread(nullptr, 0, CjRawInputThread, nullptr, 0, nullptr));
}

static void ApplyDriftGuard()
{
    auto* pl = RE::PlayerCharacter::GetSingleton();
    if (!pl) return;
    const long long rawNow = g_rawMoves.exchange(0);
    static bool  armed = false;
    static float heldYaw = 0.0f, heldPitch = 0.0f;
    static unsigned quiet = 0;
    static bool reported = false;
    if (!reported && g_rawTotal.load() >= 3) { reported = true; Log("drift guard: armed (raw input confirmed)"); }
    if (!g_killDrift) { armed = false; return; }
    // Fail safe: never cancel anything until raw input has demonstrably reached this process.
    // If the registration silently fails, the guard stays inert instead of freezing the aim.
    if (g_rawTotal.load() < 3) { armed = false; return; }

    const float yawNow = pl->GetAngleZ(), pitchNow = pl->GetAngleX();
    if (!armed) { heldYaw = yawNow; heldPitch = pitchNow; armed = true; quiet = 0; return; }
    if (rawNow > 0) { heldYaw = yawNow; heldPitch = pitchNow; quiet = 0; return; }
    // The engine consumes buffered deltas a frame or two after the event arrives; do not fight that.
    if (quiet < 2) { ++quiet; heldYaw = yawNow; heldPitch = pitchNow; return; }

    float dy = yawNow - heldYaw;
    const float dp = pitchNow - heldPitch;
    if (dy > 3.14159265f) dy -= 6.28318531f;
    if (dy < -3.14159265f) dy += 6.28318531f;
    const float kTeleport = 0.0873f;   // 5 degrees: anything larger is a real turn (menu/teleport/script)
    if (fabsf(dy) > kTeleport || fabsf(dp) > kTeleport) { heldYaw = yawNow; heldPitch = pitchNow; return; }
    if (dy == 0.0f && dp == 0.0f) return;

    RE::NiPoint3 a = pl->data.angle;   // x = pitch, z = yaw (both radians)
    a.x = heldPitch;
    a.z = heldYaw;
    pl->SetAngle(a);
    g_driftYaw += dy;
    g_driftPitch += dp;
    ++g_driftFrames;
}


// Right mouse is the guest's scope, but the world on screen is Skyrim's: the guest zooming its own
// camera changes nothing here. The magnification has to be Skyrim's FOV, held while the button is down
// and restored the moment it is released.
static float g_defaultWorldFov = 0.0f;
static float g_defaultFirstFov = 0.0f;
static bool  g_zoomed = false;

static void CjbApplyScopeZoom(bool wantZoom, float zoomFov)
{
    auto* cam = RE::PlayerCamera::GetSingleton();
    if (!cam) return;
    auto& data = cam->GetRuntimeData2();
    if (g_defaultWorldFov <= 0.0f && data.worldFOV > 1.0f) {
        g_defaultWorldFov = data.worldFOV;          // remembered once, before the first zoom
        g_defaultFirstFov = data.firstPersonFOV > 1.0f ? data.firstPersonFOV : data.worldFOV;
    }
    if (wantZoom && !g_zoomed) {
        g_zoomed = true;
        Log("scope: zoom %.1f -> %.1f", g_defaultWorldFov, zoomFov);
    } else if (!wantZoom && g_zoomed) {
        g_zoomed = false;
        Log("scope: zoom released");
    }
    if (wantZoom) {
        data.worldFOV = zoomFov;
        data.firstPersonFOV = zoomFov;
    } else if (g_defaultWorldFov > 0.0f) {
        data.worldFOV = g_defaultWorldFov;
        data.firstPersonFOV = g_defaultFirstFov;
    }
    // Hit sparks and impact quads are projected with this, so it has to follow the zoom or they drift.
    if (data.worldFOV > 1.0f) g_lastFov = data.worldFOV;
}


// ---- scene-framework compatibility --------------------------------------------------------------
// Frameworks like SexLab / OStim drive scripted scenes that need the player's own body visible, the
// camera in whatever state they set, and no first-person weapon overlay. They expose no C++ API, but
// each ships at least one always-running framework quest, so the state is observable: if one of those
// quests is running, the bridge steps out of the way.
static bool g_sceneAware = false;         // [Compat] SceneAware - off: SexLab's framework quests

static bool g_manualPause = false;        // F8: hand the camera/body over by hand (scenes)
static bool g_manualPauseLogged = false;
// Master switch for every piece of player state the bridge could touch: node culling/scaling, the
// camera, the control map and the equipment. Off means the bridge only draws the weapon layer and
// resolves hits - it cannot break the game's first-person model, view switching or weapon drawing.
static bool g_managePlayer = false;
static bool g_playerViewHandedBack = false;   // models already returned to the engine this mode switch?
static bool g_gunModeLogged = false;
static bool g_sceneNow = false;           // current frame's verdict
static bool g_bridgePaused = false;       // last logged state
static std::vector<RE::TESQuest*> g_sceneQuests;

static void CjbDiscoverSceneQuests()
{
    static bool tried = false;
    if (tried) return;
    tried = true;
    auto* dh = RE::TESDataHandler::GetSingleton();
    if (!dh) return;
    for (auto* form : dh->GetFormArray<RE::TESQuest>()) {
        auto* quest = form ? form->As<RE::TESQuest>() : nullptr;
        if (!quest) continue;
        std::string probe;
        if (const char* n = quest->GetName(); n && *n) probe = n;
        if (const char* e = quest->GetFormEditorID(); e && *e) { probe += " "; probe += e; }
        for (auto& ch : probe) ch = (char)std::tolower((unsigned char)ch);
        if (probe.find("sexlab") != std::string::npos || probe.find("ostim") != std::string::npos ||
            probe.find("flowergirls") != std::string::npos) {
            g_sceneQuests.push_back(quest);
            Log("compat: scene quest '%s' 0x%08X", quest->GetName() ? quest->GetName() : "", quest->GetFormID());
        }
    }
    Log("compat: %zu scene framework quest(s)", g_sceneQuests.size());
}

static bool CjbSceneActive()
{
    if (!g_sceneAware) return false;
    CjbDiscoverSceneQuests();
    for (auto* quest : g_sceneQuests) if (quest && quest->IsRunning()) return true;
    return false;
}

static void PublishCamera()
{
    if (!OpenBridge()) return;
    if (g_killDrift) ApplyDriftGuard();   // OFF by default: it blocked real look input, see DEVLOG
    CjAimLogTick();

    // cameraRoot->world reads back as identity/(0,0,128) on this runtime, so the render camera is
    // not written there. The player's 3D node is updated every frame; use its basis and lift to
    // eye height.
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* node = player ? player->Get3D() : nullptr;
    if (!node) return;

    const auto& w = node->world;
    BridgeHeader* h = (BridgeHeader*)g_bridge;

    // Gamebryo keeps basis vectors as columns of NiMatrix3. Row1 and column1 are the two plausible
    // "forward" picks; a standing player's facing is the horizontal one.
    // An actor's local forward is +Y, and the matrix maps local axes to world, so column 1 is the
    // facing. Rows looked horizontal too, which is why the first pick pointed the guest sideways.
    const float rowY[3] = { w.rotate.entry[1][0], w.rotate.entry[1][1], w.rotate.entry[1][2] };
    const float colY[3] = { w.rotate.entry[0][1], w.rotate.entry[1][1], w.rotate.entry[2][1] };
    const float* fwd = colY;

    static unsigned logN = 0;
    if ((logN++ % 120) == 1) {
        Log("node m=[%.3f %.3f %.3f | %.3f %.3f %.3f | %.3f %.3f %.3f] pos=(%.1f %.1f %.1f) rowY=(%.2f %.2f %.2f) colY=(%.2f %.2f %.2f) pick=%s",
            w.rotate.entry[0][0], w.rotate.entry[0][1], w.rotate.entry[0][2],
            w.rotate.entry[1][0], w.rotate.entry[1][1], w.rotate.entry[1][2],
            w.rotate.entry[2][0], w.rotate.entry[2][1], w.rotate.entry[2][2],
            w.translate.x, w.translate.y, w.translate.z,
            rowY[0], rowY[1], rowY[2], colY[0], colY[1], colY[2],
            (fwd == rowY) ? "row" : "col");
    }

    h->camSeq++;
    h->camPos[0] = w.translate.x;
    h->camPos[1] = w.translate.y;
    h->camPos[2] = w.translate.z + 120.0f;
    h->camRot[0] = fwd[0]; h->camRot[1] = fwd[1]; h->camRot[2] = fwd[2];
    h->camRot[3] = 0.0f;   h->camRot[4] = 0.0f;   h->camRot[5] = 0.0f;
    h->camRot[6] = 0.0f;   h->camRot[7] = 0.0f;   h->camRot[8] = 0.0f;
    h->camRot[3] = g_lastPitch;   // degrees, positive = looking up (guest reads this slot)
    if (auto* pl = RE::PlayerCharacter::GetSingleton())
        h->camRot[4] = pl->GetAngleZ() * 57.29578f;   // yaw in degrees, no matrix inference needed
    h->fovX = 80.0f;
    h->camValid = 1;
    h->pad[0] |= 1u;   // bit0 tells the guest to export only the weapon layer
    {
        static int ticks = 0;
        if ((ticks++ % 120) == 0)
            Log("tick: inWorld=%d pad1=%u pad2=%u pad3=%u", (int)g_inWorld.load(), h->pad[1], h->pad[2], h->pad[3]);
        if (g_driftFrames && (ticks % 120) == 0) {
            Log("drift guard: put back %u frames, yaw %.4f rad (%.2f deg) / pitch %.4f rad",
                g_driftFrames, g_driftYaw, g_driftYaw * 57.29578f, g_driftPitch);
            g_driftFrames = 0; g_driftYaw = 0.0f; g_driftPitch = 0.0f;
        }
    }
    {
        const float WU[3] = { 0.0f, 0.0f, 1.0f };
        float rt[3] = { WU[1]*fwd[2]-WU[2]*fwd[1], WU[2]*fwd[0]-WU[0]*fwd[2], WU[0]*fwd[1]-WU[1]*fwd[0] };
        float len = sqrtf(rt[0]*rt[0]+rt[1]*rt[1]+rt[2]*rt[2]);
        if (len < 1e-4f) { rt[0]=1.0f; rt[1]=0.0f; rt[2]=0.0f; len=1.0f; }
        rt[0]/=len; rt[1]/=len; rt[2]/=len;
        float upv[3] = { fwd[1]*rt[2]-fwd[2]*rt[1], fwd[2]*rt[0]-fwd[0]*rt[2], fwd[0]*rt[1]-fwd[1]*rt[0] };
        {
        // vertical look comes from the player's pitch angle, not from the body basis
        float angleX = 0.0f;
        if (auto* pl = RE::PlayerCharacter::GetSingleton())
            angleX = pl->GetAngleX();
        g_lastPitch = angleX * 57.29578f;
    }
    memcpy(g_lastFwd, fwd, sizeof(g_lastFwd));
    {
        auto* camNow = RE::PlayerCamera::GetSingleton();
        if (camNow) { g_lastCam[0] = camNow->pos.x; g_lastCam[1] = camNow->pos.y; g_lastCam[2] = camNow->pos.z; }
    }
        memcpy(g_lastRight, rt, sizeof(g_lastRight));
        memcpy(g_lastUp, upv, sizeof(g_lastUp));
    }
    h->camSeq++;

}
// ---------------------------------------------------------------- D3D
static ID3D11Device*             g_dev = nullptr;
static ID3D11DeviceContext*      g_ctx = nullptr;
static ID3D11Texture2D*          g_tex = nullptr;
static ID3D11ShaderResourceView* g_srv = nullptr;
static ID3D11VertexShader*       g_vs = nullptr;
static ID3D11PixelShader*        g_ps = nullptr;
static ID3D11SamplerState*       g_smp = nullptr;
static ID3D11BlendState*         g_blend = nullptr;
static ID3D11BlendState*         g_blendAlpha = nullptr;
static uint32_t                  g_lastFrameCount = 0;
static uint32_t                  g_drawn = 0;
static CjCrosshair               g_cross;
static CjFlash                   g_flash;
static bool                      g_showCross = false;   // off: its draw disturbs the UI state (black screen)
static bool                      g_hostFlash = false;   // off: the guest draws the flash at the real 3D muzzle; a
                                                       // screen-space star cannot know where the muzzle is
static float                     g_insetPct = 100.0f;   // 100 = full screen, 70 = centred 70% so the UI stays visible

static const char* kShader = R"(
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut VSMain(uint id : SV_VertexID)
{
    float2 p[3] = { float2(-1,-1), float2(3,-1), float2(-1,3) };
    VSOut o;
    o.pos = float4(p[id], 0, 1);
    o.uv = float2((p[id].x + 1) * 0.5, (p[id].y + 1) * 0.5);   // glReadPixels is bottom-up already
    return o;
}
Texture2D tex : register(t0);
SamplerState smp : register(s0);
float4 PSMain(VSOut i) : SV_Target
{
    float4 c = tex.Sample(smp, i.uv);
    // Magenta = guest background. Loosened so the anti-aliased rim of the weapon model (which is a
    // blend of the model colour and magenta) is keyed out as well, instead of leaving a pink fringe.
    // No colour key any more: the guest clears to alpha 0 and draws the weapon opaque, so the
    // alpha channel already says what belongs to the weapon. Keying by colour always left a fringe
    // wherever the model edge was anti-aliased.
    // Keyed pixels must also be black: keeping the magenta RGB while alpha is 0 still bleeds pink
    // wherever the blend is not exactly 0 or 1.
    // Additive effects (muzzle flash) land in the buffer with a black RGB and a solid alpha, so the
    // quad would read as a black square. Treat near-black as transparent and let the bright part
    // through.
    return float4(c.rgb, c.a);
}
)";
static bool BuildPipeline(ID3D11Device* dev)
{
    ID3DBlob* vsb = nullptr;
    ID3DBlob* psb = nullptr;
    ID3DBlob* err = nullptr;

    if (FAILED(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vsb, &err))) {
        Log("vs compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        if (vsb) vsb->Release();
        return false;
    }
    if (FAILED(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &psb, &err))) {
        Log("ps compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
        vsb->Release();
        return false;
    }
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &g_vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &g_ps);
    vsb->Release();
    psb->Release();

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    dev->CreateBlendState(&bd, &g_blend);

    D3D11_BLEND_DESC ba{};
    ba.RenderTarget[0].BlendEnable = TRUE;
    ba.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    ba.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    ba.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    ba.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    ba.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    ba.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    ba.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    HRESULT hrBlend = dev->CreateBlendState(&ba, &g_blendAlpha);
    Log("alpha blend state: hr=0x%08lX ptr=%p", hrBlend, (void*)g_blendAlpha);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;   // point sampling keeps the key colour exact; bilinear smears it
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    dev->CreateSamplerState(&sd, &g_smp);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = BRIDGE_W;
    td.Height = BRIDGE_H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(dev->CreateTexture2D(&td, nullptr, &g_tex)) || !g_tex) {
        Log("texture create failed");
        return false;
    }
    dev->CreateShaderResourceView(g_tex, nullptr, &g_srv);
    {
        char ini[MAX_PATH]{};
        GetModuleFileNameA(nullptr, ini, MAX_PATH);
        char* slash = strrchr(ini, '\\');
        if (slash) *slash = 0;
        strcat_s(ini, "\\Data\\SKSE\\Plugins\\CjBridge.ini");
        float v = (float)GetPrivateProfileIntA("Display", "InsetPercent", 100, ini);
        if (v < 0.0f) v = 0.0f; if (v > 100.0f) v = 100.0f; g_insetPct = v;   // 0 disables the composite
        Log("inset = %.0f%% (ini: %s)", g_insetPct, ini);
        g_hostFlash = GetPrivateProfileIntA("Effect", "HostFlash", 0, ini) != 0;
        Log("host flash = %s ([Effect] HostFlash)", g_hostFlash ? "on" : "off");
        g_killDrift = GetPrivateProfileIntA("Aim", "KillDrift", 0, ini) != 0;
        g_aimLog = GetPrivateProfileIntA("Aim", "Log", 0, ini) != 0;
        g_hitMarker = GetPrivateProfileIntA("Hit", "Marker", 0, ini) != 0;
        g_nativeImpact = GetPrivateProfileIntA("Hit", "Impact", 1, ini) != 0;
        g_decal = GetPrivateProfileIntA("Hit", "Decal", 1, ini) != 0;
        g_corpseNative = GetPrivateProfileIntA("Hit", "CorpseNative", 1, ini) != 0;
        {
            const int zoom = GetPrivateProfileIntA("Aim", "ZoomFOV", 25, ini);
            g_zoomFov = (zoom < 5 ? 5 : (zoom > 80 ? 80 : zoom)) * 1.0f;
            g_zoomWeaponOnly = GetPrivateProfileIntA("Aim", "ZoomWeaponOnly", 1, ini) != 0;
            Log("scope zoom: fov=%.0f weaponOnly=%d", g_zoomFov, (int)g_zoomWeaponOnly);
        }
        g_stagger = GetPrivateProfileIntA("Hit", "Stagger", 1, ini) != 0;
        {
            const int mag = GetPrivateProfileIntA("Hit", "StaggerMag", 60, ini);
            g_staggerMag = (mag < 0 ? 0 : (mag > 300 ? 300 : mag)) / 100.0f;
        }
        {
            const int dscale = GetPrivateProfileIntA("Hit", "DamageScale", 100, ini);
            g_damageScale = (dscale < 10 ? 10 : (dscale > 400 ? 400 : dscale)) / 100.0f;
        }
        g_fxBlood = GetPrivateProfileIntA("Hit", "Blood", 0, ini);
        g_fxSparks = GetPrivateProfileIntA("Hit", "Sparks", 0, ini);
        {
            const int scale = GetPrivateProfileIntA("Hit", "Scale", 100, ini);
            g_fxScale = (scale < 10 ? 10 : (scale > 400 ? 400 : scale)) / 100.0f;
        }
        Log("hit fx: marker=%d impact=%d stagger=%d(%.2f) blood=%d sparks=%d scale=%.2f",
            (int)g_hitMarker, (int)g_nativeImpact, (int)g_stagger, g_staggerMag, g_fxBlood, g_fxSparks, g_fxScale);
        g_respawnGuest = GetPrivateProfileIntA("Test", "GuestRespawn", 1, ini) != 0;
        g_autoStartGuest = GetPrivateProfileIntA("Guest", "AutoStart", 1, ini) != 0;
        {
            char dir[MAX_PATH]{};
            GetPrivateProfileStringA("Guest", "Dir", "D:\\Janimemod\\ac", dir, MAX_PATH, ini);
            if (dir[0]) strcpy_s(g_guestDir, dir);
            char args[MAX_PATH]{};
            GetPrivateProfileStringA("Guest", "Args", "ac_douze", args, MAX_PATH, ini);
            if (args[0]) strcpy_s(g_guestArgs, args);
            Log("guest: autostart=%d dir=%s args=%s", (int)g_autoStartGuest, g_guestDir, g_guestArgs);
        }
        g_testHooks = GetPrivateProfileIntA("Test", "Hooks", 1, ini) != 0;
        g_testClip = GetPrivateProfileIntA("Test", "Clip", 1, ini) != 0;
        g_testFusion = GetPrivateProfileIntA("Test", "Fusion", 1, ini) != 0;
        g_managePlayer = GetPrivateProfileIntA("View", "ManagePlayer", 0, ini) != 0;
        g_gunMode.store(GetPrivateProfileIntA("View", "StartGunMode", 0, ini) != 0);
        g_gunModeLogged = g_gunMode.load();
        Log("view: ManagePlayer=%d (0 = never touch the player's model/camera/weapons)", (int)g_managePlayer);
        Log("bisect: hooks=%d clip=%d fusion=%d", (int)g_testHooks, (int)g_testClip, (int)g_testFusion);
        if (g_aimLog) {
            if (!fopen_s(&g_aimFile, "D:\\Janimemod\\CjBridge\\aim.log", "w"))
                Log("aim log: recording every frame to aim.log");
            else g_aimLog = false;
        }
        Log("aim log = %s ([Aim] Log)", g_aimLog ? "on" : "off");
        Log("aim drift guard = %s ([Aim] KillDrift)", g_killDrift ? "on" : "off");
    }

    CjInitGun(dev);
    CjInitCrosshair(dev, g_cross);
    if (CjInitGlow(dev, g_glow)) Log("glow shader ready");
    else Log("glow shader FAILED");
    {
        char bmp[MAX_PATH]{}; GetModuleFileNameA(nullptr, bmp, MAX_PATH);
        char* sl = strrchr(bmp, '\\'); if (sl) *sl = 0;
        strcat_s(bmp, "\\Data\\SKSE\\Plugins\\CjBridge\\flash.bmp");
        if (CjInitFlash(dev, g_flash, bmp)) Log("flash texture ready %dx%d", g_flash.w, g_flash.h);
        else Log("flash texture missing (%s)", bmp);
    }
    Log("pipeline ready vs=%p ps=%p srv=%p", (void*)g_vs, (void*)g_ps, (void*)g_srv);
    return true;
}

// bit0 of pad[0]: the guest exports only the first-person weapon layer and clears to magenta.
static void Bridge_SetHandOnly( bool on )
{
    BridgeHeader* h = (BridgeHeader*)g_bridge;
    if (!h) return;
    if (on) h->pad[0] |= 1u; else h->pad[0] &= ~1u;
}

static void UploadGuestFrame()
{
    if (!g_ctx || !g_tex || !g_bridge) return;
    BridgeHeader* h = (BridgeHeader*)g_bridge;
    if (!h->frameValid || h->frameCount == g_lastFrameCount) return;
    g_lastFrameCount = h->frameCount;

    const uint8_t* src = g_bridge + BRIDGE_HDR;
    D3D11_MAPPED_SUBRESOURCE ms{};
    if (FAILED(g_ctx->Map(g_tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) return;
    for (unsigned y = 0; y < BRIDGE_H; ++y)
        memcpy((uint8_t*)ms.pData + (size_t)y * ms.RowPitch, src + (size_t)y * BRIDGE_W * 4, (size_t)BRIDGE_W * 4);
    g_ctx->Unmap(g_tex, 0);
}

// Draw into whatever render target the game has bound at this point. At the interface-start stage
// the engine has already picked this frame's buffer, so touching the other swap chain buffers is
// what produced the tearing (they can be on screen while we write them).
static void DrawGuestCurrentTarget()
{
    ID3D11RenderTargetView* target = nullptr;
    ID3D11DepthStencilView* gameDepth = nullptr;
    g_ctx->OMGetRenderTargets(1, &target, &gameDepth);
    if (!target) {
        if (gameDepth) gameDepth->Release();
        return;
    }

    ID3D11Resource* res = nullptr;
    target->GetResource(&res);
    D3D11_TEXTURE2D_DESC bd{};
    if (res) {
        ID3D11Texture2D* tex = nullptr;
        if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex)) && tex) {
            tex->GetDesc(&bd);
            tex->Release();
        }
        res->Release();
    }

    ID3D11VertexShader* oldVs = nullptr;
    ID3D11PixelShader* oldPs = nullptr;
    g_ctx->VSGetShader(&oldVs, nullptr, nullptr);
    g_ctx->PSGetShader(&oldPs, nullptr, nullptr);
    ID3D11ShaderResourceView* oldSrv = nullptr;
    g_ctx->PSGetShaderResources(0, 1, &oldSrv);
    ID3D11SamplerState* oldSmp = nullptr;
    g_ctx->PSGetSamplers(0, 1, &oldSmp);
    ID3D11BlendState* oldBlend = nullptr;
    FLOAT oldBlendFactor[4]{};
    UINT oldSampleMask = 0;
    g_ctx->OMGetBlendState(&oldBlend, oldBlendFactor, &oldSampleMask);
    ID3D11DepthStencilState* oldDss = nullptr;
    UINT oldStencilRef = 0;
    g_ctx->OMGetDepthStencilState(&oldDss, &oldStencilRef);
    ID3D11RasterizerState* oldRast = nullptr;
    g_ctx->RSGetState(&oldRast);
    ID3D11InputLayout* oldIl = nullptr;
    g_ctx->IAGetInputLayout(&oldIl);
    D3D11_PRIMITIVE_TOPOLOGY oldTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    g_ctx->IAGetPrimitiveTopology(&oldTopo);
    D3D11_VIEWPORT oldVp[8]{};
    UINT oldVpN = 8;
    g_ctx->RSGetViewports(&oldVpN, oldVp);

    // keep the game's depth bound but stop depth writes for our quad
    g_ctx->OMSetRenderTargets(1, &target, gameDepth);
    if (g_blendAlpha) g_ctx->OMSetBlendState(g_blendAlpha, nullptr, 0xFFFFFFFF);

    float fullW = bd.Width ? (float)bd.Width : (float)oldVp[0].Width;
    float fullH = bd.Height ? (float)bd.Height : (float)oldVp[0].Height;
    if (fullW < 1.0f || fullH < 1.0f) { fullW = 1920.0f; fullH = 1080.0f; }

    float vw = fullW * (g_insetPct / 100.0f);
    float vh = fullH * (g_insetPct / 100.0f);
    D3D11_VIEWPORT vp{ (fullW - vw) * 0.5f, (fullH - vh) * 0.5f, vw, vh, 0.0f, 1.0f };
    g_ctx->RSSetViewports(1, &vp);
    g_ctx->IASetInputLayout(nullptr);
    g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    g_ctx->VSSetShader(g_vs, nullptr, 0);
    g_ctx->PSSetShader(g_ps, nullptr, 0);
    g_ctx->PSSetShaderResources(0, 1, &g_srv);
    g_ctx->PSSetSamplers(0, 1, &g_smp);
    g_ctx->Draw(3, 0);

    g_ctx->VSSetShader(oldVs, nullptr, 0);
    g_ctx->PSSetShader(oldPs, nullptr, 0);
    g_ctx->PSSetShaderResources(0, 1, &oldSrv);
    g_ctx->PSSetSamplers(0, 1, &oldSmp);
    g_ctx->IASetInputLayout(oldIl);
    g_ctx->IASetPrimitiveTopology(oldTopo);
    if (oldVpN) g_ctx->RSSetViewports(oldVpN, oldVp);
    g_ctx->OMSetBlendState(oldBlend, oldBlendFactor, oldSampleMask);
    g_ctx->OMSetDepthStencilState(oldDss, oldStencilRef);
    g_ctx->RSSetState(oldRast);

    if (oldVs) oldVs->Release();
    if (oldPs) oldPs->Release();
    if (oldSrv) oldSrv->Release();
    if (oldSmp) oldSmp->Release();
    if (oldBlend) oldBlend->Release();
    if (oldDss) oldDss->Release();
    if (oldRast) oldRast->Release();
    if (oldIl) oldIl->Release();
    if (gameDepth) gameDepth->Release();
    // target stays bound (we restored nothing for it on purpose: the game set it, keep it)
    target->Release();

    if ((++g_drawn % 300) == 1) Log("composited %u frames (guest %u)", g_drawn, g_lastFrameCount);

    // Guest stall watchdog. The composite keeps showing the last exported frame, so a stalled guest
    // looks like "the gun vanished / the picture lags the camera" rather than like a crash.
    {
        static uint32_t watched = 0, lastChange = 0; static bool complained = false;
        const uint32_t now = GetTickCount();
        if (g_lastFrameCount != watched) { watched = g_lastFrameCount; lastChange = now; complained = false; }
        else if (!complained && lastChange && now - lastChange > 2000) {
            complained = true;
            Log("WARNING guest stalled: frame counter stuck at %u for %u ms (ac_client.exe hung?)",
                g_lastFrameCount, now - lastChange);
            if (g_respawnGuest) CjbRestartGuest();
        }
    }
}
// Combat feedback overlay: particles, hit marker, tracer. Drawn unconditionally (in world, no menu),
// unlike the old overlay block which sat behind g_showCross and therefore never ran - which is why the
// hit effects changed nothing on screen. Device state is saved and restored around the draws so
// Skyrim's own UI pass is unaffected.
static void CjbDrawCombatOverlay(ID3D11DeviceContext* ctx, float w, float h)
{
    if (!ctx || w < 32.0f || h < 32.0f) return;
    ID3D11Device* dev = g_dev;
    if (!dev) return;

    ID3D11BlendState* oldBlend = nullptr; FLOAT oldBf[4]{}; UINT oldMask = 0;
    ID3D11DepthStencilState* oldDss = nullptr; UINT oldSref = 0;
    ID3D11RasterizerState* oldRast = nullptr;
    ID3D11VertexShader* oldVs = nullptr; ID3D11PixelShader* oldPs = nullptr;
    ID3D11InputLayout* oldIl = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY oldTopo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    D3D11_VIEWPORT oldVp[4]{}; UINT oldVpN = 4;
    ctx->OMGetBlendState(&oldBlend, oldBf, &oldMask);
    ctx->OMGetDepthStencilState(&oldDss, &oldSref);
    ctx->RSGetState(&oldRast);
    ctx->VSGetShader(&oldVs, nullptr, nullptr);
    ctx->PSGetShader(&oldPs, nullptr, nullptr);
    ctx->IAGetInputLayout(&oldIl);
    ctx->IAGetPrimitiveTopology(&oldTopo);
    ctx->RSGetViewports(&oldVpN, oldVp);

    ID3D11DepthStencilState* noDepth = nullptr;
    {
        D3D11_DEPTH_STENCIL_DESC nd{};
        nd.DepthEnable = FALSE;
        nd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        nd.DepthFunc = D3D11_COMPARISON_ALWAYS;
        nd.StencilEnable = FALSE;
        dev->CreateDepthStencilState(&nd, &noDepth);
    }
    if (noDepth) ctx->OMSetDepthStencilState(noDepth, 0);
    D3D11_VIEWPORT vp{ 0.0f, 0.0f, w, h, 0.0f, 1.0f };
    ctx->RSSetViewports(1, &vp);

    {
        static uint32_t lastFxMs = 0;
        const uint32_t nowMs = GetTickCount();
        float dt = lastFxMs ? (nowMs - lastFxMs) * 0.001f : 0.016f;
        if (dt > 0.05f) dt = 0.05f;
        lastFxMs = nowMs;

        CjbDrawFx(ctx, dt);
        CjbDrawHitMarker(ctx);
    }

    ID3D11Buffer* nullCb[1] = { nullptr };
    ctx->VSSetConstantBuffers(0, 1, nullCb);
    ctx->PSSetConstantBuffers(0, 1, nullCb);
    ctx->OMSetDepthStencilState(oldDss, oldSref);
    if (oldDss) oldDss->Release();
    if (noDepth) noDepth->Release();
    if (oldBlend) { ctx->OMSetBlendState(oldBlend, oldBf, oldMask); oldBlend->Release(); }
    if (oldRast) { ctx->RSSetState(oldRast); oldRast->Release(); }
    ctx->VSSetShader(oldVs, nullptr, 0);
    ctx->PSSetShader(oldPs, nullptr, 0);
    if (oldVs) oldVs->Release();
    if (oldPs) oldPs->Release();
    ctx->IASetInputLayout(oldIl);
    if (oldIl) oldIl->Release();
    ctx->IASetPrimitiveTopology(oldTopo);
    if (oldVpN) ctx->RSSetViewports(oldVpN, oldVp);
}

// Skyrim draws its interface after the 3D scene and before the swap chain is presented. Hooking
// that entry point puts the composite under the UI instead of over it, which is the difference
// between "a texture pasted on the screen" and a frame that behaves like part of the game.
// The ID pair comes from CommunityShaders (src/Hooks.cpp, MenuManagerDrawInterfaceStart).
// Runs every frame on the game thread, independently of the camera publish: restoring the view must
// not depend on the player's third-person node being loaded, which it is not in first person.
static void CjbUpdateViewMode()
{
    if (!g_bridge) return;
    if (!g_inWorld.load(std::memory_order_relaxed)) return;
    BridgeHeader* h = (BridgeHeader*)g_bridge;

    // ---- keys (polled: this machine's low-level keyboard hook never delivers keys) ----
    static bool f8WasDown = false, f9WasDown = false, f10WasDown = false;
    static bool digitsWasDown[10]{};
    {
        const bool f8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
        if (f8 && !f8WasDown) g_gunMode.store(!g_gunMode.load());
        f8WasDown = f8;

        const bool f9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        if (f9 && !f9WasDown) g_manualPause = !g_manualPause;
        f9WasDown = f9;

        for (int d = 1; d <= 9; ++d) {
            const bool down = (GetAsyncKeyState('0' + d) & 0x8000) != 0;
            if (down && !digitsWasDown[d]) h->pad[5] = (uint32_t)d;
            digitsWasDown[d] = down;
        }

        const bool f10 = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
        if (f10 && !f10WasDown) {
            auto* plD = RE::PlayerCharacter::GetSingleton();
            auto dumpTree = [](const char* a_tag, RE::NiAVObject* a_root) {
                if (!a_root) { Log("dump[%s]: null", a_tag); return; }
                auto* node = netimmerse_cast<RE::NiNode*>(a_root);
                Log("dump[%s]: %s scale=%.2f culled=%d kids=%u", a_tag, a_root->name.c_str(),
                    a_root->local.scale, a_root->GetAppCulled() ? 1 : 0,
                    node ? static_cast<unsigned>(node->GetChildren().size()) : 0u);
                if (!node) return;
                for (auto& child : node->GetChildren()) {
                    auto* c = child.get();
                    if (!c) continue;
                    Log("  dump[%s]: %-30s scale=%.2f culled=%d", a_tag, c->name.c_str(),
                        c->local.scale, c->GetAppCulled() ? 1 : 0);
                }
            };
            if (plD) { dumpTree("3rd", plD->Get3D()); dumpTree("1st", plD->Get3D(true)); }
            Log("dump: done");
        }
        f10WasDown = f10;
    }

    // ---- trigger and scope, polled per frame (the hook delivers wheel only on this machine) ----
    {
        const bool gunNow = g_gunMode.load();
        const bool lmb = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
        const bool rmb = (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0;
        if (gunNow) {
            if (lmb) h->pad[1] |= 1u; else h->pad[1] &= ~1u;
            if (rmb) h->pad[1] |= 2u; else h->pad[1] &= ~2u;
        } else {
            h->pad[1] &= ~1u;
            h->pad[1] &= ~2u;
        }
    }

    // ---- scene hand-off ----
    g_sceneNow = g_manualPause || CjbSceneActive();
    if (g_manualPauseLogged != g_manualPause) {
        g_manualPauseLogged = g_manualPause;
        Log("compat: manual pause %s (F9)", g_manualPause ? "on" : "off");
    }

    // ---- view state machine ----
    // gun  : force first person (queued on the game thread), hide the vanilla first-person arms,
    //        sheathe the player's own weapon. Nothing else is touched.
    // free : the view belongs to the player; arms are asserted back only while actually in first
    //        person, and in third person the flag is left alone.
    // Model nodes (cull flags, scales) are never modified - that is what corrupted them before.
    const bool gunWantsView = g_managePlayer && !g_sceneNow && g_gunMode.load();

    if (gunWantsView) {
        // Anything that is not a first-person view has to be corrected: after a teleport the camera
        // can sit in a transition/vanity state, which is neither first nor third person, and the old
        // check then never fired.
        if (!camIsFirstPersonView()) {
            static uint32_t lastQueued = 0;
            const uint32_t nowQueued = GetTickCount();
            if (nowQueued - lastQueued > 400) {
                lastQueued = nowQueued;
                SKSE::GetTaskInterface()->AddTask([]() {
                    if (auto* camT = RE::PlayerCamera::GetSingleton()) camT->ForceFirstPerson();
                });
                Log("camera: queued first-person switch (gun mode)");
            }
        }
        SetFightingControls(false);   // no swing, no attack-camera sway: clicking only shoots
        if (auto* plGun = RE::PlayerCharacter::GetSingleton(); plGun && plGun->IsWeaponDrawn()) {
            plGun->DrawWeaponMagicHands(false);   // sheathe, never unequip
            Log("gun mode: weapon sheathed");
        }
    }

    if (!gunWantsView) SetFightingControls(true);

    {
        bool apply = false;
        bool wantShow = true;
        if (gunWantsView) { apply = true; wantShow = false; }
        else if (camIsFirstPersonView()) { apply = true; wantShow = true; }
        if (apply && GetTickCount() - g_fpGeomAt > 1000) {
            g_fpGeomAt = GetTickCount();
            g_fpGeometryHidden = wantShow;    // opposite of "hidden" so the state check lets it through
            CjbShowFirstPersonGeometry(wantShow);
        }
    }

    if (g_gunModeLogged != g_gunMode.load()) {
        g_gunModeLogged = g_gunMode.load();
        Log("mode: %s (F8)", g_gunModeLogged ? "gun - first person, arms hidden, trigger live"
                                             : "free - vanilla view, own weapon usable");
    }

    // ---- scope ----
    {
        static bool rmbPrev = false;
        static bool scopeOn = false;
        const uint32_t slot = h->pad[2] < 9u ? h->pad[2] : 6u;
        const bool rmb = (h->pad[1] & 2u) != 0;
        if (rmb && !rmbPrev) scopeOn = !scopeOn;
        rmbPrev = rmb;
        if (slot != 5u) scopeOn = false;
        const bool wantZoom = scopeOn && (!g_zoomWeaponOnly || slot == 5u) && g_zoomFov > 1.0f;
        CjbApplyScopeZoom(wantZoom && !g_sceneNow && g_gunMode.load() && g_managePlayer, g_zoomFov);
    }

    // ---- fire ----
    {
        const uint32_t now = GetTickCount();
        const CjGunStats st = GunFor(h->pad[2]);
        const uint32_t interval = st.intervalMs ? st.intervalMs : kFireIntervalMs;
        const bool triggerDown = (h->pad[1] & 1u) != 0;
        const bool canFire = triggerDown && (st.autoFire || !g_triggerWasDown) && now - g_lastFireMs >= interval;
        if (canFire && !g_sceneNow && g_gunMode.load()) {
            g_lastFireMs = now;
            HandleFire();
        }
        g_triggerWasDown = triggerDown;
    }
}

static void HookUIStart(std::int64_t a1);
static REL::Relocation<decltype(HookUIStart)> g_origUIStart;

static void HookUIStart(std::int64_t a1)
{
    if (g_inWorld.load(std::memory_order_relaxed))
        CjbUpdateViewMode();   // view/controls restored even when the camera publish bails out

    // D3D objects are created on the first call: the hook is installed at load time, when the
    // device may not exist yet.
    if (!g_dev) {
        g_dev = reinterpret_cast<ID3D11Device*>(RE::BSGraphics::Renderer::GetDevice());
        if (g_dev) {
            g_dev->GetImmediateContext(&g_ctx);
            BuildPipeline(g_dev);
        }
    }

    bool show = g_inWorld.load(std::memory_order_relaxed);
    if (show) {
        auto* pl = RE::PlayerCharacter::GetSingleton();
        if (!pl || !pl->Is3DLoaded()) show = false;
    }
    if (show) {
        auto* ui = RE::UI::GetSingleton();
        if (ui && (ui->IsMenuOpen("Loading Menu") || ui->IsMenuOpen("Main Menu"))) show = false;
    }

    if (g_gun.ready && show && g_ctx && g_insetPct <= 0.0f) {
        D3D11_VIEWPORT vpFull{ 0.0f, 0.0f, 0.0f, 0.0f };
        UINT n = 1;
        g_ctx->RSGetViewports(&n, &vpFull);
    }
    if (g_gun.ready && show && g_ctx && g_insetPct <= 0.0f) {
        D3D11_VIEWPORT vpNow{ 0.0f, 0.0f, 0.0f, 0.0f };
        UINT vpN = 1;
        g_ctx->RSGetViewports(&vpN, &vpNow);
        CjDrawGun(g_ctx, vpNow.Width, vpNow.Height, nullptr, g_lastFwd, g_lastRight, g_lastUp, g_lastFov);
    }
    // Skip the whole guest layer while any menu is open: Skyrim's own UI is on screen then, and
    // the upload plus the full-screen draw is exactly the extra cost that showed up as stutter in
    // the inventory / map / scoped cases.
    bool uiOnScreen = false;
    if (auto* uiNow = RE::UI::GetSingleton()) uiOnScreen = uiNow->GameIsPaused();   // menuStack is not empty during normal play

    if (!uiOnScreen && !g_sceneNow && g_gunMode.load() && g_insetPct > 0.0f && show && g_dev && g_ctx && g_vs && g_ps && g_srv && g_bridge) {
        auto* rw = RE::BSGraphics::Renderer::GetCurrentRenderWindow();
        if (rw && rw->swapChain) {
            UploadGuestFrame();
            DrawGuestCurrentTarget();
        }
    }
    {
        // Aim point: the guest HUD is not exported, so the host draws the crosshair.
        // Geometry here is clip space; only the crosshair bars need pixel sizes, so the target size is
        // queried once and shared by the crosshair path and the combat feedback path.
        auto* ctxNow = g_ctx;
        auto* rwNow = RE::BSGraphics::Renderer::GetCurrentRenderWindow();
        ID3D11RenderTargetView* rtv = nullptr;
        float cwOverlay = 0.0f, chOverlay = 0.0f;
        if (ctxNow) {
            ctxNow->OMGetRenderTargets(1, &rtv, nullptr);
            if (rtv) {
                ID3D11Resource* res = nullptr;
                rtv->GetResource(&res);
                if (res) {
                    ID3D11Texture2D* tex = nullptr;
                    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&tex)) && tex) {
                        D3D11_TEXTURE2D_DESC td{};
                        tex->GetDesc(&td);
                        cwOverlay = (float)td.Width;
                        chOverlay = (float)td.Height;
                        tex->Release();
                    }
                    res->Release();
                }
                rtv->Release();
            }
        }
        if (ctxNow && rwNow && g_inWorld.load()) {
            if (g_showCross) {
                CjDrawCrosshair(ctxNow, g_cross, cwOverlay, chOverlay, g_showCross);
                if (g_hostFlash && !g_flash.ready && g_flashMs && (GetTickCount() - g_flashMs) < 60) {
                    const float fade = 1.0f - (float)(GetTickCount() - g_flashMs) / 60.0f;
                    const float cx = -0.02f, cy = -0.10f, sz = 0.055f * (0.6f + 0.4f * fade);
                    const float col[4] = { 4.0f * fade, 3.4f * fade, 2.0f * fade, fade };
                    CjDrawQuad(ctxNow, g_cross, cx - sz, cy - sz, cx + sz, cy + sz, col);
                }
                if (g_hostFlash && !g_flash.ready) CjbDrawFlash(ctxNow, g_cross);
                {
                    const uint32_t age = g_flashMs ? GetTickCount() - g_flashMs : 9999u;
                    if (g_hostFlash && age < 70) {
                        const float fade = 1.0f - (float)age / 70.0f;
                        const float s = 0.06f * (0.6f + 0.4f * fade);
                        CjDrawFlashTex(ctxNow, g_flash, g_smp, -s, -0.06f - s, s, -0.06f + s, fade);
                    }
                }
            }
            // Unconditional: this is the whole point of the hit feedback work, and it used to sit
            // behind g_showCross (off by default), so none of it was ever drawn.
            CjbDrawCombatOverlay(ctxNow, cwOverlay, chOverlay);
        }
    }

    PublishCamera();   // once per frame, on the game thread, before anything is drawn
    {
        auto* uiNow = RE::UI::GetSingleton();
        const bool paused = uiNow && uiNow->GameIsPaused();
        g_menuOpenCache.store(paused || (uiNow && !uiNow->menuStack.empty()), std::memory_order_relaxed);
        if (g_testClip) CjbClipCursor(g_inWorld.load(), paused);
    }
    g_origUIStart(a1);
}

static void InstallUIHook()
{
    // MinHook relocates the prologue itself, which is safer than hand-writing a branch over the
    // first five bytes (the earlier attempt crashed before our thunk ever ran).
    void* addr = reinterpret_cast<void*>(REL::ID(82084).address());   // AE 1.6.x
    if (!addr) { Log("REL 82084 unresolved"); return; }
    if (MH_Initialize() != MH_OK) { Log("MH_Initialize failed"); return; }
    MH_STATUS st = MH_CreateHook(addr, &HookUIStart, (void**)&g_origUIStart);
    Log("MH_CreateHook(UI) -> %d at %p", (int)st, addr);
    if (st != MH_OK) return;
    st = MH_EnableHook(addr);
    Log("MH_EnableHook(UI) -> %d", (int)st);
}
// ---------------------------------------------------------------- entry
// Give a starting kit. Form IDs are vanilla base-game records; anything that fails to resolve is
// logged and skipped rather than guessed at, so a wrong ID cannot take the game down.
static void GiveStartingGear()
{
    static const struct { RE::FormID id; const char* what; bool equip; } kKit[] = {
        { 0x00012E49, "Iron Armor",     true  },
        { 0x00012E4B, "Iron Boots",     true  },
        { 0x00012E46, "Iron Gauntlets", true  },
        { 0x00012E4D, "Iron Helmet",    true  },
        { 0x00012EB7, "Iron Sword",     true  },
        { 0x00012EB6, "Iron Shield",    true  },
        { 0x0000000F, "Gold",           false },
    };

    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) { Log("gear: no player"); return; }

    auto* equip = RE::ActorEquipManager::GetSingleton();
    for (const auto& item : kKit) {
        auto* form = RE::TESForm::LookupByID(item.id);
        if (!form) { Log("gear: 0x%08X (%s) did not resolve", item.id, item.what); continue; }
        const auto count = (item.id == 0x0000000F) ? 500 : 1;
        auto* bound0 = form->As<RE::TESBoundObject>();
        if (!bound0) { Log("gear: %s is not a bound object", item.what); continue; }
        player->AddObjectToContainer(bound0, nullptr, count, nullptr);
        if (item.equip && equip)
            equip->EquipObject(player, bound0, nullptr, 1, nullptr, true, false, false, false);
        Log("gear: gave %s x%d", item.what, count);
    }
}
// ---------------------------------------------------------------- input channel
// The host owns the keyboard, so the guest can never read it. These hooks publish the few buttons
// the bridge needs (fire, reload, weapon switch) into pad[1]; the guest turns them into +attack /
// use commands. No window focus is moved.
static HHOOK g_kbHook = nullptr;
static HHOOK g_mouseHook = nullptr;

static LRESULT CALLBACK CjKbProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION && g_bridge) {
        const auto* kb = reinterpret_cast<KBDLLHOOKSTRUCT*>(lParam);
        BridgeHeader* h = (BridgeHeader*)g_bridge;
        bool down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
        switch (kb->vkCode) {
        case 'R':
            // Draw/sheathe belongs to the player everywhere except gun mode, where the bridge owns
            // the weapon: swallowing the key there keeps the engine from starting a draw it would
            // immediately have undone (a one-frame weapon flash and the raised-fists stance).
            if (g_inWorld.load(std::memory_order_relaxed) && !g_menuOpenCache.load(std::memory_order_relaxed) &&
                g_gunMode.load())
                return 1;
            break;
        // F8/F9/weapon slots are polled in the frame update; handling them here too made every
        // keypress count twice, which is why the mode switch felt stuck.
        }
    }
    return CallNextHookEx(g_kbHook, code, wParam, lParam);
}

static LRESULT CALLBACK CjMouseProc(int code, WPARAM wParam, LPARAM lParam)
{
    if (code == HC_ACTION && g_bridge) {
        BridgeHeader* h = (BridgeHeader*)g_bridge;   // restored: the swallow edits dropped it
        const bool menuOpen = g_menuOpenCache.load(std::memory_order_relaxed);
        // Buttons are owned by the per-frame polling below: the hook used to also write pad[1],
        // and the two writers fighting each other made automatic fire stutter.

        if (wParam == WM_MOUSEWHEEL) {
            const auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lParam);
            const short delta = (short)HIWORD(ms->mouseData);
            static unsigned upCount = 0, downCount = 0;
            if (delta > 0) upCount++; else downCount++;
            h->pad[3] = ((downCount & 0xFFFFu) << 16) | (upCount & 0xFFFFu);
            if (g_inWorld.load() && !menuOpen && g_gunMode.load()) return 1;   // only inside the world; menus keep their wheel
        }
    }
    return CallNextHookEx(g_mouseHook, code, wParam, lParam);
}

static DWORD WINAPI CjHookThread(void*)
{
    // The hook procedure is dispatched to the thread that installed the hook, so it gets its own
    // thread and message pump: the render thread must never sit between a mouse event and the game.
    g_kbHook = SetWindowsHookExA(WH_KEYBOARD_LL, CjKbProc, GetModuleHandleA(nullptr), 0);
    g_mouseHook = SetWindowsHookExA(WH_MOUSE_LL, CjMouseProc, GetModuleHandleA(nullptr), 0);
    Log("input hooks (own thread): kb=%p mouse=%p", (void*)g_kbHook, (void*)g_mouseHook);

    MSG msg{};
    while (GetMessageA(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}
static void InstallInputHooks()
{
    static bool started = false;
    if (started) return;
    started = true;
    CloseHandle(CreateThread(nullptr, 0, CjHookThread, nullptr, 0, nullptr));
}

// Firing goes through the engine's own crosshair pick: it already holds the object under the
// reticle and the exact world-space collision point, so no hand-rolled physics ray is needed.
static void HandleFire()
{
    // A real ray, like the guest's hitscan: origin at the camera, direction from the view angles.
    // The physics ray gives the wall distance, so an actor behind cover is not hit, and the actor
    // test is "body within radius of the ray" rather than a wide cone.
    auto* pl = RE::PlayerCharacter::GetSingleton();
    auto* cam = RE::PlayerCamera::GetSingleton();
    auto* lists = RE::ProcessLists::GetSingleton();

    if (!pl || !cam || !lists) return;

    const uint32_t slot = g_bridge ? ((BridgeHeader*)g_bridge)->pad[2] : 6u;
    const CjGunStats stats = GunFor(slot);

    const RE::NiPoint3 from = cam->pos;
    const float a = -g_lastPitch * 3.14159265f / 180.0f;
    const RE::NiPoint3 fwd{ g_lastFwd[0] * std::cos(a), g_lastFwd[1] * std::cos(a), std::sin(a) };

    // Grenades were dropped by request: the slot does nothing rather than quietly hitscanning.
    if (slot == 7u) {
        static bool warned = false;
        if (!warned) { warned = true; Log("grenade slot: grenades are disabled"); }
        return;
    }

    // The engine Pick() entry needs a fully initialised bhkPickData (collectors, filter) and
    // calling it with a bare struct crashed the game on the first shot. Occlusion is therefore
    // left out for now: the ray test below still hits only what the crosshair points at.
    const float wallDist = stats.range;

    const RE::NiPoint3 rayEnd{ from.x + fwd.x * wallDist, from.y + fwd.y * wallDist, from.z + fwd.z * wallDist };
    const CjWorldHit worldHit = CjbWorldRay(from, rayEnd);
    const float worldDist = worldHit.hit ? worldHit.distance : wallDist;
    // Armour, helmets and skin are collidables that belong to the actor: if the cast resolves to an
    // actor, that is a body hit (with a far better impact point than the bound sphere), not a wall.
    RE::Actor* rayActor = nullptr;
    if (worldHit.hit && worldHit.ref) {
        rayActor = worldHit.ref->As<RE::Actor>();
        if (rayActor == pl) rayActor = nullptr;
    }
    const float blockDist = (worldHit.hit && !rayActor) ? worldHit.distance : wallDist;

    RE::ActorHandle bestHandle;                       // hold a handle, not a raw pointer: damaging an
                                                      // actor can unload it mid-loop
    RE::NiPoint3 bestCenter{};
    float bestRadius = 0.0f;
    float bestT = wallDist;
    RE::Actor* bestHit = nullptr;
    for (auto& handle : lists->highActorHandles) {
        auto* actor = handle.get().get();
        if (!actor || actor == pl) continue;
        const bool corpse = actor->IsDead();
        auto* av = actor->AsActorValueOwner();
        if (!corpse && (!av || av->GetActorValue(RE::ActorValue::kHealth) <= 0.0f)) continue;

        // Aim at the body's own bound, not a guessed chest height: a corpse that fell over is nowhere
        // near "position + 70", and the bound also gives the radius the hit sphere test needs.
        RE::NiPoint3 c = actor->GetPosition();
        float radius = corpse ? 70.0f : 45.0f;
        if (auto* body = actor->Get3D()) {
            c = body->worldBound.center;
            if (body->worldBound.radius > 20.0f) radius = body->worldBound.radius;
            else c.z += corpse ? 20.0f : 70.0f;
        } else {
            c.z += corpse ? 20.0f : 70.0f;
        }
        const RE::NiPoint3 d{ c.x - from.x, c.y - from.y, c.z - from.z };
        const float t = d.x * fwd.x + d.y * fwd.y + d.z * fwd.z;
        // A body on the ground has the ground right in front of it: allow the hit to land a body
        // radius behind the first static, otherwise a corpse could never be shot.
        if (t <= 0.0f || t >= bestT || t > blockDist + radius) continue;
        const float px = d.x - fwd.x * t, py = d.y - fwd.y * t, pz = d.z - fwd.z * t;
        const float perp = std::sqrt(px * px + py * py + pz * pz);
        if (perp > radius) continue;
        bestT = t;
        bestHandle = handle;
        bestHit = actor;
        bestCenter = c;
        bestRadius = radius;
    }

    RE::Actor* best = bestHandle ? bestHandle.get().get() : nullptr;
    if (!best) best = bestHit;
    float rayT = 0.0f;                     // set when the shot landed through the raycast itself
    if (rayActor && (!best || worldHit.distance < bestT)) {
        best = rayActor;
        rayT = worldHit.distance;
        bestT = worldHit.distance;
        bestRadius = 0.0f;
    }
    const bool occluded = worldHit.hit && !rayActor && worldDist + 4.0f < bestT - bestRadius;
    const char* source = best && !occluded ? (bestRadius > 0.0f ? "actor-bound" : "actor-ray") :
                         worldHit.hit ? (worldHit.ref == pl ? "player-surface" : "world-surface") : "miss";
    Log("shot: source=%s rayDist=%.1f layer=%u ref=%08X mat=%08X normal=(%.2f,%.2f,%.2f) radius=%.1f",
        source, worldDist, static_cast<unsigned>(worldHit.layer), worldHit.ref ? worldHit.ref->GetFormID() : 0u,
        worldHit.material ? worldHit.material->GetFormID() : 0u, worldHit.normal.x, worldHit.normal.y,
        worldHit.normal.z, bestRadius);
    if (!best) {
        if (worldHit.hit) {
            CjbSpawnSurfaceImpact(worldHit, fwd);   // dust on the wall/ground the shot ran into
            Log("fire: wall hit at %.0f (%s)", worldDist, worldHit.ref && worldHit.ref->GetBaseObject()
                ? worldHit.ref->GetBaseObject()->GetName() : "static");
        } else {
            Log("fire: ray clean to %.0f", wallDist);
        }
        return;
    }
    if (worldHit.hit && !rayActor && worldDist + 4.0f < bestT - bestRadius) {
        // Wall in the way: the bullet stops on the surface, the actor behind it is untouched.
        CjbSpawnSurfaceImpact(worldHit, fwd);
        Log("fire: blocked by geometry at %.0f (actor was at %.0f)", worldDist, bestT);
        return;
    }
    auto* av = best->AsActorValueOwner();
    const float before = av ? av->GetActorValue(RE::ActorValue::kHealth) : 0.0f;
    const float totalDamage = stats.damage * stats.pellets;
    // Land the impact on the body's surface rather than at the centre of its bound: the decal is
    // projected along the shot from this point, so an origin inside the mesh shows nothing.
    float surfaceT = rayT > 0.0f ? rayT : bestT;
    if (bestRadius > 1.0f) {
        const RE::NiPoint3 oc{ from.x - bestCenter.x, from.y - bestCenter.y, from.z - bestCenter.z };
        const float b = oc.x * fwd.x + oc.y * fwd.y + oc.z * fwd.z;
        const float cc = oc.x * oc.x + oc.y * oc.y + oc.z * oc.z - bestRadius * bestRadius;
        const float disc = b * b - cc;
        if (disc > 0.0f) {
            const float tHit = -b - std::sqrt(disc);
            if (tHit > 1.0f && tHit < bestT) surfaceT = tHit;
        }
    }
    const RE::NiPoint3 hitPoint{ from.x + fwd.x * surfaceT, from.y + fwd.y * surfaceT, from.z + fwd.z * surfaceT };
    // One path for both: the engine's own hit plays the impact (blood included), so a corpse gets
    // exactly what a living actor gets. Our own particle spawn is only used when the native routine
    // could not be resolved, because a hand-placed particle at a guessed point is what looked fake.
    const bool corpse = best->IsDead();
    auto* processHitFn = CjbResolveProcessHit();
    if (corpse && !g_corpseNative) processHitFn = nullptr;   // [Hit] CorpseNative=0 -> our own particle
    if (!processHitFn) {
        CjbSpawnHitFx(hitPoint, fwd);
        CjbSpawnImpact(best, hitPoint, fwd);
    }
    if (!corpse) CjbNativeStagger(best, from);
    // Blood on the body itself works for dead and living alike; this is the engine's own hit shader.
    if (auto* shader = CjbBloodShader()) best->ApplyEffectShader(shader, 2.5f);
    g_hitMs = GetTickCount();
    g_hitKill = !corpse && (before <= totalDamage + 1.0f);
    // HandleHealthDamage is the entry the engine itself uses when an actor is damaged by another
    // actor: it is what registers the attacker (aggro, crime report, hit reaction). Plain DoDamage
    // skipped all of that, which is why nothing reacted and no bounty appeared.
    // The killing blow is clamped away from this path: leaving it to the engine re-enters the death
    // and AI code from a frame tick and crashed the game (HANDOFF 6.5); the last point is finished
    // on the ActorValue path instead.
    {
        // Skyrim's own hit first: crime report, aggro, hit reaction and kill credit belong to the
        // engine, and a hand-filled HitData does not get the difficulty multiplier applied.
        // A corpse gets a minimal hit: enough for the engine to run its own impact code, not enough
        // to matter on an actor that is already dead.
        const float req0 = corpse ? 1.0f * g_damageScale : totalDamage * g_damageScale;
        if (!corpse) best->SetBeenAttacked(true);
        auto* processHit = processHitFn;
        if (processHit) {
            auto* hit = RE::HitData::Create(pl, best, nullptr, false);
            if (hit) {
                hit->hitPosition = hitPoint;
                hit->hitDirection = fwd;
                hit->totalDamage = req0;
                hit->physicalDamage = req0;
                hit->targetedLimbDamage = 0.0f;
                hit->percentBlocked = 0.0f;
                hit->resistedPhysicalDamage = 0.0f;
                hit->resistedTypedDamage = 0.0f;
                hit->reflectedDamage = 0.0f;
                hit->sneakAttackBonus = 1.0f;
                hit->criticalEffect = nullptr;
                hit->stagger = 0.0f;
                hit->flags.reset(RE::HitData::Flag::kBlocked, RE::HitData::Flag::kBlockWithWeapon,
                                 RE::HitData::Flag::kBlockCandidate, RE::HitData::Flag::kCritical,
                                 RE::HitData::Flag::kSneakAttack, RE::HitData::Flag::kPowerAttack,
                                 RE::HitData::Flag::kBash, RE::HitData::Flag::kTimedBash,
                                 RE::HitData::Flag::kDisarm, RE::HitData::Flag::kMeleeAttack);
                hit->flags.set(RE::HitData::Flag::kIgnoreCritical);
                processHit(best, *hit);
                hit->~HitData();
                RE::free(hit);
            }
            if (corpse) {
                // No hand-rolled particle: the point is to get the engine's own blood, the same one a
                // living actor gets. processHit with 0 damage was ignored, so it is given a real hit.
                {
                    const float corpseDamage = 1.0f * g_damageScale;
                    best->HandleHealthDamage(nullptr, corpseDamage);
                }
                // Ask the impact manager directly, with the node rotation flags the engine passes.
                if (auto* mgr = RE::BGSImpactManager::GetSingleton()) {
                    if (best->GetRace() && best->GetRace()->impactDataSet) {
                        const char* node = "";
                        float bestD = 3.4e38f;
                        if (auto* body = best->Get3D()) {
                            if (auto* bone = CjbNearestBone(body, hitPoint, bestD))
                                if (!bone->name.empty()) node = bone->name.c_str();
                        }
                        // The engine returns 0 for some bones (feet/calves showed up most): retry a
                        // couple of torso nodes before giving up, since a missing impact is visible.
                        const char* candidates[3] = { node, "NPC Spine1 [Spn1]", "NPC Pelvis [Pelv]" };
                        bool ok = false;
                        for (const char* candidate : candidates) {
                            if (!candidate || !*candidate) continue;
                            RE::NiPoint3 d = fwd;
                            ok = mgr->PlayImpactEffect(best, best->GetRace()->impactDataSet, candidate, d,
                                                       100.0f, true, true);
                            if (ok) { Log("corpse impact: PlayImpactEffect node='%s' -> 1", candidate); break; }
                        }
                        if (!ok) Log("corpse impact: PlayImpactEffect rejected every node");
                    }
                }
                // The corpse body refuses skin decals, so the blood is also stamped on the ground.
                auto* blood = CjbBloodImpactFromSet(CjbSurfaceImpactSet());
                if (!blood && best->GetRace() && best->GetRace()->impactDataSet)
                    blood = CjbBloodImpactFromSet(best->GetRace()->impactDataSet);
                CjbBloodOnGround(hitPoint, blood, fwd);
                Log("fire: corpse impact %s dist=%.0f", best->GetName(), bestT);
                return;
            }
        } else {
            // Fallback: DoDamage scales by difficulty (measured 48 asked, 96 landed), so the lethal
            // decision is predicted from the last observed ratio and the killing point stays off the
            // engine path (it re-enters the death/AI code from a frame tick - HANDOFF 6.5).
            const float predicted = req0 * g_dmgMult;
            const bool lethal = before <= predicted + 1.0f;
            float req = lethal ? (before - 1.0f) / (g_dmgMult > 0.25f ? g_dmgMult : 0.25f) : req0;
            if (req < 0.0f) req = 0.0f;
            if (req > 0.0f) best->DoDamage(req, pl, false);
            const float landed = before - av->GetActorValue(RE::ActorValue::kHealth);
            if (req > 1.0f && landed > 0.5f) {
                const float ratio = landed / req;
                if (ratio > 0.25f && ratio < 4.0f) g_dmgMult = ratio;
            }
            if (lethal) {
                for (int i = 0; i < stats.pellets; ++i) {
                    if (av->GetActorValue(RE::ActorValue::kHealth) <= 0.0f) break;
                    av->DamageActorValue(RE::ActorValue::kHealth, stats.damage);
                }
            }
        }
    }
    const float after = av->GetActorValue(RE::ActorValue::kHealth);
    Log("fire: slot=%u hit %s dist=%.0f pellets=%d dmg=%.0f scale=%.2f hp %.1f -> %.1f",
        g_bridge ? ((BridgeHeader*)g_bridge)->pad[2] : 0u, best->GetName(), bestT, stats.pellets,
        totalDamage, g_damageScale * g_dmgMult, before, after);
}

// The guest sometimes stops its render loop a few frames in (frame counter stuck at 9, measured three
// times now: 20:31, 20:33, and earlier in the session log). Everything the bridge takes from it -
// muzzle flash, firing animation, weapon switching - dies with it, while the host keeps compositing
// the last frame it received. Restarting it is cheaper than chasing the stall.
static bool CjbGuestRunning()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    PROCESSENTRY32 pe{};
    pe.dwSize = sizeof(pe);
    if (Process32First(snap, &pe)) {
        do {
            if (_stricmp(pe.szExeFile, "ac_client.exe") == 0) { found = true; break; }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    return found;
}

// Starting the guest from inside the plugin is what makes the plain SKSE shortcut enough: the host
// already kills it on unload, so its lifetime follows Skyrim's.
static void CjbStartGuest()
{
    if (!g_autoStartGuest || CjbGuestRunning()) return;
    char exe[MAX_PATH]{};
    strcpy_s(exe, g_guestDir);
    strcat_s(exe, "\\ac_client.exe");
    if (GetFileAttributesA(exe) == INVALID_FILE_ATTRIBUTES) {
        Log("guest: %s not found, not starting", exe);
        return;
    }
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(exe, const_cast<char*>(g_guestArgs), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, g_guestDir, &si, &pi)) {
        Log("guest: CreateProcess failed (%lu)", GetLastError());
        return;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    Log("guest: started from %s", g_guestDir);
}

static void CjbRestartGuest()
{
    static uint32_t lastRestart = 0;
    static int restarts = 0;
    const uint32_t now = GetTickCount();
    if (lastRestart && now - lastRestart < 30000u) return;   // one attempt per 30 s
    if (restarts >= 5) return;
    lastRestart = now;
    ++restarts;

    CjKillGuest();
    Sleep(200);
    CjbStartGuest();
    Log("guest restart: relaunched ac_client.exe (attempt %d)", restarts);
}

// The guest has no window; if Skyrim dies without the launcher running, it would linger invisibly.
static void CjKillGuest()
{
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32 pe{};
    pe.dwSize = sizeof(pe);
    if (Process32First(snap, &pe)) {
        do {
            if (_stricmp(pe.szExeFile, "ac_client.exe") == 0) {
                HANDLE h = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID);
                if (h) { TerminateProcess(h, 0); CloseHandle(h); }
            }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
}
static void MessageHandler(SKSE::MessagingInterface::Message* msg)
{
    switch (msg->type) {
    case SKSE::MessagingInterface::kPostLoadGame:
    case SKSE::MessagingInterface::kNewGame:
        g_inWorld.store(true);
        Log("entered world - compositing enabled");
        CjbStartGuest();   // the guest's lifetime belongs to the plugin; one shortcut is enough
        // NOTE: do NOT register raw input here. Skyrim takes the mouse through raw input, and a second
        // registration (RIDEV_INPUTSINK) takes the events away from the game - the mouse dies outright.
        // Logged proof: 18:30 run, "raw input listening" -> camera matrix frozen for 11 s, no look at all.
        OpenBridge();          // the input hooks write into this mapping
        if (g_testHooks) InstallInputHooks();   // mouse/keyboard -> pad[], consumed by the guest
        {
            char ini[MAX_PATH]{};
            GetModuleFileNameA(nullptr, ini, MAX_PATH);
            char* slash = strrchr(ini, '\\');
            if (slash) *slash = 0;
            strcat_s(ini, "\\Data\\SKSE\\Plugins\\CjBridge.ini");
            if (GetPrivateProfileIntA("Startup", "GiveGear", 0, ini) != 0)
                GiveStartingGear();
        }
        static bool viewmodelEnabled = [] {
            char ini[MAX_PATH]{};
            GetModuleFileNameA(nullptr, ini, MAX_PATH);
            char* slash = strrchr(ini, '\\');
            if (slash) *slash = 0;
            strcat_s(ini, "\\Data\\SKSE\\Plugins\\CjBridge.ini");
            return GetPrivateProfileIntA("Viewmodel", "Enable", 0, ini) != 0;
        }();
        if (!viewmodelEnabled) return;

        // Everything below touches the model DB and the scene graph, so it must run on the game's
        // main thread; doing it from a worker was what crashed right after the texture log.
        std::thread([] {
            Sleep(3000);   // let the player's 3D finish building
            if (auto* tasks = SKSE::GetTaskInterface()) {
                tasks->AddTask([] {
                    CjMesh mesh;
                    char bin[MAX_PATH]{};
                    GetModuleFileNameA(nullptr, bin, MAX_PATH);
                    char* slash = strrchr(bin, '\\');
                    if (slash) *slash = 0;
                    const std::string base = bin;
                    const std::string meshPath = base + "\\Data\\SKSE\\Plugins\\CjBridge\\v_ak47.bin";

                    if (!CjLoadMesh(meshPath.c_str(), mesh)) { Log("viewmodel: mesh load failed"); return; }

                    auto* player = RE::PlayerCharacter::GetSingleton();
                    RE::NiNode* host = player ? static_cast<RE::NiNode*>(player->Get3D()) : nullptr;
                    if (!host) { Log("viewmodel: no player 3D"); return; }

                    RE::NiSourceTexture* diffuse = nullptr;
                    {
                        const std::string bmp = base + "\\Data\\SKSE\\Plugins\\CjBridge\\v_ak47_0.bmp";
                        std::vector<std::uint8_t> rgba;
                        int w = 0, h = 0;
                        if (CjLoadBMP(bmp.c_str(), rgba, w, h)) {
                            diffuse = CjMakeTexture((std::uint32_t)w, (std::uint32_t)h, rgba.data(), "cj_v_ak47");
                            Log("viewmodel: texture %dx%d -> %p", w, h, (void*)diffuse);
                        } else {
                            Log("viewmodel: texture load failed (%s)", bmp.c_str());
                        }
                    }

                    if (auto* shape = CjBuildViewmodel(mesh, diffuse, "viewmodel")) {
                        g_viewmodelShape.reset(shape);
                        shape->local = RE::NiTransform();   // geometry keeps a unit transform

                        // Two levels as the reference does: a plain NiNode holds the shape and that
                        // node is parented into the scene. A static BSTriShape parented straight
                        // onto a skinned skeleton node takes the skinned path and crashes.
                        auto* root = RE::NiNode::Create(0);
                        if (root) {
                            root->name = "CjViewmodelRoot";
                            root->AttachChild(shape, true);
                            root->local.translate = RE::NiPoint3(25.0f, 30.0f, 20.0f);
                            root->local.scale = 1.0f;
                            host->AttachChild(root, true);
                            g_viewmodelRoot.reset(root);
                            Log("viewmodel attached: root %p -> %s (shape %p)",
                                (void*)root, host->name.c_str(), (void*)shape);
                        } else {
                            Log("viewmodel: NiNode::Create failed");
                        }
                    }
                });   // closes AddTask lambda
            }
        }).detach();
        return;
    case SKSE::MessagingInterface::kPreLoadGame:
    case SKSE::MessagingInterface::kPostLoad:
        g_inWorld.store(false);
        return;
    default:
        break;
    }

    if (msg->type == SKSE::MessagingInterface::kDataLoaded) {
        {
            CjMesh mesh;
            char bin[MAX_PATH]{};
            GetModuleFileNameA(nullptr, bin, MAX_PATH);
            char* slash = strrchr(bin, '\\');
            if (slash) *slash = 0;
            strcat_s(bin, "\\Data\\SKSE\\Plugins\\CjBridge\\v_ak47.bin");
            if (CjLoadMesh(bin, mesh)) {
                Log("viewmodel mesh loaded: %zu verts, %zu indices from %s",
                    mesh.verts.size(), mesh.indices.size(), bin);
            } else {
                Log("viewmodel NOT loaded (%s)", bin);
            }
        }

        // Hook here: the game is not rendering yet, so patching the function cannot tear an
        // instruction another thread is executing.
        // Engine state must only be touched from the game thread: the detached worker that used to
        // call GetAngleZ / CullNode / actor damage raced the renderer and is the likely crash source.
        // The camera is published every frame at the top of HookUIStart instead.
        OpenBridge();          // mapping first: the frame tick publishes into it
        InstallUIHook();       // per-frame hook: publishes the camera and composites the guest
    }
}

extern "C" __declspec(dllexport) constinit SKSE::PluginVersionData SKSEPlugin_Version = [] {
    SKSE::PluginVersionData v;
    v.PluginVersion(REL::Version{ 0, 1, 0, 0 });
    v.PluginName("CjBridge");
    v.AuthorName("Janimemod");
    v.UsesAddressLibrary();
    v.UsesUpdatedStructs();
    v.CompatibleVersions({ SKSE::RUNTIME_SSE_LATEST });
    return v;
}();

BOOL APIENTRY DllMain(HMODULE, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_DETACH)
        CjKillGuest();   // Skyrim is going away; the hidden guest must not survive it
    return TRUE;
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
    SKSE::Init(a_skse);
    auto* messaging = SKSE::GetMessagingInterface();
    if (!messaging) return false;
    messaging->RegisterListener(MessageHandler);
    Log("CjBridge loaded");
    return true;
}
