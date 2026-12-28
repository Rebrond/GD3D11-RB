#pragma once
// How far the camera is inside the colour-overriding fog zones, 0 at the zone edge .. 1 in the inner range.
// The engine already blends the override colour by this position; the renderer used the colour's length
// instead, which is always saturated (0..255 scale), so the fog switched fully on at the zone boundary.
#include <cmath>
#include <windows.h>

#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER) // Spacer has its own address map
#define FOGZONE_HOOK
#endif

namespace FogZoneWeight {
    // zCZoneZFog::GetSkyFadeWeight (0 inside the inner range .. 1 at the edge) -> colour weight, eased like zSinusEase
    inline float FromFade( float fade ) {
        if ( !(fade <= 1.0f) ) fade = 1.0f; // NaN when innerRangePerc == 1 and the camera is on the edge
        if ( fade < 0.0f ) fade = 0.0f;
        return 0.5f - 0.5f * cosf( (1.0f - fade) * 3.14159265f );
    }

#ifdef FOGZONE_HOOK
    constexpr unsigned ProcessZoneList = 0x0063C7A0;  // zCZoneZFog::ProcessZoneList
    constexpr unsigned GetSkyFadeWeight = 0x0063C750; // zCZoneZFog::GetSkyFadeWeight
    constexpr unsigned Offset_OverrideColor = 0x134;  // zBOOL, after fadeOutSky (0x130) in Unarchive

    inline float Weight = 0.0f; // written right after the engine sets the sky controller's override flag

    using ProcessZoneListFn = void( __fastcall* )(void* zone, void* edx, const void* active, const void* left, void* world);
    inline ProcessZoneListFn Original = reinterpret_cast<ProcessZoneListFn>(ProcessZoneList);

    inline void __fastcall Hooked( void* zone, void* edx, const void* active, const void* left, void* world ) {
        Original( zone, edx, active, left, world );
        float best = 0.0f;
        if ( active ) {
            // zCArraySort<zCZone*>: array at +0, count at +8
            void* const* zones = *reinterpret_cast<void* const* const*>(active);
            const int count = *reinterpret_cast<const int*>(static_cast<const BYTE*>(active) + 8);
            for ( int i = 0; zones && i < count; ++i ) {
                void* z = zones[i];
                if ( !z || !*reinterpret_cast<const int*>(static_cast<const BYTE*>(z) + Offset_OverrideColor) ) continue;
                const float fade = reinterpret_cast<float( __fastcall* )(void*)>(GetSkyFadeWeight)(z);
                const float w = FromFade( fade );
                if ( w > best ) best = w;
            }
        }
        Weight = best;
    }

    inline void Reset() { Weight = 0.0f; }
#else
    inline float Weight = 1.0f; // no hook on other builds: keep the old behaviour
    inline void Reset() {}
#endif
}
