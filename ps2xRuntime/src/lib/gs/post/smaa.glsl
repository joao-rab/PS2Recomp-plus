#version 450
layout(push_constant) uniform Push { vec4 metrics; };
#define SMAA_RT_METRICS metrics
#define SMAA_GLSL_4 1
#define SMAA_PRESET_ULTRA 1
#ifdef VERTEX
#define SMAA_INCLUDE_PS 0
#else
#define SMAA_INCLUDE_VS 0
#endif
#include "SMAA.hlsl"
#ifdef VERTEX
layout(location = 0) out vec2 uv;
layout(location = 1) out vec4 offset[3];
#if PASS == 2
layout(location = 4) out vec2 pix;
#endif
void main()
{
    uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
#if PASS == 1
    SMAAEdgeDetectionVS(uv, offset);
#elif PASS == 2
    SMAABlendingWeightCalculationVS(uv, pix, offset);
#else
    vec4 o; SMAANeighborhoodBlendingVS(uv, o); offset[0] = offset[1] = offset[2] = o;
#endif
}
#else
layout(location = 0) in vec2 uv;
layout(location = 1) in vec4 offset[3];
#if PASS == 2
layout(location = 4) in vec2 pix;
#endif
layout(set = 0, binding = 0) uniform sampler2D tex0;
layout(set = 0, binding = 1) uniform sampler2D tex1;
layout(set = 0, binding = 2) uniform sampler2D tex2;
layout(location = 0) out vec4 color;
void main()
{
#if PASS == 1
    color = vec4(SMAAColorEdgeDetectionPS(uv, offset, tex0), 0.0, 0.0);
#elif PASS == 2
    color = SMAABlendingWeightCalculationPS(uv, pix, offset, tex0, tex1, tex2, vec4(0.0));
#else
    color = vec4(SMAANeighborhoodBlendingPS(uv, offset[0], tex0, tex1).rgb, 1.0);
#endif
}
#endif
