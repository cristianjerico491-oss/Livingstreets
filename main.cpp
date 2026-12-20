#include <mod/amlmod.h>
#include <mod/logger.h>
#include <mod/config.h>
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>

MYMODCFG(net.user.livingstreets, Living Streets AI, 1.0, Kamu)

#define OFF_ENTITY_MATRIX       0x14
#define OFF_ENTITY_RWOBJ        0x18
#define OFF_PED_INTELLIGENCE    0x4B4
#define OFF_PED_HEALTH          0x544
#define OFF_PED_TYPE            0x598
#define OFF_PED_IN_VEHICLE      0x58C

ConfigEntry* cfgCheckIntervalSec    = nullptr;
ConfigEntry* cfgStreetFightChance   = nullptr;
ConfigEntry* cfgCrowdWatchRadius    = nullptr;
ConfigEntry* cfgEnableCrowdWatch    = nullptr;
ConfigEntry* cfgEnableRainSprint    = nullptr;

struct CVector {
    float x, y, z;
};

// Struktur CPool internal GTA SA Android (32-bit)
struct CPool {
    uint8_t* m_pObjects;
    uint8_t* m_byteMap;
    int32_t  m_nSize;
    int32_t  m_nFirstFree;
    bool     m_bOwnsAllocations;
    bool     m_bDealWithNoMemory;
};

uintptr_t pGTASA = 0;
void* hGTASA = nullptr;

CPool** ms_pPedPool = nullptr;
void* (*FindPlayerPed)(int playerId) = nullptr;
void* (*CTask_OperatorNew)(size_t size) = nullptr;
void (*CTaskComplexKillPedOnFoot_Ctor)(void* task, void* targetPed, int timeMs, uint32_t unk1, uint32_t unk2, uint32_t unk3, int unk4) = nullptr;
void (*AddTaskPrimaryMaybeInGroup)(void* pedIntel, void* task, bool bForce) = nullptr;
void (*AddInterestingEntity)(void* pedIntel, void* entity) = nullptr;
void (*SetPedMoveState)(void* ped, int moveState) = nullptr;
float* CWeather_Rain = nullptr;

uint32_t g_LastThinkTimeMs = 0;
void* g_ActiveFighterA = nullptr;
void* g_ActiveFighterB = nullptr;

uint32_t GetTimeMs() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((ts.tv_sec * 1000ULL) + (ts.tv_nsec / 1000000ULL));
}

inline bool IsPedValidAndAlive(void* ped) {
    if (!ped) return false;
    uintptr_t rwObj = *(uintptr_t*)((uintptr_t)ped + OFF_ENTITY_RWOBJ);
    if (!rwObj) return false;
    float hp = *(float*)((uintptr_t)ped + OFF_PED_HEALTH);
    return (hp > 1.0f);
}

inline bool IsPedInVehicle(void* ped) {
    void* veh = *(void**)((uintptr_t)ped + OFF_PED_IN_VEHICLE);
    return (veh != nullptr);
}

inline CVector GetEntityPos(void* entity) {
    uintptr_t matrix = *(uintptr_t*)((uintptr_t)entity + OFF_ENTITY_MATRIX);
    if (matrix) return *(CVector*)(matrix + 0x30);
    return *(CVector*)((uintptr_t)entity + 0x04);
}

float Dist3D(const CVector& a, const CVector& b) {
    float dx = a.x - b.x;
    float dy = a.y - b.y;
    float dz = a.z - b.z;
    return sqrtf(dx * dx + dy * dy + dz * dz);
}

