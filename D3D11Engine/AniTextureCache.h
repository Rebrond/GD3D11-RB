#pragma once
// AniTextureCache (optymalizacja): the renderer asks zCMaterial::GetAniTexture for the current
// texture of a material many times per frame. For a texture with variant/animation chains
// (name ..._V<n>_C<m> / _A<n>) the engine function zCTexture::GetAniTexture (G2 2.6 fix
// 0x005F35C0) walks a linked list one zCTexture object per step: channel index = number of
// steps. Mods with hundreds of head/body variants pay hundreds of steps per call.
//
// With Enabled=1 the renderer does the same walk itself and remembers the result per
// (base texture, 3 channel step counts). The remembered results are dropped whenever the engine
// may change a chain or free a texture: zCTexture::Load, AddAniTex, CreateTextureTile and
// ~zCTexture are hooked for that (only with Enabled=1). zCTexAniCtrl::AdvanceAni is still called
// by the engine code exactly as before. Same texture returned, no visual change.
//
// Settings: System\GD3D11\UserSettings.ini [AniTextureCache], read once at start:
//   Enabled=1   0 = original: the engine function is called, no extra hooks are installed.
//   Verify=0    1 = every remembered or walked result is also compared with the engine function;
//               differences are counted and the engine result is used (test mode, slow).
//   Stats=0     1 = a line in System\GD3D11\AniTextureCache.log every 65536 chain lookups
//               (calls, hits, steps saved, longest chain) - no timer, nothing per frame.
// Cost per call with Enabled=1: short chains (<= 4 steps) are walked directly; longer ones take
// one lock + one hash lookup instead of the walk.
#if defined(BUILD_GOTHIC_2_6_fix) && !defined(BUILD_SPACER) && !defined(BUILD_SPACER_NET)
#define ANITEXTURECACHE_AVAILABLE 1

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <share.h>
#include <string>
#include <unordered_map>

class zCTexture;

namespace AniTextureCache {
struct Settings {
    bool enabled = true;
    bool verify = false;
    bool stats = false;
    std::string logPath;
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
        const std::string dir = exe.substr( 0, slash ) + "\\GD3D11\\";
        const std::string ini = dir + "UserSettings.ini";
        r.enabled = GetPrivateProfileIntA( "AniTextureCache", "Enabled", 1, ini.c_str() ) != 0;
        r.verify = GetPrivateProfileIntA( "AniTextureCache", "Verify", 0, ini.c_str() ) != 0;
        r.stats = GetPrivateProfileIntA( "AniTextureCache", "Stats", 0, ini.c_str() ) != 0;
        r.logPath = dir + "AniTextureCache.log";
        return r;
    }();
    return s;
}

// zCTexture layout (G2 2.6 fix), same offsets as GothicMemoryLocations::zCTexture
constexpr unsigned kOffNextFrame = 0x58;   // zCTexture* nextFrame[3]
constexpr unsigned kOffActAniFrame = 0x70; // int actAniFrame[3]
constexpr unsigned kOffAniFrames = 0x7C;   // int numAniFrames[3]
constexpr int kDirectWalkSteps = 4;        // up to this many steps: walk, no lookup
constexpr size_t kMaxEntries = 8192;       // more than this: start over

struct Key {
    zCTexture* base;
    int steps[3];
    bool operator==( const Key& o ) const {
        return base == o.base && steps[0] == o.steps[0] && steps[1] == o.steps[1] && steps[2] == o.steps[2];
    }
};
struct KeyHash {
    size_t operator()( const Key& k ) const {
        size_t h = reinterpret_cast<size_t>( k.base ) >> 3;
        h = h * 0x9E3779B1u ^ static_cast<size_t>( k.steps[0] );
        h = h * 0x9E3779B1u ^ static_cast<size_t>( k.steps[1] );
        h = h * 0x9E3779B1u ^ static_cast<size_t>( k.steps[2] );
        return h;
    }
};

struct State {
    SRWLOCK lock = SRWLOCK_INIT;
    std::unordered_map<Key, zCTexture*, KeyHash> map; // guarded by lock
    unsigned mapGeneration = 0;                       // guarded by lock
    std::atomic<unsigned> generation{ 1 };            // bumped by the engine hooks
    // statistics / verify (guarded by lock)
    unsigned long long lookups = 0, hits = 0, stepsWalked = 0, stepsSaved = 0, directCalls = 0;
    unsigned long long verifyChecks = 0, verifyMismatches = 0;
    int longestChain = 0;
    unsigned long long invalidations = 0;
};

inline State& GetState() {
    static State s;
    return s;
}

/** The engine may have changed a chain or freed a texture: forget everything remembered. */
inline void Invalidate() {
    GetState().generation.fetch_add( 1, std::memory_order_relaxed );
}

