//--------------------------------------------------------------------------------------
// NpcFade: depth-only pass pixel shader that only applies the dither discard,
// bound for fading NPCs in the sun shadow map pass (which otherwise has no pixel shader).
//--------------------------------------------------------------------------------------
#include <Dither.h>

struct PS_INPUT
{
	float2 vTexcoord		: TEXCOORD0;
	float2 vTexcoord2		: TEXCOORD1;
	float4 vDiffuse			: TEXCOORD2;
	float3 vNormalVS		: TEXCOORD4;
	float3 vViewPosition	: TEXCOORD5;
	float4 vPosition		: SV_POSITION;
};

void PSMain( PS_INPUT Input )
{
	DoDitherFade( Input.vPosition.xy );
}
