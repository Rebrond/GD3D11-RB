#pragma once
// NpcFade: NPCs that the spawn manager inserts at a distance fade in over FadeMs
// (dithered, in the main and shadow passes), and NPCs walking away dissolve over the last FadeBand cm before the
// spawn manager's remove range. Dither = per-pixel discard against a 4x4 Bayer matrix in the pixel shaders
// (Shaders/Dither.h, cbuffer b6: 0 = no dither, so an unbound buffer changes nothing).
// Not faded: the player; inserts close to the player (scripted spawns, summons) and remove + re-add of the same vob
// within RebuildMs (armour/model rebuild, teleport, world re-insert) keep their previous state.
// UserSettings.ini [NpcFade] Enabled=1 FadeMs=700 FadeBand=500; Ctrl+F11 'Performance' bar changes them at once.
#include <Windows.h>
#include <string>
#include <unordered_map>

class zCVob;

namespace NpcFade {
struct Settings {
    bool enabled = true;
    int fadeMs = 700;       // 0..3000
    int fadeBandCm = 500;   // 0..2000
    bool fxFade = true;     // [EdgeFade] Particles: particle effects fade out over FxBand before VisualFXDrawRadius
    int fxBandCm = 1000;    // 0..5000
    bool vobFade = false;   // EXPERIMENTAL, default off (pop-ins remain) [EdgeFade] Vobs: alpha-tested objects dissolve (dither) over VobBand before their draw distance
    int vobBandCm = 1000;   // 100..5000
    std::string ini;
};
inline Settings& Mutable() {
    static Settings s = [] {
        Settings r;
        char path[MAX_PATH];
        const DWORD len = GetModuleFileNameA( GetModuleHandleA( nullptr ), path, MAX_PATH );
        if ( !len || len >= MAX_PATH ) return r;
        const std::string exe( path, len );
        const size_t slash = exe.find_last_of( "\\/" );
        if ( slash == std::string::npos ) return r;
        r.ini = exe.substr( 0, slash ) + "\\GD3D11\\UserSettings.ini";
        r.enabled = GetPrivateProfileIntA( "NpcFade", "Enabled", 1, r.ini.c_str() ) != 0;
        const int ms = GetPrivateProfileIntA( "NpcFade", "FadeMs", 700, r.ini.c_str() );
        r.fadeMs = ms < 0 ? 0 : (ms > 3000 ? 3000 : ms);
        const int band = GetPrivateProfileIntA( "NpcFade", "FadeBand", 500, r.ini.c_str() );
        r.fadeBandCm = band < 0 ? 0 : (band > 2000 ? 2000 : band);
        r.fxFade = GetPrivateProfileIntA( "EdgeFade", "Particles", 1, r.ini.c_str() ) != 0;
        const int fxb = GetPrivateProfileIntA( "EdgeFade", "FxBand", 1000, r.ini.c_str() );
        r.fxBandCm = fxb < 0 ? 0 : (fxb > 5000 ? 5000 : fxb);
        r.vobFade = GetPrivateProfileIntA( "EdgeFade", "Vobs", 0, r.ini.c_str() ) != 0;
        const int vb = GetPrivateProfileIntA( "EdgeFade", "VobBand", 1000, r.ini.c_str() );
        r.vobBandCm = vb < 100 ? 100 : (vb > 5000 ? 5000 : vb);
        return r;
    }();
    return s;
}
inline const Settings& Get() { return Mutable(); }
inline void Save( const char* key, int value, const char* section = "NpcFade" ) {
    if ( !Get().ini.empty() ) WritePrivateProfileStringA( section, key, std::to_string( value ).c_str(), Get().ini.c_str() );
}
// pure: 1 inside, 0 at the cut distance, linear over band before it
inline float EdgeFade( float dist, float cut, float band ) {
    if ( band <= 0 ) return dist < cut ? 1.0f : 0.0f;
    const float f = (cut - dist) / band;
    return f < 0 ? 0 : (f > 1 ? 1 : f);
}

constexpr double kRebuildMs = 1500.0;  // remove + re-add of the same vob within this = rebuild, not a spawn
constexpr float kFarInsertShare = 0.6f;  // inserts farther than this share of the insert range fade in

inline double NowMs() {
    static const double scale = [] { LARGE_INTEGER f; QueryPerformanceFrequency( &f ); return 1000.0 / f.QuadPart; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter( &t );
    return static_cast<double>(t.QuadPart) * scale;
}

// engine: oCSpawnManager static ranges (Gothic II 2.6 fix)
inline float InsertRange() { return reinterpret_cast<float( __cdecl* )()>(0x00777830)(); }
inline float RemoveRange() { return reinterpret_cast<float( __cdecl* )()>(0x00777850)(); }
// engine: zCAICamera::GetCurrent (static), its target vob at +0x98 = reference point of oCSpawnManager::CheckRemoveNpc
inline void* AICameraCurrent() { return reinterpret_cast<void*( __cdecl* )()>(0x0049FD20)(); }
constexpr unsigned kAICameraTarget = 0x98;

// pure: the distance oCSpawnManager::CheckRemoveNpc (0x7792E0) compares with the remove range: 0.9375*max + 0.375*(mid+min)
// of |dx|,|dy|,|dz| (up to 7.7% above the true distance when the height differs, so fade with this or NPCs vanish half-faded)
inline float EngineDistance( float dx, float dy, float dz ) {
    float a = dx < 0 ? -dx : dx, b = dy < 0 ? -dy : dy, c = dz < 0 ? -dz : dz, t;
    if ( a < b ) { t = a; a = b; b = t; }
    if ( a < c ) { t = a; a = c; c = t; }
    return 0.9375f * a + 0.375f * (b + c);
}

struct State {
    std::unordered_map<zCVob*, double> fadeStart;  // fading in since
    std::unordered_map<zCVob*, double> removedAt;  // recently removed (rebuild detection)
};
inline State& St() { static State s; return s; }

// pure: alpha from the time since the fade start and the distance to the remove range
inline float Alpha( double sinceStartMs, bool fadingIn, float distCm, float removeRangeCm, int fadeMs, int bandCm ) {
    float a = 1.0f;
    if ( fadingIn && fadeMs > 0 ) {
        const float t = static_cast<float>(sinceStartMs / fadeMs);
        a = t < 0 ? 0 : (t > 1 ? 1 : t);
    }
    if ( bandCm > 0 && removeRangeCm > 0 ) {
        const float d = (removeRangeCm - distCm) / static_cast<float>(bandCm);
        const float b = d < 0 ? 0 : (d > 1 ? 1 : d);
        if ( b < a ) a = b;
    }
    return a;
}
}
