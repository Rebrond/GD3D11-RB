#pragma once
// SunShadowCache (optymalizacja): the sun shadow map is redrawn from scratch every frame (world
// mesh sections, every outdoor static vob, every model). Most of it never moves. With the cache,
// the static part (world mesh + static outdoor vobs placed in the BSP tree without wind / morph
// animation) is drawn into a second depth texture only when the shadow view changes (centre
// re-snapped after the camera moved RecenterDistance, or a step of the quantized sun direction)
// or the static world changed (static vob removed / moved out of the tree, visual deleted, world
// reset). Every other frame the cached depth is copied into the shadow map and only the moving
// part is drawn on top: models (NPCs, mobs), wind / player-bent vobs, morph meshes and vobs not in
// the tree (dropped items, moved vobs).
//
// Refresh: the frame that sees a new view keeps drawing with the cached (previous) view and
// requests a refresh; the next frame's collection gathers every static vob inside the whole
// shadow map box (no camera test, so all of them cast a shadow) and that frame builds the cache.
// Without a valid cache (start, after night, settings) the frame is drawn as before.
//
// Settings: System\GD3D11\UserSettings.ini [SunShadowCache], read once at start:
//   Enabled=1          1 (default) = cache on. 0 = original (whole map drawn every frame).
//   RecenterDistance=1500  with the cache, the shadow map centre follows the camera after it moved
//                      this far (Gothic units, 100 = 1 m; the map reaches ~82 m from its centre).
//                      Original rule (always used with Enabled=0): ~200 units. 200..6000.
//   WindVobsInCache=0  1 = vobs with wind / player-bending animation (plants, some trees) are
//                      cached too: cheaper, but their shadow stops swaying. 0 = drawn every frame.
//   FadeMs=500         when the quantized sun direction steps (the shadows move; with a low sun
//                      the end of a long shadow jumps up to 1-2 m), the old and the new shadow map
//                      are cross-faded over this many milliseconds instead of switching at once.
//                      During the fade the moving casters are also drawn into the old map and the
//                      lighting samples both maps. 0 = switch at once (original look). 0..3000.
//                      Two more depth textures of the map size (D16: 4096 -> 2 x 32 MB).
//   Stats=0            1 = every 256 frames one line in System\GD3D11\SunShadowCache.log: how many
//                      frames used / built the cache or were drawn fully, vobs in the cache and in
//                      the per-frame part, refresh reasons. Nothing is counted with Stats=0.
// Memory: one more depth texture of the shadow map size (4096 -> 64 MB of video memory).
// Changes without an engine event (a cached vob hidden / shown, made transparent, given wind
// animation) are found by a watch list of the cached vobs, 64 checked per frame (a few
// microseconds): no renderer hook exists for them.
// While it rains the static vobs stay in the per-frame upload (the rain shadow map needs them).
// Off below D3D11 feature level 11 (depth copies). A BUILD that met a still-loading alpha texture
// is repeated (up to 30 times) so the leaves of that texture are not left out of the cache.
#include <windows.h>
#include <cstdio>
#include <share.h>
#include <string>
#include <DirectXMath.h>

namespace SunShadowCache {
struct Settings {
    bool enabled = true;
    float recenterDistance = 1500.0f;
    bool windVobsInCache = false;
    float fadeTime = 0.5f;   // seconds; 0 = no cross-fade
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
        r.enabled = GetPrivateProfileIntA( "SunShadowCache", "Enabled", 1, ini.c_str() ) != 0;
        UINT d = GetPrivateProfileIntA( "SunShadowCache", "RecenterDistance", 1500, ini.c_str() );
        d = d < 200 ? 200 : (d > 6000 ? 6000 : d);
        r.recenterDistance = static_cast<float>( d );
        r.windVobsInCache = GetPrivateProfileIntA( "SunShadowCache", "WindVobsInCache", 0, ini.c_str() ) != 0;
        UINT fade = GetPrivateProfileIntA( "SunShadowCache", "FadeMs", 500, ini.c_str() );
        r.fadeTime = (fade > 3000 ? 3000 : fade) / 1000.0f;
        r.stats = GetPrivateProfileIntA( "SunShadowCache", "Stats", 0, ini.c_str() ) != 0;
        r.logPath = dir + "SunShadowCache.log";
        return r;
    }();
    return s;
}

inline const Settings& Get() { return Mutable(); }