void AssignStreetFight(void* ped1, void* ped2) {
    if (!CTask_OperatorNew || !CTaskComplexKillPedOnFoot_Ctor || !AddTaskPrimaryMaybeInGroup) return;

    void* intel1 = *(void**)((uintptr_t)ped1 + OFF_PED_INTELLIGENCE);
    void* intel2 = *(void**)((uintptr_t)ped2 + OFF_PED_INTELLIGENCE);
    if (!intel1 || !intel2) return;

    void* task1 = CTask_OperatorNew(0x40);
    void* task2 = CTask_OperatorNew(0x40);
    if (!task1 || !task2) return;

    // Suruh ped1 dan ped2 saling bertarung tangan kosong selama 25 detik
    CTaskComplexKillPedOnFoot_Ctor(task1, ped2, 25000, 0, 0, 0, 1);
    CTaskComplexKillPedOnFoot_Ctor(task2, ped1, 25000, 0, 0, 0, 1);

    AddTaskPrimaryMaybeInGroup(intel1, task1, true);
    AddTaskPrimaryMaybeInGroup(intel2, task2, true);

    g_ActiveFighterA = ped1;
    g_ActiveFighterB = ped2;
}

void UpdateLivingStreetsAI() {
    if (!ms_pPedPool || !(*ms_pPedPool)) return;

    CPool* pool = *ms_pPedPool;
    void* player = FindPlayerPed ? FindPlayerPed(-1) : nullptr;
    if (!player) return;

    CVector playerPos = GetEntityPos(player);
    uint32_t now = GetTimeMs();
    uint32_t intervalMs = (uint32_t)((cfgCheckIntervalSec ? cfgCheckIntervalSec->GetFloat() : 4.0f) * 1000.0f);

    if (intervalMs > (now - g_LastThinkTimeMs)) return;
    g_LastThinkTimeMs = now;

    // Kumpulkan ped pejalan kaki yang valid di sekitar pemain (radius 45 meter)
    void* nearbyPeds[32];
    int pedCount = 0;

    // Ukuran slot CPed pada GTA SA Android 32-bit adalah 0x7A4 (1956 byte)
    const size_t PED_SLOT_SIZE = 0x7A4;

    for (int i = 0; pool->m_nSize > i && 32 > pedCount; i++) {
        // Slot aktif jika bit teratas m_byteMap[i] == 0
        if ((pool->m_byteMap[i] & 0x80) != 0) continue;

        void* ped = (void*)(pool->m_pObjects + (i * PED_SLOT_SIZE));
        if (ped == player) continue;
        if (!IsPedValidAndAlive(ped) || IsPedInVehicle(ped)) continue;

        // Jangan ganggu ped polisi/paramedis (pedType 6 = cop, 16 = medic)
        int pedType = *(int*)((uintptr_t)ped + OFF_PED_TYPE);
        if (pedType == 6 || pedType == 16) continue;

        CVector pPos = GetEntityPos(ped);
        if (45.0f >= Dist3D(playerPos, pPos)) {
            nearbyPeds[pedCount++] = ped;
        }
    }

    if (2 > pedCount) return;

    // 1. Detail Cuaca Hujan: Warga mempercepat langkah lari kecil saat hujan turun
    if (cfgEnableRainSprint && cfgEnableRainSprint->GetBool() && CWeather_Rain && SetPedMoveState) {
        if (*CWeather_Rain > 0.25f) {
            for (int i = 0; pedCount > i; i++) {
                if (nearbyPeds[i] != g_ActiveFighterA && nearbyPeds[i] != g_ActiveFighterB) {
                    SetPedMoveState(nearbyPeds[i], 6); // 6 = PEDMOVE_RUN
                }
            }
        }
    }

    // 2. Detail Warga Berkerumun Menonton: Jika ada perkelahian aktif, ped sekitar menoleh ke petarung
    if (IsPedValidAndAlive(g_ActiveFighterA) && IsPedValidAndAlive(g_ActiveFighterB)) {
        if (cfgEnableCrowdWatch && cfgEnableCrowdWatch->GetBool() && AddInterestingEntity) {
            CVector fightPos = GetEntityPos(g_ActiveFighterA);
            float watchRadius = cfgCrowdWatchRadius ? cfgCrowdWatchRadius->GetFloat() : 14.0f;

            for (int i = 0; pedCount > i; i++) {
                void* bystander = nearbyPeds[i];
                if (bystander == g_ActiveFighterA || bystander == g_ActiveFighterB) continue;

                if (watchRadius >= Dist3D(fightPos, GetEntityPos(bystander))) {
                    void* intel = *(void**)((uintptr_t)bystander + OFF_PED_INTELLIGENCE);
                    if (intel) AddInterestingEntity(intel, g_ActiveFighterA);
                }
            }
        }
        return; // Tunggu pertarungan saat ini selesai sebelum memicu pertarungan baru
    } else {
        g_ActiveFighterA = nullptr;
        g_ActiveFighterB = nullptr;
    }

    // 3. Detail Perkelahian Spontan Antar-Ped: Cari 2 warga yang berpapasan dekat (< 3.5 meter)
    int fightChance = cfgStreetFightChance ? cfgStreetFightChance->GetInt() : 35;
    if (fightChance > (rand() % 100)) {
        for (int a = 0; pedCount > a; a++) {
            CVector posA = GetEntityPos(nearbyPeds[a]);
            for (int b = a + 1; pedCount > b; b++) {
                CVector posB = GetEntityPos(nearbyPeds[b]);
                float d = Dist3D(posA, posB);
                if (d >= 0.6f && 3.5f >= d) {
                    AssignStreetFight(nearbyPeds[a], nearbyPeds[b]);
                    return;
                }
            }
        }
    }
}

