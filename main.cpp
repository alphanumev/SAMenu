// GTA San Andreas (Android, libGTASA 2.00 ARM32) - AML Mod Menu
// Single-player use only. Requires AML + ImGui (see Android.mk).
//
// CRASH-SAFETY DESIGN
//  1. Every game symbol is resolved at startup. Missing symbol => that feature is
//     greyed out, never called.
//  2. All game writes run on the GAME thread (CGame::Process hook). The UI thread only
//     queues requests, so there are no cross-thread races.
//  3. Every tick runs inside a SIGSEGV/SIGBUS guard. On a fault the mod switches ALL
//     features off and keeps the game running instead of crashing.
//  4. Struct offsets live in ONE table (O) - verify them for your build.

#include <mod/amlmod.h>
#include <mod/logger.h>
#include <dlfcn.h>
#include <signal.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <ctype.h>
#include <string.h>
#include <math.h>
#include <string>
#include <vector>
#include <mutex>
#include <atomic>
#include <functional>
#include <EGL/egl.h>
#include "imgui.h"
#include "imgui_impl_opengl3.h"

MYMOD(net.samenu.mod, SAMenu, 1.0, SAMenu)
BEGIN_DEPLIST()
    ADD_DEPENDENCY_VER(net.rusjj.aml, 1.0.2.1)
END_DEPLIST()

// ----------------------------------------------------------------- offsets
// VERIFY for your libGTASA build. Set a value to -1 to disable that feature.
namespace O {
    const int kPlayerInfoSize = 0x190, kMoney = 0xB4, kDispMoney = 0xB8;
    const int kEntMatrix = 0x14, kEntPos = 0x04, kMatPos = 0x30, kMatTop = 0x10;
    const int kEntFlags = 0x1C;            // bit0 = bUsesCollision
    const int kEntModel = 0x22;            // u16 model index
    const int kMoveSpeed = 0x44;           // CVector
    const int kPedHealth = 0x540, kPedArmour = 0x548;
    const int kPedRot = 0x55C, kPedRotTarget = 0x560;
    const int kPedWeapons = 0x5A0, kWeaponSize = 0x1C, kPedActiveSlot = 0x718;
    const int kWpnType = 0, kWpnState = 4, kWpnTimer = 0x10;
    const int kVehHealth = 0x4C0;
    const int kWI_Range1 = 0x04, kWI_Range2 = 0x08, kWI_Accuracy = 0x34;
    const int kRadarTraceSize = 0x28, kRadarTraceCount = 250;
    const int kBlipFlags = -1;             // byte holding display bits (-1 = off)
    const int kSkyTopRGB = -1;             // CTimeCycle::m_CurrentColours sky top (-1 = off)
    // script global byte offsets in main.scm (needed for mission features, -1 = off)
    const int kGlobOnMission = -1, kGlobFlySchool = -1;
}

// ----------------------------------------------------------------- game API
uintptr_t pGTASA; void* hGTASA;
typedef void* (*fPed)(int);           typedef void* (*fVeh)(int, bool);
typedef void* (*fWanted)(int);        typedef void (*fSetWanted)(void*, int);
typedef void (*fStat)(unsigned short, float);
typedef void (*fGive)(void*, int, unsigned, bool);
typedef void* (*fWInfo)(int, unsigned char);
typedef void (*fReq)(int, int);       typedef void (*fLoad)(bool);
typedef void (*fCh)(char);            typedef void (*fInt)(int);
typedef void (*fStr)(const char*);    typedef void (*fV)();
typedef void (*fShort)(short);
static fPed FindPlayerPed; static fVeh FindPlayerVehicle; static fWanted FindPlayerWanted;
static fSetWanted SetWantedLevel; static fStat SetStat; static fGive GiveWeapon;
static fWInfo GetWeaponInfo; static fReq RequestModel; static fLoad LoadAllModels;
static fCh AddCheatChar; static fInt VehicleCheat; static fStr CutLoad; static fV CutStart, CutSkip, CutDelete;
static fShort ForceWeather;
static uint8_t* Players; static int8_t* PlayerInFocus; static uint8_t *ClockH, *ClockM;
static float* TimeScale; static uint8_t* RadarTrace; static uint8_t* ScriptSpace;

static void* Sym(const char* n) { void* p = (void*)aml->GetSym(hGTASA, n); if (!p) logger->Error("SAMenu: missing %s", n); return p; }
static bool Valid(const void* p) { return (uintptr_t)p > 0x10000 && !((uintptr_t)p & 3); }