/** One shadow view: snapped centre, rendered (quantized) sun direction, map size and scale */
struct Key {
    DirectX::XMFLOAT3 center = { 0, 0, 0 };
    DirectX::XMFLOAT3 dir = { 0, 0, 0 };
    unsigned size = 0;
    float scale = 0.0f;
    unsigned flags = 0;   // render toggles that change the cached content (DrawWorldMesh)
    bool operator==( const Key& o ) const {
        return center.x == o.center.x && center.y == o.center.y && center.z == o.center.z &&
               dir.x == o.dir.x && dir.y == o.dir.y && dir.z == o.dir.z && size == o.size && scale == o.scale &&
               flags == o.flags;
    }
    /** Same map texture and content toggles (the view may differ) */
    bool SameMap( const Key& o ) const { return size == o.size && scale == o.scale && flags == o.flags; }
    bool operator!=( const Key& o ) const { return !(*this == o); }
};

/** Shared between the collection (GothicAPI) and the shadow pass (D3D11GraphicsEngine); render
    thread only. */
struct State {
    unsigned staticVersion = 1;   // bumped whenever the cached static set may have changed
    // DrawLighting -> next collection: gather the full static set for this view
    bool requested = false;
    Key requestKey;
    // collection -> DrawLighting of the same frame
    bool fullCollected = false;   // ranges A hold the full static set of collectedKey
    Key collectedKey;
    unsigned collectedVersion = 0;
    unsigned collectionId = 0;    // id of the last full collection (VobInfo::SunShadowCacheSet)
    unsigned validCollectionId = 0; // the collection the valid cache was built from
    bool cacheActive = false;     // this frame's collection classified for the cache (A static / B dynamic)
    // the cache texture
    bool valid = false;
    Key validKey;
    unsigned validVersion = 0;
    // statistics
    unsigned framesUse = 0, framesBuild = 0, framesFull = 0, framesOff = 0;
    unsigned refreshView = 0, refreshVersion = 0;
    unsigned long long staticVobs = 0, dynamicVobs = 0; // summed per frame
    unsigned builds = 0;
    unsigned lastFullCount = 0;   // vobs of the last full static set
    unsigned buildRetries = 0;    // BUILDs repeated because a texture was still loading
    unsigned retriedBuilds = 0;   // statistics
    unsigned watchInvalidations = 0; // statistics: changes found by the watch list
    unsigned fades = 0;           // statistics: cross-fades started
    unsigned long long builtStaticVobs = 0;
    unsigned frames = 0;
};

inline State& Cache() {
    static State s;
    return s;
}

/** Render toggles that change the cached content */
inline unsigned RenderFlags( bool drawWorldMesh ) { return drawWorldMesh ? 1u : 0u; }

/** World load / reset: forget the cache and every pending step */
inline void HardReset() {
    State& c = Cache();
    ++c.staticVersion;
    c.valid = false;
    c.requested = false;
    c.fullCollected = false;
    c.buildRetries = 0;
}

/** Per-frame statistics line (render thread, Stats=1 only) */
inline void ReportFrame() {
    State& c = Cache();
    if ( ++c.frames < 256 ) return;
    const double n = c.frames;
    if ( FILE* f = _fsopen( Get().logPath.c_str(), "a", _SH_DENYWR ) ) {
        SYSTEMTIME t;
        GetLocalTime( &t );
        fprintf( f, "%02u:%02u:%02u 256 frames: cache used %u, built %u, full draw %u, off %u; refresh for new view %u, "
                    "for changed world %u; per frame static vobs in ranges %.1f, per-frame (moving) vobs %.1f; "
                    "vobs per built cache %.0f, builds repeated for loading textures %u, changes found by the watch list %u, "
                    "fades %u\n",
            t.wHour, t.wMinute, t.wSecond, c.framesUse, c.framesBuild, c.framesFull, c.framesOff, c.refreshView,
            c.refreshVersion, c.staticVobs / n, c.dynamicVobs / n, c.builds ? double( c.builtStaticVobs ) / c.builds : 0.0,
            c.retriedBuilds, c.watchInvalidations, c.fades );
        fclose( f );
    }
    c.framesUse = c.framesBuild = c.framesFull = c.framesOff = 0;
    c.refreshView = c.refreshVersion = 0;
    c.staticVobs = c.dynamicVobs = 0;
    c.builds = 0;
    c.builtStaticVobs = 0;
    c.retriedBuilds = 0;
    c.watchInvalidations = 0;
    c.fades = 0;
    c.frames = 0;
}
}
