//--------------------------------------------------------------------------------------
// NpcFade dither: DitherCut 0 = draw everything (also when b6 is unbound: reads 0),
// 0..1 = share of pixels discarded in a 4x4 Bayer pattern (screen space).
//--------------------------------------------------------------------------------------
cbuffer DitherFadeCB : register( b6 )
{
	float DitherCut;
	float3 DitherPad;
};

static const float DitherBayer4[16] = {  0,  8,  2, 10,
                                        12,  4, 14,  6,
                                         3, 11,  1,  9,
                                        15,  7, 13,  5 };

void DoDitherFade( float2 pixel )
{
	if ( DitherCut > 0 )
	{
		uint2 p = uint2( pixel ) % 4;
		if ( (DitherBayer4[p.y * 4 + p.x] + 0.5f) / 16.0f < DitherCut )
			discard;
	}
}
