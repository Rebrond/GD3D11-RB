#pragma once
// SunShadowModels (optymalizacja): the sun shadow pass (D3D11GraphicsEngine::DrawWorldAround with
// a section range, called by RenderShadowmaps; also used for the rain shadow map) draws EVERY
// skeletal model (NPCs and mobs such as chests, doors, beds) within IndoorVobDrawRadius of the
// shadow centre: no view test and no indoor test. Static vobs inside buildings are already left
// out of that pass (!IsIndoorVob), and the point light pass already skips NPCs that are indoors
// when the light is outdoors; skeletal models in the sun pass are not.
//
// Settings: System\GD3D11\UserSettings.ini [SunShadowModels], read once at start:
//   SkipIndoor=2   (default 2) 0 = original: every model in range is drawn into the sun shadow map.
//                  2 = models standing indoors (zCVob::IsIndoorVob: their ground polygon has a
//                  lightmap) that are NOT NPCs (mobs: chests, beds, doors...) are left out,
//                  like indoor static vobs already are. NPCs and the player keep their shadow.
//                  1 = all indoor models incl. NPCs are left out. Tested 2026-11-11: a character
//                  loses its sun shadow right after entering a house, also in the doorway where
//                  the sun still reaches - visibly wrong, kept only for comparison.
//   NearList=1     1 (default) = the pass walks only the models that can be in range instead of every
//                  skeletal model of the world (about 4100 in Archolos, ~0.4 ms per frame
//                  everywhere): models placed in the BSP tree near the shadow centre (list rebuilt
//                  when a model is added / removed / starts moving or the centre moved 15 m) plus
//                  all models not placed in the BSP tree (NPCs, moved models). The same models are
//                  drawn; only their order differs (no effect on a depth-only pass). 0 = original.
//   Stats=0        1 = every 256 passes one line in System\GD3D11\SunShadowModels.log: models in
//                  range, how many are NPCs / indoors, how many were drawn, CPU time of the
//                  loop. Nothing is measured with Stats=0.
// Cost with both 0: two bool tests per pass.
#include <windows.h>
#include <cstdio>
#include <share.h>
#include <string>

namespace SunShadowModels {
struct Settings {
    int skipIndoor = 2; // 0 original, 1 all indoor models, 2 indoor models that are not NPCs
    bool nearList = true;
    bool stats = false;
    std::string logPath;
};

/** Read from UserSettings.ini once; the in-game menu (BaseAntTweakBar, render thread) changes it at runtime */
inline Settings& Mutable() {
    static Settings s = [] {
        Settings r;
        char path[MAX_PATH];
        const DWORD len = GetModuleFileNameA( GetModuleHandleA( nullptr ), path, MAX_PATH );
        if ( !len || len >= MAX_PATH ) return r;
        const std::string exe( path, len );
        const size_t slash = exe.find_last_of( "\\/" );
        if ( slash == std::string::npos ) return r;
        const std::string dir = exe.substr( 0, slash ) + "\\GD3D11\\";
        const std::string ini = dir + "UserSettings.ini";
        const UINT skip = GetPrivateProfileIntA( "SunShadowModels", "SkipIndoor", 2, ini.c_str() );
        r.skipIndoor = skip <= 2 ? static_cast<int>( skip ) : 0;
        r.nearList = GetPrivateProfileIntA( "SunShadowModels", "NearList", 1, ini.c_str() ) != 0;
        r.stats = GetPrivateProfileIntA( "SunShadowModels", "Stats", 0, ini.c_str() ) != 0;
        r.logPath = dir + "SunShadowModels.log";
        return r;
    }();
    return s;
}

inline const Settings& Get() { return Mutable(); }

/** Counters of one pass (only filled with Stats=1) */
struct Pass {
    unsigned listed = 0;     // models the loop looked at (all known ones, or the NearList candidates)
    unsigned inRange = 0;    // passed the original checks (visual, not a ghost, distance)
    unsigned npcs = 0;       // of inRange: NPCs (the rest are mobs / other models)
    unsigned indoor = 0;     // of inRange: IsIndoorVob
    unsigned indoorNpcs = 0; // of indoor: NPCs
    unsigned drawn = 0;      // DrawSkeletalMeshVob calls
    LONGLONG start = 0;      // QueryPerformanceCounter at loop start
};

/** Adds one pass; every 256 passes writes the averages (render thread only). */
inline void Report( const Pass& p ) {
    struct Sum {
        unsigned long long listed = 0, inRange = 0, npcs = 0, indoor = 0, indoorNpcs = 0, drawn = 0;
        LONGLONG ticks = 0;
        unsigned passes = 0;
    };
    static Sum sum;
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter( &now );
    sum.listed += p.listed;
    sum.inRange += p.inRange;
    sum.npcs += p.npcs;
    sum.indoor += p.indoor;
    sum.indoorNpcs += p.indoorNpcs;
    sum.drawn += p.drawn;
    sum.ticks += now.QuadPart - p.start;
    if ( ++sum.passes < 256 ) return;

    QueryPerformanceFrequency( &freq );
    const double n = sum.passes;
    const Settings& s = Get();
    if ( FILE* f = _fsopen( s.logPath.c_str(), "a", _SH_DENYWR ) ) {
        SYSTEMTIME t;
        GetLocalTime( &t );
        fprintf( f, "%02u:%02u:%02u per pass (256 passes): models checked %.0f, in range %.1f (NPCs %.1f, other %.1f), "
                    "indoors %.1f (NPCs %.1f, other %.1f), drawn %.1f, loop %.3f ms, SkipIndoor=%d NearList=%d\n",
            t.wHour, t.wMinute, t.wSecond, sum.listed / n, sum.inRange / n, sum.npcs / n, (sum.inRange - sum.npcs) / n,
            sum.indoor / n, sum.indoorNpcs / n, (sum.indoor - sum.indoorNpcs) / n, sum.drawn / n,
            sum.ticks * 1000.0 / freq.QuadPart / n, s.skipIndoor, s.nearList ? 1 : 0 );
        fclose( f );
    }
    sum = Sum();
}
}