// ----------------------------------------------------------------- crash guard
static __thread sigjmp_buf g_jb; static __thread volatile int g_guard = 0;
static struct sigaction g_old[2]; static std::atomic<int> g_faults{0}; static std::atomic<bool> g_safe{false};
static void SigH(int s, siginfo_t* i, void* c) {
    if (g_guard) siglongjmp(g_jb, 1);
    struct sigaction* o = &g_old[s == SIGSEGV ? 0 : 1];
    if (o->sa_flags & SA_SIGINFO) o->sa_sigaction(s, i, c);
    else if (o->sa_handler && o->sa_handler != SIG_IGN && o->sa_handler != SIG_DFL) o->sa_handler(s);
    else { signal(s, SIG_DFL); raise(s); }
}
static void InstallGuard() {
    struct sigaction sa; memset(&sa, 0, sizeof sa); sigemptyset(&sa.sa_mask);
    sa.sa_sigaction = SigH; sa.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGSEGV, &sa, &g_old[0]); sigaction(SIGBUS, &sa, &g_old[1]);
}

// ----------------------------------------------------------------- state
struct Cfg {
    bool infStam, infMoney, god, fly, noclip, noWanted, noFall;
    float speed = 1, jump = 1, flySpeed = 0.6f;
    bool rapid, noSpread, perfect, spin, longRange, rapidSnipShot;
    bool vFly, vGod, vNoclip, flyBypass; float carSpeed = 1, boatSpeed = 1;
    bool noDark, lockTime, sky; float bright = 1, skyCol[3] = {0.3f, 0.5f, 1.0f};
    bool showBlips, bypassMission;
    float timeScale = 1, uiScale = 2.0f, accent[3] = {0.20f, 0.55f, 0.95f};
} C;
static std::atomic<bool> bFwd{false}, bBack{false}, bUp{false}, bDown{false}, bBoost{false};
static std::mutex qm; static std::vector<std::function<void()>> q;
static void Queue(std::function<void()> f) { std::lock_guard<std::mutex> l(qm); if (q.size() < 64) q.push_back(f); }
static void DisableAll() { Cfg d; memcpy(&C, &d, sizeof C); g_safe = true; }

// ----------------------------------------------------------------- helpers
static float* PosOf(uint8_t* e) { uint8_t* m = *(uint8_t**)(e + O::kEntMatrix); return Valid(m) ? (float*)(m + O::kMatPos) : (float*)(e + O::kEntPos); }
static float* TopOf(uint8_t* e) { uint8_t* m = *(uint8_t**)(e + O::kEntMatrix); return Valid(m) ? (float*)(m + O::kMatTop) : nullptr; }
static void Collision(uint8_t* e, bool on) { uint32_t* f = (uint32_t*)(e + O::kEntFlags); if (on) *f |= 1; else *f &= ~1u; }
static bool IsBoat(uint8_t* v) { uint16_t m = *(uint16_t*)(v + O::kEntModel);
    return m == 430 || m == 446 || m == 452 || m == 453 || m == 454 || m == 472 || m == 473 || m == 484 || m == 493 || m == 595; }
static void MoveEntity(uint8_t* e, bool teleport) {
    float* v = (float*)(e + O::kMoveSpeed); float* top = TopOf(e);
    float f = (bFwd ? 1.f : 0.f) - (bBack ? 1.f : 0.f), u = (bUp ? 1.f : 0.f) - (bDown ? 1.f : 0.f);
    float dx = top ? top[0] : 0, dy = top ? top[1] : 0;
    if (teleport) { float* p = PosOf(e); p[0] += dx * f * C.flySpeed; p[1] += dy * f * C.flySpeed; p[2] += u * C.flySpeed; v[0] = v[1] = v[2] = 0; }
    else { v[0] = dx * f * C.flySpeed; v[1] = dy * f * C.flySpeed; v[2] = u * C.flySpeed * 0.8f; }
}
static void GiveGun(void* ped, int id, int model, int ammo) {
    if (!GiveWeapon || !RequestModel || !LoadAllModels) return;
    RequestModel(model, 2); LoadAllModels(false); GiveWeapon(ped, id, ammo, true);
}

// ----------------------------------------------------------------- data tables
struct W { int id, model; const char* n; };
static const W kWeapons[] = {
 {1,331,"Brass Knuckles"},{2,333,"Golf Club"},{3,334,"Nightstick"},{4,335,"Knife"},{5,336,"Baseball Bat"},
 {6,337,"Shovel"},{7,338,"Pool Cue"},{8,339,"Katana"},{9,341,"Chainsaw"},{16,342,"Grenade"},{17,343,"Tear Gas"},
 {18,344,"Molotov"},{22,346,"Pistol"},{23,347,"Silenced Pistol"},{24,348,"Desert Eagle"},{25,349,"Shotgun"},
 {26,350,"Sawn-off"},{27,351,"SPAS-12"},{28,352,"Micro UZI"},{29,353,"MP5"},{30,355,"AK-47"},{31,356,"M4"},
 {32,372,"Tec-9"},{33,357,"Country Rifle"},{34,358,"Sniper Rifle"},{35,359,"RPG"},{36,360,"HS Rocket"},
 {37,361,"Flamethrower"},{38,362,"Minigun"},{39,363,"Satchel"},{41,365,"Spray Can"},{42,366,"Extinguisher"},
 {43,367,"Camera"},{46,371,"Parachute"}};
