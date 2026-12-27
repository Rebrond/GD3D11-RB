#pragma once
#include "pch.h"
#include "PerfBudget.h"
#include "HookedFunctions.h"
#include "Engine.h"
#include "GothicAPI.h"
#include "zCResourceManager.h"
#include "zSTRING.h"
#include "D3D7\MyDirectDrawSurface7.h"
#include "AniTextureCache.h"

namespace zCTextureCacheHack {
    __declspec(selectany) unsigned int NumNotCachedTexturesInFrame;
    const int MAX_NOT_CACHED_TEXTURES_IN_FRAME = 40;

    /** If true, this will force all calls to CacheIn to have -1 as parameter, which makes them an immediate cache in!
        Be very careful with this as the game will lag everytime a texture is being loaded!*/
    __declspec(selectany) bool ForceCacheIn;
};

class zCTexture {
public:
    /** Hooks the functions of this Class */
    static void Hook() {
        //DetourAttach( &reinterpret_cast<PVOID&>(HookedFunctions::OriginalFunctions.original_zCTex_D3DXTEX_BuildSurfaces), hooked_XTEX_BuildSurfaces );
        DetourAttach( &reinterpret_cast<PVOID&>(HookedFunctions::OriginalFunctions.ofiginal_zCTextureLoadResourceData), hooked_LoadResourceData );

        zCTextureCacheHack::NumNotCachedTexturesInFrame = 0;
        zCTextureCacheHack::ForceCacheIn = false;

#if ANITEXTURECACHE_AVAILABLE
        // AniTextureCache: every engine function that links textures into a variant/animation
        // chain or frees a texture drops the remembered lookups. Enabled=0: no hooks (original).
        if ( AniTextureCache::Get().enabled ) {
            AniChainHooks& h = GetAniChainHooks();
            DetourAttach( &h.load, hooked_Load );
            DetourAttach( &h.loadSingle, hooked_LoadSingle );
            DetourAttach( &h.addAniTex, hooked_AddAniTex );
            DetourAttach( &h.createTextureTile, hooked_CreateTextureTile );
            DetourAttach( &h.destructor, hooked_Destructor );
        }
#endif
    }

#if ANITEXTURECACHE_AVAILABLE
    /** Engine functions (G2 2.6 fix) that write zCTexture::nextFrame[] or free a texture */
    struct AniChainHooks {
        PVOID load = reinterpret_cast<PVOID>( 0x005F36A0 );              // static zCTexture* __cdecl Load(zSTRING&, int)
        PVOID addAniTex = reinterpret_cast<PVOID>( 0x005F3620 );         // void __thiscall AddAniTex(int, zCTexture*)
        PVOID createTextureTile = reinterpret_cast<PVOID>( 0x005F7420 ); // int __thiscall CreateTextureTile(zCTextureExchange*)
        PVOID destructor = reinterpret_cast<PVOID>( 0x005F34A0 );        // __thiscall ~zCTexture()
        PVOID loadSingle = reinterpret_cast<PVOID>( 0x005F4360 );        // static zCTexture* __cdecl LoadSingle(zSTRING&, int)
        std::atomic<unsigned> loadSingleCalls{ 0 };                      // any thread; a change during a Load = it may have linked a chain
    };
    static AniChainHooks& GetAniChainHooks() {
        static AniChainHooks h;
        return h;
    }

    /** zCTexture::Load links chains inline, but only with textures it got from LoadSingle in the
        same call. A Load that just returns an already loaded texture (name found: refcount + 1,
        e.g. zCView::InsertBack every frame while the inventory is open) calls no LoadSingle and
        changes no chain, so it must not drop the remembered lookups. */
    static zCTexture* __cdecl hooked_Load( void* name, int flags ) {
        std::atomic<unsigned>& calls = GetAniChainHooks().loadSingleCalls;
        const unsigned before = calls.load( std::memory_order_relaxed );
        zCTexture* ret = reinterpret_cast<zCTexture*( __cdecl* )( void*, int )>( GetAniChainHooks().load )( name, flags );
        if ( calls.load( std::memory_order_relaxed ) != before )
            AniTextureCache::Invalidate();
        return ret;
    }

