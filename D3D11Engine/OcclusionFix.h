#pragma once
// OcclusionFix (optymalizacja): corrections for EnableOcclusionCulling=1 (hardware occlusion
// queries on BSP-node boxes, D3D11OcclusionQuerry.cpp; results arrive one or more frames late).
// They only matter while EnableOcclusionCulling=1; with it off nothing here runs.
//
// Settings: System\GD3D11\UserSettings.ini [OcclusionFix], read once:
//   ShadowCasters=1      vobs hidden by occlusion still cast the sun shadow (they are left out of
//                        the main pass only). The sun shadow then draws exactly the outdoor vobs
//                        (visible + hidden) from their own instance range; the original drew the
//                        outdoor COUNT from the start of the visual's visible range, which could
//                        pick indoor copies of a shared mesh instead. 0 = original: hidden vobs
//                        cast no sun shadow.
//   BoxMargin=100        occlusion test boxes are this much larger on every side (Gothic units,
//                        100 = 1 m), so a node is found visible a little before it really is:
//                        hides the 1-3 frame result delay when walking out from behind a corner.
//                        0 = original. Range 0..1000.
//   HideAfter=2          a node is hidden only after this many results in a row said "0 pixels"
//                        (no flicker of objects at the edge of an occluder). 1 = original. 1..8.
//   RevealSubtree=1      a node that becomes visible again shows everything below it at once;
//                        originally each lower tree level waited for its own query (one frame per
//                        level, objects popped in late). 0 = original.
//   CameraCutDistance=500 if the camera moved more than this in one frame (dialogue cut,
//                        teleport, load), every node counts as visible for that frame, because
//                        the old results belong to the old camera. 0 = original (off).
#include <windows.h>
#include <string>

namespace OcclusionFix {
struct Settings {
    bool shadowCasters = true;
    float boxMargin = 100.0f;
    unsigned hideAfter = 2;
    bool revealSubtree = true;
    float cameraCutDistance = 500.0f;
    // frustum entry also discards queries issued before it (off-screen results): any of the
    // result-timing fixes on; all three at their original value = original behaviour
    bool DiscardOnEntry() const { return revealSubtree || cameraCutDistance > 0.0f || hideAfter > 1; }
};

inline const Settings& Get() {
    static const Settings s = [] {
        Settings r;
        char path[MAX_PATH];
        const DWORD len = GetModuleFileNameA( GetModuleHandleA( nullptr ), path, MAX_PATH );
        if ( !len || len >= MAX_PATH ) return r;
        const std::string exe( path, len );
        const size_t slash = exe.find_last_of( "\\/" );
        if ( slash == std::string::npos ) return r;
        const std::string ini = exe.substr( 0, slash ) + "\\GD3D11\\UserSettings.ini";
        r.shadowCasters = GetPrivateProfileIntA( "OcclusionFix", "ShadowCasters", 1, ini.c_str() ) != 0;
        UINT margin = GetPrivateProfileIntA( "OcclusionFix", "BoxMargin", 100, ini.c_str() );
        r.boxMargin = static_cast<float>( margin > 1000 ? 1000 : margin );
        UINT hide = GetPrivateProfileIntA( "OcclusionFix", "HideAfter", 2, ini.c_str() );
        r.hideAfter = hide < 1 ? 1 : (hide > 8 ? 8 : hide);
        r.revealSubtree = GetPrivateProfileIntA( "OcclusionFix", "RevealSubtree", 1, ini.c_str() ) != 0;
        UINT cut = GetPrivateProfileIntA( "OcclusionFix", "CameraCutDistance", 500, ini.c_str() );
        r.cameraCutDistance = static_cast<float>( cut > 100000 ? 100000 : cut );
        return r;
    }();
    return s;
}
}