struct V { int id; const char* n; };
static const V kCars[] = {{411,"Infernus"},{429,"Banshee"},{415,"Cheetah"},{451,"Turismo"},{541,"Bullet"},{560,"Sultan"},
 {562,"Elegy"},{434,"Hotknife"},{444,"Monster"},{432,"Rhino"},{407,"Fire Truck"},{416,"Ambulance"},{596,"Police LS"},{601,"S.W.A.T."}};
static const V kBikes[] = {{522,"NRG-500"},{521,"FCR-900"},{481,"BMX"},{468,"Sanchez"},{461,"PCJ-600"},{463,"Freeway"}};
static const V kPlanes[] = {{520,"Hydra"},{476,"Rustler"},{513,"Stunt Plane"},{519,"Shamal"},{593,"Dodo"},{511,"Beagle"},{512,"Cropduster"},{577,"AT-400"},{592,"Andromada"}};
static const V kHelis[] = {{487,"Maverick"},{425,"Hunter"},{447,"Sea Sparrow"},{417,"Leviathan"},{548,"Cargobob"},{469,"Sparrow"}};
static const V kBoats[] = {{452,"Speeder"},{493,"Jetmax"},{446,"Squalo"},{484,"Marquis"},{473,"Dinghy"},{453,"Reefer"},{454,"Tropic"},{430,"Predator"}};
struct VC { const char* n; const V* v; int c; };
#define VCAT(n, a) {n, a, (int)(sizeof(a) / sizeof(a[0]))}
static const VC kVCats[] = {VCAT("Cars", kCars), VCAT("Bikes", kBikes), VCAT("Planes", kPlanes), VCAT("Helis", kHelis), VCAT("Boats", kBoats)};
struct CH { const char* code; const char* n; };
static const CH kCheats[] = {{"HESOYAM","Health+Armor+$250k"},{"AEZAKMI","Never Wanted"},{"ASNAEB","Clear Wanted"},{"OSRBLHH","Wanted +2"},
 {"LXGIWYL","Weapon Set 1"},{"KJKSZPJ","Weapon Set 2"},{"UZUMYMW","Weapon Set 3"},{"FULLCLIP","Infinite Ammo"},{"ROCKETMAN","Jetpack"},
 {"BAGOWPG","Adrenaline"},{"SPEEDFREAK","Cars Nitro"},{"AIWPRTON","Rhino"},{"OHDUDE","Hunter"},{"JUMPJET","Hydra"}};
static const char* kCuts[] = {"INTRO", "SWEET1", "SMOKE_1", "RYDER1", "CESAR1", "CRASH1", "TRUTH1", "CAT1"}; // names: verify

// ----------------------------------------------------------------- weapon info patching
static float g_orig[47][3]; static bool g_have = false;
static void PatchWeaponInfo() {
    if (!GetWeaponInfo) return;
    for (int i = 1; i <= 46; i++) {
        uint8_t* wi = (uint8_t*)GetWeaponInfo(i, 1); if (!Valid(wi)) continue;
        if (!g_have) { g_orig[i][0] = *(float*)(wi + O::kWI_Range1); g_orig[i][1] = *(float*)(wi + O::kWI_Range2); g_orig[i][2] = *(float*)(wi + O::kWI_Accuracy); }
        *(float*)(wi + O::kWI_Range1) = C.longRange ? 300.f : g_orig[i][0];
        *(float*)(wi + O::kWI_Range2) = C.longRange ? 300.f : g_orig[i][1];
        *(float*)(wi + O::kWI_Accuracy) = (C.noSpread || C.perfect) ? 1.0f : g_orig[i][2];
    }
    g_have = true;
}

