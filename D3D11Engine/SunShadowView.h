#pragma once
// SunShadowView (poprawka): the sun shadow should not change when the camera only turns.
//
// 1. AllAround. The sun shadow pass (D3D11GraphicsEngine::DrawWorldAround with a section range)
//    draws the static vobs collected for the main pass (RenderedVobs), i.e. only vobs inside the
//    camera frustum. A tree or rock behind / beside the camera casts no shadow onto the visible
//    ground, and turning the camera changes which shadows exist. With AllAround=1 a second walk of
//    the BSP tree adds the outdoor vobs whose SHADOW can reach the view: a node is taken when its
//    box, stretched along the sun direction by ShadowLength, touches the camera frustum (same draw
//    radii as the main pass). They are drawn into the sun shadow map only (the per-visual shadow
//    instance range of OcclusionFix ShadowCasters, MeshVisualInfo::ShadowRangeInstances).
// 2. TexelSnap. The sun shadow map is centred on the camera and re-centred when the camera moved
//    200 units; the new centre is not aligned to the shadow map texel grid, so every re-centre
//    (also turning in third person: the camera orbits the player) moves all shadow edges by a
//    fraction of a texel. With TexelSnap=1 the centre is moved onto the texel grid of the sun's
//    view (texel = ortho width / map size), so a re-centre shifts the map by whole texels and the
//    shadows stay where they are. Only a change of the (quantized) sun direction moves them.
//
// Settings: System\GD3D11\UserSettings.ini [SunShadowView], read once at start:
//   AllAround=1       1 (default) = vobs outside the view whose shadow can fall into it cast the sun shadow.
//                     0 = original (only vobs in the view).
//   ShadowLength=4000 Gothic units (100 = 1 m) along the sun ray that a shadow is assumed to reach
//                     from its object. Longer (low sun, tall objects) shadows of objects outside
//                     the view are cut off. 500..20000.
//   TexelSnap=1       1 (default) = shadow map centre on the texel grid. 0 = original.
//   Stats=0           1 = every 256 frames one line in System\GD3D11\SunShadowView.log: vobs in
//                     the sun shadow pass (visible / added), nodes visited, CPU time of the extra
//                     walk and of building the shadow instance ranges (not the GPU upload).
//                     Nothing is measured with Stats=0.
// Limits: with the debug option FixViewFrustum the collection is frozen and AllAround stops after
// the first frame (the original visible-only shadow is used). The rain shadow map uses the same
// instance ranges (more casters than before, still collected for the sun direction).
// Cost with all 0: a few bool tests per frame.
#include <windows.h>
#include <cstdio>
#include <share.h>
#include <string>
#include <DirectXMath.h>
#include <emmintrin.h>

class zCCamera;

namespace SunShadowView {
struct Settings {
    bool allAround = true;
    float shadowLength = 4000.0f;
    bool texelSnap = true;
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
        r.allAround = GetPrivateProfileIntA( "SunShadowView", "AllAround", 1, ini.c_str() ) != 0;
        UINT lenU = GetPrivateProfileIntA( "SunShadowView", "ShadowLength", 4000, ini.c_str() );
        lenU = lenU < 500 ? 500 : (lenU > 20000 ? 20000 : lenU);
        r.shadowLength = static_cast<float>( lenU );
        r.texelSnap = GetPrivateProfileIntA( "SunShadowView", "TexelSnap", 1, ini.c_str() ) != 0;
        r.stats = GetPrivateProfileIntA( "SunShadowView", "Stats", 0, ini.c_str() ) != 0;
        r.logPath = dir + "SunShadowView.log";
        return r;
    }();
    return s;
}

inline const Settings& Get() { return Mutable(); }

/** The sun direction the shadow map is rendered with (DrawLighting): the atmosphere light
    direction, quantized to 1/500 steps with SmoothShadowCameraUpdate ("to get around flickering").
    The collection uses the same direction, so its stretched boxes follow the rendered rays. */
inline DirectX::XMVECTOR XM_CALLCONV RenderDirection( DirectX::FXMVECTOR lightPos, bool smoothShadowCameraUpdate ) {
    using namespace DirectX;
    XMVECTOR dir = lightPos;
    if ( smoothShadowCameraUpdate ) {
        const XMVECTOR scale = XMVectorReplicate( 500.f );
        dir = XMVectorDivide( _mm_cvtepi32_ps( _mm_cvtps_epi32( XMVectorMultiply( dir, scale ) ) ), scale );
    }
    return dir;
}

/** Constants of one AllAround walk (GothicAPI::CollectSunShadowVobsHelper) */
struct Walk {
    DirectX::XMFLOAT3 camPos;
    DirectX::XMFLOAT3 extrude;   // shadow direction * ShadowLength
    float outdoorDist;           // OutdoorVobDrawRadius
    float smallDist;             // OutdoorSmallVobDrawRadius
    float yMaxWorld;             // top of the world (as in CollectVisibleVobsHelper)
    float margin;                // extra size of every tested box (numerical safety)
    zCCamera* camera;
    unsigned nodes = 0;          // statistics
};

/** Counters of one collection (only filled with Stats=1) */
struct Frame {
    unsigned visibleOutdoor = 0; // outdoor vobs of the main pass (in the shadow range anyway)
    unsigned added = 0;          // vobs added by the extra walk (outside the view)
    unsigned nodes = 0;          // BSP nodes visited by the extra walk
    LONGLONG ticks = 0;          // CPU time of the extra walk + building the shadow ranges
};

/** Adds one collection; every 256 writes the averages (render thread only). */
inline void Report( const Frame& fr ) {
    struct Sum {
        unsigned long long visibleOutdoor = 0, added = 0, nodes = 0;
        LONGLONG ticks = 0;
        unsigned frames = 0;
    };
    static Sum sum;
    sum.visibleOutdoor += fr.visibleOutdoor;
    sum.added += fr.added;
    sum.nodes += fr.nodes;
    sum.ticks += fr.ticks;
    if ( ++sum.frames < 256 ) return;

    LARGE_INTEGER freq;
    QueryPerformanceFrequency( &freq );
    const double n = sum.frames;
    const Settings& s = Get();
    if ( FILE* f = _fsopen( s.logPath.c_str(), "a", _SH_DENYWR ) ) {
        SYSTEMTIME t;
        GetLocalTime( &t );
        fprintf( f, "%02u:%02u:%02u per frame (256 frames): sun shadow vobs visible %.1f + added outside the view %.1f, "
                    "nodes walked %.1f, extra walk + shadow ranges %.3f ms, AllAround=%d ShadowLength=%.0f TexelSnap=%d\n",
            t.wHour, t.wMinute, t.wSecond, sum.visibleOutdoor / n, sum.added / n, sum.nodes / n,
            sum.ticks * 1000.0 / freq.QuadPart / n, s.allAround ? 1 : 0, s.shadowLength, s.texelSnap ? 1 : 0 );
        fclose( f );
    }
    sum = Sum();
}
}
