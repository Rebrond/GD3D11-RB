#pragma once
// MobInstancing: rigid "mobs" (zCModel visuals made only of node attachments: chests, doors,
// furniture...) are drawn through the static-vob instancing path in the main pass instead of one by one.
// Per mob the renderer still does exactly the engine-side upkeep of GothicAPI::DrawSkeletalMeshVob
// (SetIsVisible, bone transforms, UpdateAttachedVobs, UpdateMeshLibTexAniState, node TexAniState); only the
// submission changes: each (texture, mesh) pair gets one DrawIndexedInstanced with all instances.
// Mobs that do not qualify (soft-skin meshes, morph-mesh attachments, hand-only drawing, not yet extracted node
// visuals, non-indexed meshes, shadows off) keep the original path. Shadow passes are unchanged.
// UserSettings.ini [MobInstancing] Enabled=1 (0 = original path).
#include <string>
#include <Windows.h>
#include "ConstantBufferStructs.h"

struct MeshInfo;
class zCTexture;

struct MobPacket {
    zCTexture* texture;
    MeshInfo* mesh;
    VobInstanceInfo instance;
};

namespace MobInstancing {
inline bool& Enabled() {
    static bool enabled = [] {
        char path[MAX_PATH];
        const DWORD len = GetModuleFileNameA( GetModuleHandleA( nullptr ), path, MAX_PATH );
        if ( !len || len >= MAX_PATH ) return true;
        const std::string exe( path, len );
        const size_t slash = exe.find_last_of( "\\/" );
        if ( slash == std::string::npos ) return true;
        const std::string ini = exe.substr( 0, slash ) + "\\GD3D11\\UserSettings.ini";
        return GetPrivateProfileIntA( "MobInstancing", "Enabled", 1, ini.c_str() ) != 0;
    }();
    return enabled;
}
}