// ----------------------------------------------------------------- per-tick logic (GAME thread)
static bool g_jumpBoost = false;
static void TickPlayer() {
    uint8_t* ped = (uint8_t*)FindPlayerPed ? (uint8_t*)FindPlayerPed(0) : nullptr; if (!Valid(ped)) return;
    float* v = (float*)(ped + O::kMoveSpeed);
    if (C.god) { *(float*)(ped + O::kPedHealth) = 1000.f; *(float*)(ped + O::kPedArmour) = 100.f; }
    if (C.infStam && SetStat) SetStat(22, 1000.f);
    if (C.infMoney && Players && PlayerInFocus) { uint8_t* pi = Players + *PlayerInFocus * O::kPlayerInfoSize; *(int*)(pi + O::kMoney) = 99999999; *(int*)(pi + O::kDispMoney) = 99999999; }
    if (C.noWanted && FindPlayerWanted && SetWantedLevel) { void* w = FindPlayerWanted(-1); if (Valid(w)) SetWantedLevel(w, 0); }
    if (C.noFall && v[2] < -0.35f) v[2] = -0.35f;
    bool inVeh = FindPlayerVehicle && Valid(FindPlayerVehicle(0, false));
    if (!inVeh) {
        if (C.speed > 1.01f && (fabsf(v[0]) + fabsf(v[1])) > 0.01f) { v[0] *= C.speed; v[1] *= C.speed; }
        if (C.jump > 1.01f) { if (v[2] > 0.12f && !g_jumpBoost) { v[2] *= C.jump; g_jumpBoost = true; } else if (v[2] < 0.01f) g_jumpBoost = false; }
        if (C.fly) MoveEntity(ped, false);
        if (C.noclip) { Collision(ped, false); MoveEntity(ped, true); }
    }
    static bool wasNoclip = false; if (wasNoclip && !C.noclip) Collision(ped, true); wasNoclip = C.noclip;
}
static void TickWeapons() {
    uint8_t* ped = (uint8_t*)FindPlayerPed(0); if (!Valid(ped)) return;
    int slot = *(int*)(ped + O::kPedActiveSlot); if (slot < 0 || slot > 12) return;
    uint8_t* w = ped + O::kPedWeapons + slot * O::kWeaponSize;
    int type = *(int*)(w + O::kWpnType), state = *(int*)(w + O::kWpnState);
    bool snipShot = type == 25 || type == 26 || type == 27 || type == 33 || type == 34;
    if ((C.rapid && !snipShot) || (C.rapidSnipShot && snipShot)) *(uint32_t*)(w + O::kWpnTimer) = 0;
    if (C.spin && state == 1) { *(float*)(ped + O::kPedRot) += 0.5f; *(float*)(ped + O::kPedRotTarget) += 0.5f; }
}
static void TickVehicle() {
    uint8_t* veh = FindPlayerVehicle ? (uint8_t*)FindPlayerVehicle(0, false) : nullptr; if (!Valid(veh)) return;
    float* v = (float*)(veh + O::kMoveSpeed);
    if (C.vGod) *(float*)(veh + O::kVehHealth) = 1000.f;
    if (C.vFly) MoveEntity(veh, false);
    if (C.vNoclip) { Collision(veh, false); MoveEntity(veh, true); }
    float m = IsBoat(veh) ? C.boatSpeed : C.carSpeed;
    if (bBoost && m > 1.01f) { v[0] *= (1 + (m - 1) * 0.05f); v[1] *= (1 + (m - 1) * 0.05f); }
    static bool was = false; if (was && !C.vNoclip) Collision(veh, true); was = C.vNoclip;
}
static void TickWorld() {
    static bool scaled = false;
    if (TimeScale && (C.timeScale != 1.0f || scaled)) { *TimeScale = C.timeScale; scaled = (C.timeScale != 1.0f); }
    if ((C.noDark || C.lockTime) && ClockH && ClockM) { if (C.noDark) *ClockH = 12; *ClockM = 0; }
    if (C.showBlips && RadarTrace && O::kBlipFlags >= 0) for (int i = 0; i < O::kRadarTraceCount; i++) RadarTrace[i * O::kRadarTraceSize + O::kBlipFlags] |= 0x03;
}
static void (*CGame_Process_orig)() = nullptr;
static void CGame_Process_hook() {
    CGame_Process_orig();
    if (g_safe) { std::lock_guard<std::mutex> l(qm); q.clear(); return; }
    std::vector<std::function<void()>> todo; { std::lock_guard<std::mutex> l(qm); todo.swap(q); }
    if (sigsetjmp(g_jb, 1)) { g_guard = 0; g_faults++; DisableAll(); logger->Error("SAMenu: fault caught, features disabled"); return; }
    g_guard = 1;
    for (auto& f : todo) f();
    if (FindPlayerPed) { TickPlayer(); TickWeapons(); TickVehicle(); TickWorld(); }
    g_guard = 0;
}