DECL_HOOKv(GameProcess) {
    GameProcess();
    UpdateLivingStreetsAI();
}

extern "C" void OnModLoad() {
    srand(time(nullptr));
    logger->SetTag("LivingStreets");

    cfgCheckIntervalSec  = cfg->Bind("CheckIntervalSeconds", 4.0f, "General");
    cfgStreetFightChance = cfg->Bind("StreetFightChancePercent", 35, "StreetFights");
    cfgEnableCrowdWatch  = cfg->Bind("EnableBystanderCrowdWatch", true, "Bystanders");
    cfgCrowdWatchRadius  = cfg->Bind("CrowdWatchRadiusMeters", 14.0f, "Bystanders");
    cfgEnableRainSprint  = cfg->Bind("EnableRainJogging", true, "WeatherReaction");
    cfg->Save();

    pGTASA = aml->GetLib("libGTASA.so");
    hGTASA = aml->GetLibHandle("libGTASA.so");
    if (!pGTASA || !hGTASA) return;

    SET_TO(ms_pPedPool,                    aml->GetSym(hGTASA, "_ZN6CPools11ms_pPedPoolE"));
    SET_TO(FindPlayerPed,                  aml->GetSym(hGTASA, "_Z13FindPlayerPedi"));
    SET_TO(CTask_OperatorNew,              aml->GetSym(hGTASA, "_ZN5CTasknwEj"));
    SET_TO(CTaskComplexKillPedOnFoot_Ctor, aml->GetSym(hGTASA, "_ZN25CTaskComplexKillPedOnFootC1EP4CPedijjji"));
    SET_TO(AddTaskPrimaryMaybeInGroup,     aml->GetSym(hGTASA, "_ZN16CPedIntelligence26AddTaskPrimaryMaybeInGroupEP5CTaskb"));
    SET_TO(AddInterestingEntity,           aml->GetSym(hGTASA, "_ZN16CPedIntelligence20AddInterestingEntityEP7CEntity"));
    SET_TO(SetPedMoveState,                aml->GetSym(hGTASA, "_ZN4CPed12SetMoveStateE10eMoveState"));
    SET_TO(CWeather_Rain,                  aml->GetSym(hGTASA, "_ZN8CWeather4RainE"));

    uintptr_t symGameProcess = aml->GetSym(hGTASA, "_ZN5CGame7ProcessEv");
    if (symGameProcess) HOOK(GameProcess, symGameProcess);
}