    static zCTexture* __cdecl hooked_LoadSingle( void* name, int flags ) {
        GetAniChainHooks().loadSingleCalls.fetch_add( 1, std::memory_order_relaxed );
        return reinterpret_cast<zCTexture*( __cdecl* )( void*, int )>( GetAniChainHooks().loadSingle )( name, flags );
    }

    static void __fastcall hooked_AddAniTex( zCTexture* thisptr, void* unknwn, int channel, zCTexture* tex ) {
        AniTextureCache::Invalidate();
        reinterpret_cast<void( __fastcall* )( zCTexture*, void*, int, zCTexture* )>( GetAniChainHooks().addAniTex )( thisptr, unknwn, channel, tex );
        AniTextureCache::Invalidate();
    }

    static int __fastcall hooked_CreateTextureTile( zCTexture* thisptr, void* unknwn, void* textureExchange ) {
        AniTextureCache::Invalidate();
        int ret = reinterpret_cast<int( __fastcall* )( zCTexture*, void*, void* )>( GetAniChainHooks().createTextureTile )( thisptr, unknwn, textureExchange );
        AniTextureCache::Invalidate();
        return ret;
    }

    static void __fastcall hooked_Destructor( zCTexture* thisptr, void* unknwn ) {
        AniTextureCache::Invalidate();
        reinterpret_cast<void( __fastcall* )( zCTexture*, void* )>( GetAniChainHooks().destructor )( thisptr, unknwn );
        AniTextureCache::Invalidate();
    }
#endif

    static int __fastcall hooked_LoadResourceData( zCTexture* thisptr ) {
        Engine::GAPI->SetBoundTexture( 7, thisptr ); // Slot 7 is reserved for this
        // TODO: Figure out why some DTX1a Textures crash this
        int ret = HookedFunctions::OriginalFunctions.ofiginal_zCTextureLoadResourceData( thisptr );

        Engine::GAPI->SetBoundTexture( 7, nullptr ); // Slot 7 is reserved for this

        return ret;
    }

    /*
    static int __fastcall hooked_XTEX_BuildSurfaces( void* thisptr, void* unknwn, int iVal ) {
        // Notify the texture and load resources
        int ret = HookedFunctions::OriginalFunctions.original_zCTex_D3DXTEX_BuildSurfaces( thisptr, iVal );

        return ret;
    }
    */

    std::string GetName() {
        const zSTRING& str = __GetName();
        return std::string( str.ToChar(), static_cast<size_t>( str.Length() ) );
    }

    std::string GetNameWithoutExt() {
        std::string n = GetName();

        int p = n.find_last_of( '.' );

        if ( p != std::string::npos )
            n.resize( p );

        return n;
    }

    MyDirectDrawSurface7* GetSurface() {
        return *reinterpret_cast<MyDirectDrawSurface7**>(THISPTR_OFFSET( GothicMemoryLocations::zCTexture::Offset_Surface ));
    }

    void Bind( int slot = 0 ) {
        Engine::GAPI->SetBoundTexture( slot, this );

        reinterpret_cast<void(__fastcall*)( zCTexture*, int, bool, int )>
            ( GothicMemoryLocations::zCTexture::zCTex_D3DInsertTexture )( this, 0, false, slot );
    }

    int LoadResourceData() {
        return reinterpret_cast<int( __fastcall* )( zCTexture* )>( GothicMemoryLocations::zCTexture::LoadResourceData )( this );
    }

    zTResourceCacheState GetCacheState() {
        unsigned char state = *reinterpret_cast<unsigned char*>(THISPTR_OFFSET( GothicMemoryLocations::zCTexture::Offset_CacheState ));
        return (zTResourceCacheState)(state & GothicMemoryLocations::zCTexture::Mask_CacheState);
    }