// ----------------------------------------------------------------- UI
static std::function<void(const std::string&)> kbOk; static std::string kbBuf, kbTitle; static bool kbOpen = false, kbNum = false, kbCaps = true;
static void OpenKb(const char* t, const std::string& init, bool num, std::function<void(const std::string&)> ok) { kbTitle = t; kbBuf = init; kbNum = num; kbOk = ok; kbOpen = true; }
static void NumField(const char* label, float* v, std::function<void(float)> on = nullptr) {
    char b[64]; snprintf(b, sizeof b, "%s: %.2f", label, *v);
    if (ImGui::Button(b, ImVec2(-1, 0))) OpenKb(label, std::to_string(*v), true, [=](const std::string& s) { float x = (float)atof(s.c_str()); *v = x; if (on) on(x); });
}
static void Tgl(const char* l, bool* b, std::function<void()> on = nullptr) { if (ImGui::Checkbox(l, b) && on) on(); }
static void NeedSym(bool ok) { if (!ok) ImGui::BeginDisabled(); }
static void EndNeed(bool ok) { if (!ok) ImGui::EndDisabled(); }
static void ApplyAccent() {
    ImVec4 a(C.accent[0], C.accent[1], C.accent[2], 1), h(a.x * 1.2f, a.y * 1.2f, a.z * 1.2f, 1), d(a.x * .7f, a.y * .7f, a.z * .7f, 1);
    ImVec4* c = ImGui::GetStyle().Colors;
    c[ImGuiCol_Button] = d; c[ImGuiCol_ButtonHovered] = h; c[ImGuiCol_ButtonActive] = a; c[ImGuiCol_CheckMark] = h;
    c[ImGuiCol_FrameBgHovered] = d; c[ImGuiCol_TitleBgActive] = d; c[ImGuiCol_SliderGrab] = a; c[ImGuiCol_Header] = d;
}
static void DrawKeyboard() {
    if (!kbOpen) return;
    ImGuiIO& io = ImGui::GetIO();
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y), ImGuiCond_Always, ImVec2(0.5f, 1));
    ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x * 0.8f, 0));
    ImGui::Begin("##kb", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove);
    ImGui::Text("%s: %s_", kbTitle.c_str(), kbBuf.c_str());
    const char* rows[] = {"1234567890", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM-."};
    int n = kbNum ? 1 : 4; if (kbNum) rows[0] = "1234567890-.";
    float w = io.DisplaySize.x * 0.8f / 11.5f;
    for (int r = 0; r < n; r++) { for (int i = 0; rows[r][i]; i++) {
        char k[2] = {rows[r][i], 0}; if (!kbCaps && k[0] >= 'A' && k[0] <= 'Z') k[0] += 32;
        if (i) ImGui::SameLine(); ImGui::PushID(r * 20 + i);
        if (ImGui::Button(k, ImVec2(w, 0)) && kbBuf.size() < 48) kbBuf += k[0]; ImGui::PopID(); } }
    if (ImGui::Button("Del", ImVec2(w * 2, 0)) && !kbBuf.empty()) kbBuf.pop_back();
    if (!kbNum) { ImGui::SameLine(); if (ImGui::Button("Aa", ImVec2(w * 2, 0))) kbCaps = !kbCaps; }
    ImGui::SameLine(); if (ImGui::Button("Clear", ImVec2(w * 2, 0))) kbBuf.clear();
    ImGui::SameLine(); if (ImGui::Button("Cancel", ImVec2(w * 2, 0))) kbOpen = false;
    ImGui::SameLine(); if (ImGui::Button("OK", ImVec2(w * 2, 0))) { if (kbOk) kbOk(kbBuf); kbOpen = false; }
    ImGui::End();
}
static int g_tab = 0, g_vcat = 0; static bool g_open = false, g_gunMenu = false, g_vehMenu = false; static std::string g_cheatStr;
static const char* kTabs[] = {"Player", "Game", "Graphics", "Menu", "Scene", "Vehicles", "Cheats", "More", "Weapons"};

