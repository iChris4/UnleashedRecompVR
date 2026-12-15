#include "movie_common.hlsli"

void main(in VertexShaderInput In VR_VS_INSTANCE_INPUT, out Interpolators Out VR_VS_SPIRV_LAYER_OUTPUTS)
{
    VR_GAME_VS_EYE_STRUCT(Out);
    Out.ProjPos = In.ObjPos;
#ifdef VR_STEREO
    VR_STEREO_APPLY_PANEL(Out.ProjPos, eye);
#endif
    Out.ProjPos.xy += g_HalfPixelOffset * Out.ProjPos.w;
    Out.UV = In.UV;
}