    /** budgeted = PerfBudget texture budget may defer this load to a later frame (caller must skip drawing) */
    zTResourceCacheState CacheIn( float priority, bool budgeted = false ) {
        zTResourceCacheState cacheState = GetCacheState();
        if ( cacheState == zRES_CACHED_IN ) {
            TouchTimeStamp();
        } else/* if ( cacheState == zRES_CACHED_OUT || zCTextureCacheHack::ForceCacheIn )*/ {
            TouchTimeStampLocal();
            /*zCTextureCacheHack::NumNotCachedTexturesInFrame++;

            if (zCTextureCacheHack::NumNotCachedTexturesInFrame >= zCTextureCacheHack::MAX_NOT_CACHED_TEXTURES_IN_FRAME)
            {
                // Don't let the renderer cache in all textures at once!
                return zRES_CACHED_OUT;
            }*/

#ifndef PUBLIC_RELEASE
            if ( 1 == 0 ) // Small debugger-only section to get the name of currently cachedin texture
            {
                std::string name = GetName();
                LogInfo() << "CacheIn on Texture: " << name;
            }
#endif
            const bool budget = budgeted && PerfBudget::Get().textures && !zCTextureCacheHack::ForceCacheIn &&
                !Engine::GAPI->IsInSavingLoadingState();
            if ( budget && (!PerfBudget::TextureLoadAllowed() || PerfBudget::InBackoff( this )) )
                return zRES_CACHED_OUT;  // PerfBudget: this frame's texture loading time is used up (or a recent load failed)
            Engine::GAPI->SetBoundTexture( 7, this ); // Index 7 is reserved for cacheIn

            // Cache the texture, overwrite priority if wanted.
            const double loadStart = budget ? PerfBudget::NowMs() : 0.0;
            zCResourceManager::GetResourceManager()->CacheIn( this, zCTextureCacheHack::ForceCacheIn ? -1 : priority );
            if ( budget ) {
                PerfBudget::TexFrame().spentMs += PerfBudget::NowMs() - loadStart;
                ++PerfBudget::TexFrame().loads;
                if ( GetCacheState() != zRES_CACHED_IN ) PerfBudget::NoteFailedLoad( this );
            }
        }

        MyDirectDrawSurface7* surface = GetSurface();
        if ( !surface || !surface->IsSurfaceReady() ) {
            if ( zCTextureCacheHack::ForceCacheIn )
                zCResourceManager::GetResourceManager()->CacheIn( this, -1 );
            else
                return zRES_CACHED_OUT;
        }

        return GetCacheState();
    }

    void PrecacheTexAniFrames( float priority ) {
        reinterpret_cast<void( __fastcall* )( zCTexture*, int, float )>
            ( GothicMemoryLocations::zCTexture::PrecacheTexAniFrames )( this, 0, priority );
    }

    void TouchTimeStamp() {
        reinterpret_cast<void( __fastcall* )( zCTexture* )>( GothicMemoryLocations::zCTexture::zCResourceTouchTimeStamp )( this );
    }

    void TouchTimeStampLocal() {
        reinterpret_cast<void( __fastcall* )( zCTexture* )>( GothicMemoryLocations::zCTexture::zCResourceTouchTimeStampLocal )( this );
    }

    bool HasAlphaChannel() {
        unsigned char flags = *reinterpret_cast<unsigned char*>(THISPTR_OFFSET( GothicMemoryLocations::zCTexture::Offset_Flags ));
        return (flags & GothicMemoryLocations::zCTexture::Mask_FlagHasAlpha) != 0;
    }

private:
    const zSTRING& __GetName() {
        return reinterpret_cast<zSTRING&(__fastcall*)( zCTexture* )>( GothicMemoryLocations::zCObject::GetObjectName )( this );
    }
};

