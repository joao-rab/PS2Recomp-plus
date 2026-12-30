#version 450
// FSR 1 upscaling pass (EASU): from the finished picture to the size it has in the window.
#extension GL_GOOGLE_include_directive : require
layout(push_constant) uniform Push { vec4 sizes; }; // input width, height, output width, height
layout(set = 0, binding = 0) uniform sampler2D source;
layout(location = 0) out vec4 color;

#define A_GPU 1
#define A_GLSL 1
#include "ffx_a.h"
#define FSR_EASU_F 1
AF4 FsrEasuRF(AF2 p) { return textureGather(source, p, 0); }
AF4 FsrEasuGF(AF2 p) { return textureGather(source, p, 1); }
AF4 FsrEasuBF(AF2 p) { return textureGather(source, p, 2); }
#include "ffx_fsr1.h"

void main()
{
    AU4 con0, con1, con2, con3;
    FsrEasuCon(con0, con1, con2, con3, sizes.x, sizes.y, sizes.x, sizes.y, sizes.z, sizes.w);
    AF3 result;
    FsrEasuF(result, AU2(gl_FragCoord.xy), con0, con1, con2, con3);
    color = vec4(result, 1.0);
}