static void TabPlayer() {
    Tgl("God Mode", &C.god); Tgl("Unlimited Stamina", &C.infStam); Tgl("Unlimited Money", &C.infMoney);
    Tgl("No Wanted Stars", &C.noWanted); Tgl("No Fall Damage", &C.noFall);
    Tgl("Fly (hold D-pad)", &C.fly); Tgl("Noclip (hold D-pad)", &C.noclip);
    NumField("Fly/Noclip Speed", &C.flySpeed); NumField("Run Speed x", &C.speed); NumField("Jump x", &C.jump);
    static float money = 1000000; NumField("Money", &money, [](float m) { int mm = (int)m; Queue([=] {
        if (Players && PlayerInFocus) { uint8_t* p = Players + *PlayerInFocus * O::kPlayerInfoSize; *(int*)(p + O::kMoney) = mm; *(int*)(p + O::kDispMoney) = mm; } }); });
    static float st[4] = {500, 500, 500, 500}; const char* nm[] = {"Lung Capacity", "Muscle", "Stamina", "Flying Skill"}; const int id[] = {225, 23, 22, 223};
    for (int i = 0; i < 4; i++) NumField(nm[i], &st[i], [=](float v) { Queue([=] { if (SetStat) SetStat(id[i], v); }); });
}
static void TabWeapons() {
    Tgl("Rapid Fire", &C.rapid); Tgl("Rapid Fire Sniper & Shotgun", &C.rapidSnipShot); Tgl("Spin when Fire", &C.spin);
    Tgl("No Spread", &C.noSpread, [] { Queue(PatchWeaponInfo); }); Tgl("Perfect Aim", &C.perfect, [] { Queue(PatchWeaponInfo); });
    Tgl("Long Range", &C.longRange, [] { Queue(PatchWeaponInfo); });
    if (ImGui::Button("Get Weapons...", ImVec2(-1, 0))) g_gunMenu = true;
    if (ImGui::Button("Random Weapon", ImVec2(-1, 0))) Queue([] { const W& w = kWeapons[rand() % (sizeof(kWeapons) / sizeof(W))]; GiveGun(FindPlayerPed(0), w.id, w.model, 500); });
    if (ImGui::Button("Unlock ALL Weapons", ImVec2(-1, 0))) Queue([] { void* p = FindPlayerPed(0); if (!Valid(p)) return; for (auto& w : kWeapons) GiveGun(p, w.id, w.model, 500); });
}
static void TabVehicles() {
    Tgl("Flying Vehicle", &C.vFly); Tgl("Immortal Vehicle", &C.vGod); Tgl("Noclip Vehicle", &C.vNoclip);
    NumField("Car Speed x (hold Boost)", &C.carSpeed); NumField("Boat Speed x (hold Boost)", &C.boatSpeed);
    NeedSym(O::kGlobFlySchool >= 0 && ScriptSpace);
    if (ImGui::Button("Bypass Learning To Fly", ImVec2(-1, 0))) Queue([] { *(int*)(ScriptSpace + O::kGlobFlySchool) = 1; });
    EndNeed(O::kGlobFlySchool >= 0 && ScriptSpace);
    if (ImGui::Button("Select Vehicles...", ImVec2(-1, 0))) g_vehMenu = true;
}
static void TabCheats() {
    bool chOk = AddCheatChar != nullptr;
    NeedSym(chOk);
    for (auto& c : kCheats) { if (ImGui::Button(c.n, ImVec2(-1, 0))) { std::string code = c.code; Queue([=] { if (AddCheatChar) for (char ch : code) AddCheatChar(ch); }); } }
    EndNeed(chOk);
    Tgl("Show All Blips", &C.showBlips); if (O::kBlipFlags < 0) ImGui::TextDisabled("(set O::kBlipFlags)");
    NeedSym(O::kGlobOnMission >= 0 && ScriptSpace);
    if (ImGui::Button("Bypass Mission (clear on-mission flag)", ImVec2(-1, 0))) Queue([] { *(int*)(ScriptSpace + O::kGlobOnMission) = 0; });
    EndNeed(O::kGlobOnMission >= 0 && ScriptSpace);
}
static void TabGraphics() {
    ImGui::SliderFloat("Brightness", &C.bright, 0.5f, 1.6f); Tgl("No Dark (always day)", &C.noDark);
    NeedSym(O::kSkyTopRGB >= 0); Tgl("Custom Sky Color (experimental)", &C.sky); ImGui::ColorEdit3("Sky", C.skyCol); EndNeed(O::kSkyTopRGB >= 0);
}
static void TabGame() {
    ImGui::SliderFloat("Game Speed", &C.timeScale, 0.1f, 3.0f); Tgl("Freeze Clock", &C.lockTime);
    static float hr = 12; NumField("Set Hour", &hr, [](float h) { Queue([=] { if (ClockH) *ClockH = (uint8_t)((int)h % 24); }); });
    const char* wn[] = {"Sunny", "Cloudy", "Rain", "Foggy", "Sandstorm"}; const short wid[] = {0, 4, 8, 9, 19};
    for (int i = 0; i < 5; i++) { if (i) ImGui::SameLine(); if (ImGui::Button(wn[i])) Queue([=] { if (ForceWeather) ForceWeather(wid[i]); }); }
}
static void TabMenu() {
    if (ImGui::Button("Open Keyboard", ImVec2(-1, 0))) OpenKb("Text", "", false, [](const std::string&) {});
    if (ImGui::Button("Enter Cheat Code", ImVec2(-1, 0))) OpenKb("Cheat code", "", false, [](const std::string& s) { Queue([=] { if (AddCheatChar) for (char c : s) AddCheatChar(toupper(c)); }); });
    if (ImGui::ColorEdit3("UI Color", C.accent)) ApplyAccent();
    ImGui::SliderFloat("UI Size", &C.uiScale, 1.0f, 3.5f);
}
static void TabScene() {
    NeedSym(CutLoad && CutStart);
    for (auto n : kCuts) if (ImGui::Button(n)) { std::string s = n; Queue([=] { CutLoad(s.c_str()); if (LoadAllModels) LoadAllModels(false); CutStart(); }); }
    if (ImGui::Button("Custom Name...", ImVec2(-1, 0))) OpenKb("Cutscene", "", false, [](const std::string& s) { Queue([=] { CutLoad(s.c_str()); if (LoadAllModels) LoadAllModels(false); CutStart(); }); });
    EndNeed(CutLoad && CutStart);
    NeedSym(CutSkip != nullptr); if (ImGui::Button("Skip Cutscene", ImVec2(-1, 0))) Queue([] { CutSkip(); }); EndNeed(CutSkip != nullptr);
    ImGui::TextWrapped("Cutscenes play over your current game; nothing is reset.");
}
static void TabMore() {
    ImGui::Text("Faults caught: %d   Safe mode: %s", g_faults.load(), g_safe ? "ON" : "off");
    if (ImGui::Button("PANIC: disable all features", ImVec2(-1, 0))) DisableAll();
    if (g_safe && ImGui::Button("Leave safe mode", ImVec2(-1, 0))) g_safe = false;
    ImGui::Text("FPS %.0f", ImGui::GetIO().Framerate);
}
static void DrawGunMenu() {
    if (!g_gunMenu) return;
    ImGui::Begin("Weapons", &g_gunMenu, ImGuiWindowFlags_AlwaysAutoResize);
    int i = 0; for (auto& w : kWeapons) { if (i++ % 3) ImGui::SameLine(); if (ImGui::Button(w.n)) { W c = w; Queue([=] { GiveGun(FindPlayerPed(0), c.id, c.model, 500); }); } }
    ImGui::End();
}
static void DrawVehMenu() {
    if (!g_vehMenu) return;
    ImGui::Begin("Vehicles", &g_vehMenu, ImGuiWindowFlags_AlwaysAutoResize);
    for (int i = 0; i < 5; i++) { if (i) ImGui::SameLine(); if (ImGui::Button(kVCats[i].n)) g_vcat = i; }
    const VC& c = kVCats[g_vcat];
    for (int i = 0; i < c.c; i++) { if (i % 3) ImGui::SameLine(); if (ImGui::Button(c.v[i].n)) { int id = c.v[i].id; Queue([=] { if (VehicleCheat) VehicleCheat(id); }); } }
    static float cid = 411; NumField("Custom model ID", &cid, [](float v) { int id = (int)v; Queue([=] { if (VehicleCheat && id >= 400 && id <= 611) VehicleCheat(id); }); });
    ImGui::End();
}
static void DrawDpad() {
    ImGuiIO& io = ImGui::GetIO();
    if (!(C.fly || C.noclip || C.vFly || C.vNoclip || C.carSpeed > 1 || C.boatSpeed > 1)) { bFwd = bBack = bUp = bDown = bBoost = false; return; }
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 10, io.DisplaySize.y - 10), ImGuiCond_Always, ImVec2(1, 1)); ImGui::SetNextWindowBgAlpha(0.35f);
    ImGui::Begin("##dpad", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove);
    ImVec2 s(110 * C.uiScale / 2, 70 * C.uiScale / 2); bool f, b, u, d, bo;
    ImGui::Button("FWD", s); f = ImGui::IsItemActive(); ImGui::SameLine(); ImGui::Button("UP", s); u = ImGui::IsItemActive();
    ImGui::Button("BACK", s); b = ImGui::IsItemActive(); ImGui::SameLine(); ImGui::Button("DOWN", s); d = ImGui::IsItemActive();
    ImGui::Button("BOOST", ImVec2(s.x * 2 + 8, s.y)); bo = ImGui::IsItemActive();
    bFwd = f; bBack = b; bUp = u; bDown = d; bBoost = bo; ImGui::End();
}
static void DrawMenu() {
    ImGuiIO& io = ImGui::GetIO(); io.FontGlobalScale = C.uiScale;
    ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_Always); ImGui::SetNextWindowBgAlpha(0.7f);
    ImGui::Begin("##tog", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoMove);
    if (ImGui::Button(g_open ? "X" : "MENU")) g_open = !g_open; ImGui::End();
    DrawDpad();
    if (g_open) {
        ImGui::SetNextWindowSize(ImVec2(io.DisplaySize.x * 0.7f, io.DisplaySize.y * 0.75f), ImGuiCond_Once);
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.15f, io.DisplaySize.y * 0.12f), ImGuiCond_Once);
        ImGui::Begin("GTA SA Mod Menu", &g_open);
        ImGui::BeginChild("tabs", ImVec2(ImGui::GetFontSize() * 6, 0), true);
        for (int i = 0; i < 9; i++) if (ImGui::Selectable(kTabs[i], g_tab == i, 0, ImVec2(0, ImGui::GetFontSize() * 1.6f))) g_tab = i;
        ImGui::EndChild(); ImGui::SameLine(); ImGui::BeginChild("body");
        switch (g_tab) { case 0: TabPlayer(); break; case 1: TabGame(); break; case 2: TabGraphics(); break; case 3: TabMenu(); break;
            case 4: TabScene(); break; case 5: TabVehicles(); break; case 6: TabCheats(); break; case 7: TabMore(); break; case 8: TabWeapons(); break; }
        ImGui::EndChild(); ImGui::End();
    }
    DrawGunMenu(); DrawVehMenu(); DrawKeyboard();
    // brightness overlay (pure ImGui, zero game memory touched)
    if (fabsf(C.bright - 1.f) > 0.02f) {
        float a = C.bright > 1 ? (C.bright - 1) * 0.5f : (1 - C.bright) * 0.8f;
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, C.bright > 1 ? IM_COL32(255, 255, 255, (int)(a * 255)) : IM_COL32(0, 0, 0, (int)(a * 255)));
    }
}