inline void LogLine( const char* text ) {
    const Settings& s = Get();
    if ( s.logPath.empty() ) return;
    if ( FILE* f = _fsopen( s.logPath.c_str(), "a", _SH_DENYWR ) ) {
        SYSTEMTIME t;
        GetLocalTime( &t );
        fprintf( f, "%02u:%02u:%02u %s\n", t.wHour, t.wMinute, t.wSecond, text );
        fclose( f );
    }
}

/** The walk of zCTexture::GetAniTexture (0x005F35C0) for precomputed step counts: per channel
    follow nextFrame[channel] 'steps' times, stopping early at the end of the chain. */
inline zCTexture* Walk( zCTexture* base, const int steps[3] ) {
    zCTexture* cur = base;
    for ( int ch = 0; ch < 3; ++ch ) {
        for ( int i = 0; i < steps[ch]; ++i ) {
            zCTexture* next = reinterpret_cast<zCTexture**>( reinterpret_cast<BYTE*>( cur ) + kOffNextFrame )[ch];
            if ( !next ) break;
            cur = next;
        }
    }
    return cur;
}

inline zCTexture* EngineGetAniTexture( zCTexture* base ) {
    return reinterpret_cast<zCTexture*( __fastcall* )( zCTexture* )>( 0x005F35C0 )( base );
}

/** Same result as zCTexture::GetAniTexture( base ) for a texture with the "animated" flag.
    The caller has already run zCTexAniCtrl::AdvanceAni, like zCMaterial::GetAniTexture does. */
inline zCTexture* Resolve( zCTexture* base ) {
    const int* act = reinterpret_cast<const int*>( reinterpret_cast<const BYTE*>( base ) + kOffActAniFrame );
    const int* num = reinterpret_cast<const int*>( reinterpret_cast<const BYTE*>( base ) + kOffAniFrames );
    // engine: a channel is walked only if numAniFrames[ch] != 0, and then 'actAniFrame[ch]' steps
    // (none if <= 0); both are read from the BASE texture for all three channels
    Key key;
    key.base = base;
    int total = 0;
    for ( int ch = 0; ch < 3; ++ch ) {
        key.steps[ch] = (num[ch] != 0 && act[ch] > 0) ? act[ch] : 0;
        total += key.steps[ch];
    }

    const Settings& cfg = Get();
    State& st = GetState();
    if ( total <= kDirectWalkSteps && !cfg.verify && !cfg.stats ) {
        return Walk( base, key.steps );
    }

    zCTexture* result = nullptr;
    bool hit = false;
    char line[256];
    line[0] = 0;
    AcquireSRWLockExclusive( &st.lock );
    if ( total <= kDirectWalkSteps ) {
        result = Walk( base, key.steps );
        ++st.directCalls;
    } else {
        const unsigned gen = st.generation.load( std::memory_order_relaxed );
        if ( st.mapGeneration != gen || st.map.size() > kMaxEntries ) {
            st.map.clear();
            st.mapGeneration = gen;
            ++st.invalidations;
        }
        const auto it = st.map.find( key );
        if ( it != st.map.end() ) {
            result = it->second;
            hit = true;
            ++st.hits;
            st.stepsSaved += static_cast<unsigned>( total );
        } else {
            result = Walk( base, key.steps );
            // the walk itself cannot change a chain, but only remember it if no hook fired meanwhile
            if ( st.generation.load( std::memory_order_relaxed ) == gen ) st.map.emplace( key, result );
            st.stepsWalked += static_cast<unsigned>( total );
        }
        ++st.lookups;
        if ( total > st.longestChain ) st.longestChain = total;
        if ( cfg.stats && (st.lookups & 0xFFFF) == 0 ) {
            sprintf_s( line, "lookups %llu hits %llu (%.1f%%) steps walked %llu saved %llu longest %d | short walks %llu | resets %llu entries %zu | verify %llu mismatches %llu",
                st.lookups, st.hits, st.lookups ? 100.0 * st.hits / st.lookups : 0.0, st.stepsWalked, st.stepsSaved,
                st.longestChain, st.directCalls, st.invalidations, st.map.size(), st.verifyChecks, st.verifyMismatches );
        }
    }
    ReleaseSRWLockExclusive( &st.lock );
    if ( line[0] ) LogLine( line );

    if ( cfg.verify ) {
        zCTexture* engine = EngineGetAniTexture( base );
        bool report = false;
        unsigned long long n = 0;
        AcquireSRWLockExclusive( &st.lock );
        ++st.verifyChecks;
        if ( engine != result ) {
            n = ++st.verifyMismatches;
            report = n <= 50;
        }
        ReleaseSRWLockExclusive( &st.lock );
        if ( report ) {
            sprintf_s( line, "MISMATCH %llu: base %p steps %d/%d/%d %s -> %p, engine %p", n, static_cast<void*>( base ),
                key.steps[0], key.steps[1], key.steps[2], hit ? "remembered" : "walked", static_cast<void*>( result ),
                static_cast<void*>( engine ) );
            LogLine( line );
        }
        return engine;
    }
    return result;
}
}
#else
#define ANITEXTURECACHE_AVAILABLE 0
#endif
