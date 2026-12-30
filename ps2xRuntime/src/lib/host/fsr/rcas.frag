#version 450
// FSR 1 sharpening pass (RCAS), at the size of the window.
#extension GL_GOOGLE_include_directive : require
layout(push_constant) uniform Push { vec4 sizes; vec4 strength; }; // strength.x: stops below the sharpest
layout(set = 0, binding = 0) uniform sampler2D source;
layout(location = 0) out vec4 color;

#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"
#define FSR_RCAS_F 1
AF4 FsrRcasLoadF(ASU2 p) { return texelFetch(source, clamp(p, ivec2(0), textureSize(source, 0) - 1), 0); }
void FsrRcasInputF(inout AF1 r, inout AF1 g, inout AF1 b) {}
#include "ffx_fsr1.h"

void main()
{
    AU4 con;
    FsrRcasCon(con, strength.x);
    AF3 result;
    FsrRcasF(result.r, result.g, result.b, AU2(gl_FragCoord.xy), con);
    color = vec4(result, 1.0);
}