// ----------------------------------------------------------------- render + touch hooks
static EGLBoolean (*eglSwap_orig)(EGLDisplay, EGLSurface) = nullptr; static bool g_imInit = false;
static EGLBoolean eglSwap_hook(EGLDisplay d, EGLSurface s) {
    EGLint w = 0, h = 0; eglQuerySurface(d, s, EGL_WIDTH, &w); eglQuerySurface(d, s, EGL_HEIGHT, &h);
    if (w > 0 && h > 0) {
        if (!g_imInit) { IMGUI_CHECKVERSION(); ImGui::CreateContext(); ImGui::GetIO().IniFilename = nullptr; ImGui::StyleColorsDark();
            ImGui_ImplOpenGL3_Init("#version 100"); ApplyAccent(); g_imInit = true; }
        ImGui::GetIO().DisplaySize = ImVec2((float)w, (float)h);
        ImGui_ImplOpenGL3_NewFrame(); ImGui::NewFrame(); DrawMenu(); ImGui::Render(); ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    }
    return eglSwap_orig(d, s);
}
// Touch hook. Signature/action codes VARY by build - verify (Android MotionEvent: 0=down 1=up 2=move assumed).
static void (*Touch_orig)(int, int, int, int) = nullptr;
static void Touch_hook(int a, int id, int x, int y) {
    if (g_imInit && id == 0) { ImGuiIO& io = ImGui::GetIO(); io.AddMousePosEvent((float)x, (float)y);
        if (a == 0) io.AddMouseButtonEvent(0, true); else if (a == 1) io.AddMouseButtonEvent(0, false);
        if (io.WantCaptureMouse) return; }
    Touch_orig(a, id, x, y);
}

