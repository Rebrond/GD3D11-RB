#pragma once
// PerfBudget: per-frame budgets that spread expensive one-off work over several frames
// instead of doing it all in the frame that needs it.
//  - Point-light shadows: at most ShadowCubemaps cube shadow maps rendered per frame (closest to the player first);
//    the rest wait in the queue. A light whose shadow map was never rendered is not drawn until it is (otherwise it
//    would sample another light's shadow map), so a newly visible light can appear a few frames later.
//  - Textures: texture loads requested by object drawing (static objects, mobs, characters) stop for the rest of the
//    frame once TextureMs of loading time was spent (at least one load per frame); the object waits a frame or more
//    instead of the whole batch loading in one frame. Not applied on loading screens.
//  - Load monitor: when the previous frame was much longer than the recent average, this frame's budgets shrink
//    (shadows: 2 maps, textures: half the time), so deferrable work does not pile onto a slow stretch.
// UserSettings.ini [PerfBudget] Shadows=1 ShadowCubemaps=2 Textures=1 TextureMs=4 Monitor=1; Ctrl+F11 'Performance'.
#include <Windows.h>
#include <string>
#include <unordered_map>

namespace PerfBudget {
struct Settings {
    bool shadows = true;
    int shadowCubemaps = 2;  // 2..16 per frame (one slot is kept for the deferred queue)
    bool textures = true;
    int textureMs = 4;       // 1..50 ms of texture loading per frame
    bool monitor = true;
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
        r.shadows = GetPrivateProfileIntA( "PerfBudget", "Shadows", 1, r.ini.c_str() ) != 0;
        const int n = GetPrivateProfileIntA( "PerfBudget", "ShadowCubemaps", 2, r.ini.c_str() );
        r.shadowCubemaps = n < 2 ? 2 : (n > 16 ? 16 : n);
        r.textures = GetPrivateProfileIntA( "PerfBudget", "Textures", 1, r.ini.c_str() ) != 0;
        const int ms = GetPrivateProfileIntA( "PerfBudget", "TextureMs", 4, r.ini.c_str() );
        r.textureMs = ms < 1 ? 1 : (ms > 50 ? 50 : ms);
        r.monitor = GetPrivateProfileIntA( "PerfBudget", "Monitor", 1, r.ini.c_str() ) != 0;
        return r;
    }();
    return s;
}
inline const Settings& Get() { return Mutable(); }
inline void Save( const char* key, int value ) {
    if ( !Get().ini.empty() ) WritePrivateProfileStringA( "PerfBudget", key, std::to_string( value ).c_str(), Get().ini.c_str() );
}

// texture budget state (main thread)
struct TextureFrame { double spentMs = 0; int loads = 0; };
inline TextureFrame& TexFrame() { static TextureFrame f; return f; }
inline unsigned& FrameCounter() { static unsigned n = 0; return n; }
inline double NowMs();
// load monitor: previous frame time against a running average (heavy = clearly longer than usual)
struct Monitor { double lastBegin = 0, avgMs = 0; bool heavy = false; };
inline Monitor& Mon() { static Monitor m; return m; }
inline void TextureFrameReset() {
    TexFrame() = TextureFrame();
    ++FrameCounter();
    Monitor& m = Mon();
    const double now = NowMs();
    if ( m.lastBegin > 0 ) {
        const double dt = now - m.lastBegin;
        if ( dt < 1000.0 ) {
            m.heavy = Get().monitor && m.avgMs > 0 && dt > m.avgMs * 1.5 + 2.0;
            m.avgMs = m.avgMs > 0 ? m.avgMs * 0.95 + dt * 0.05 : dt;
        } else {
            m.heavy = false;  // pause, loading: start over
            m.avgMs = 0;
        }
    }
    m.lastBegin = now;
}
inline int ShadowCubemapsThisFrame() { return Mon().heavy ? 2 : Get().shadowCubemaps; }
inline double TextureMsThisFrame() { return Mon().heavy ? Get().textureMs * 0.5 : Get().textureMs; }
// a texture whose load did not make it ready is not retried under the budget for a while (it would starve the rest)
inline std::unordered_map<const void*, unsigned>& FailedLoads() { static std::unordered_map<const void*, unsigned> m; return m; }
constexpr unsigned kRetryFrames = 30;
inline bool InBackoff( const void* tex ) {
    auto& m = FailedLoads();
    auto it = m.find( tex );
    if ( it == m.end() ) return false;
    if ( FrameCounter() - it->second < kRetryFrames ) return true;
    m.erase( it );
    return false;
}
inline void NoteFailedLoad( const void* tex ) {
    auto& m = FailedLoads();
    if ( m.size() > 4096 ) m.clear();
    m[tex] = FrameCounter();
}
inline bool TextureLoadAllowed() { return TexFrame().loads == 0 || TexFrame().spentMs < TextureMsThisFrame(); }
inline double NowMs() {
    static const double scale = [] { LARGE_INTEGER f; QueryPerformanceFrequency( &f ); return 1000.0 / f.QuadPart; }();
    LARGE_INTEGER t;
    QueryPerformanceCounter( &t );
    return static_cast<double>(t.QuadPart) * scale;
}
}