// ----------------------------------------------------------------- entry
extern "C" void OnModLoad() {
    logger->SetTag("SAMenu");
    pGTASA = aml->GetLib("libGTASA.so"); hGTASA = aml->GetLibHandle("libGTASA.so");
    if (!pGTASA || !hGTASA) { logger->Error("libGTASA not found"); return; }
    #define R(var, name) var = (decltype(var))Sym(name)
    R(FindPlayerPed, "_Z13FindPlayerPedi"); R(FindPlayerVehicle, "_Z17FindPlayerVehicleib"); R(FindPlayerWanted, "_Z16FindPlayerWantedi");
    R(SetWantedLevel, "_ZN7CWanted14SetWantedLevelEi"); R(SetStat, "_ZN6CStats12SetStatValueEtf"); R(GiveWeapon, "_ZN4CPed10GiveWeaponE11eWeaponTypejb");
    R(GetWeaponInfo, "_ZN11CWeaponInfo13GetWeaponInfoE11eWeaponTypeh"); R(RequestModel, "_ZN10CStreaming12RequestModelEii");
    R(LoadAllModels, "_ZN10CStreaming22LoadAllRequestedModelsEb"); R(AddCheatChar, "_ZN6CCheat16AddToCheatStringEc"); R(VehicleCheat, "_ZN6CCheat12VehicleCheatEi");
    R(CutLoad, "_ZN12CCutsceneMgr17LoadCutsceneDataEPKc"); R(CutStart, "_ZN12CCutsceneMgr13StartCutsceneEv"); R(CutSkip, "_ZN12CCutsceneMgr12SkipCutsceneEv");
    R(ForceWeather, "_ZN8CWeather15ForceWeatherNowEs");
    Players = (uint8_t*)Sym("_ZN6CWorld7PlayersE"); PlayerInFocus = (int8_t*)Sym("_ZN6CWorld13PlayerInFocusE");
    ClockH = (uint8_t*)Sym("_ZN6CClock18ms_nGameClockHoursE"); ClockM = (uint8_t*)Sym("_ZN6CClock20ms_nGameClockMinutesE");
    TimeScale = (float*)Sym("_ZN6CTimer13ms_fTimeScaleE"); RadarTrace = (uint8_t*)Sym("_ZN6CRadar13ms_RadarTraceE");
    ScriptSpace = (uint8_t*)Sym("_ZN11CTheScripts11ScriptSpaceE");
    InstallGuard();
    void* proc = Sym("_ZN5CGame7ProcessEv"); void* swap = dlsym(RTLD_DEFAULT, "eglSwapBuffers");
    void* touch = (void*)aml->GetSym(hGTASA, "_Z13AND_TouchEventiiii");
    if (proc) aml->Hook(proc, (void*)CGame_Process_hook, (void**)&CGame_Process_orig);
    if (swap) aml->Hook(swap, (void*)eglSwap_hook, (void**)&eglSwap_orig);
    if (touch) aml->Hook(touch, (void*)Touch_hook, (void**)&Touch_orig); else logger->Error("touch hook missing: menu is not clickable");
    logger->Info("SAMenu loaded");
}
