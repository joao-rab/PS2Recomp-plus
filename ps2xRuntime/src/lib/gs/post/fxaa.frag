#version 450
// Fast approximate anti-aliasing: walks along the edge to its ends, then moves the sample across it.
layout(push_constant) uniform Push { vec4 metrics; };
layout(set = 0, binding = 0) uniform sampler2D tex0;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

float luma(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }
float at(vec2 p) { return luma(textureLod(tex0, p, 0.0).rgb); }

void main()
{
    const float kMinimum = 0.0312, kRelative = 0.125, kSubpixel = 0.75;
    const float kStep[12] = float[](1.0, 1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0);
    vec2 px = metrics.xy;
    vec3 center = textureLod(tex0, uv, 0.0).rgb;
    float m = luma(center);
    float n = at(uv + vec2(0, -px.y)), s = at(uv + vec2(0, px.y)), w = at(uv + vec2(-px.x, 0)), e = at(uv + vec2(px.x, 0));
    float lo = min(m, min(min(n, s), min(w, e))), hi = max(m, max(max(n, s), max(w, e)));
    float range = hi - lo;
    color = vec4(center, 1.0);
    if (range < max(kMinimum, hi * kRelative))
        return;
    float nw = at(uv - px), se = at(uv + px), ne = at(uv + vec2(px.x, -px.y)), sw = at(uv + vec2(-px.x, px.y));
    float horizontal = abs(nw + sw - 2.0 * w) + 2.0 * abs(n + s - 2.0 * m) + abs(ne + se - 2.0 * e);
    float vertical = abs(nw + ne - 2.0 * n) + 2.0 * abs(w + e - 2.0 * m) + abs(sw + se - 2.0 * s);
    bool h = horizontal >= vertical;

    float a = h ? n : w, b = h ? s : e;
    float ga = abs(a - m), gb = abs(b - m);
    float across = h ? px.y : px.x;
    if (ga >= gb) across = -across;
    float edge = 0.5 * (m + (ga >= gb ? a : b)), gradient = 0.25 * max(ga, gb);

    vec2 p = uv + (h ? vec2(0, across * 0.5) : vec2(across * 0.5, 0));
    vec2 along = h ? vec2(px.x, 0) : vec2(0, px.y);
    vec2 p1 = p - along, p2 = p + along;
    float d1 = at(p1) - edge, d2 = at(p2) - edge;
    bool end1 = abs(d1) >= gradient, end2 = abs(d2) >= gradient;
    for (int i = 0; i < 12 && !(end1 && end2); ++i)
    {
        if (!end1) { p1 -= along * kStep[i]; d1 = at(p1) - edge; end1 = abs(d1) >= gradient; }
        if (!end2) { p2 += along * kStep[i]; d2 = at(p2) - edge; end2 = abs(d2) >= gradient; }
    }
    float l1 = h ? uv.x - p1.x : uv.y - p1.y, l2 = h ? p2.x - uv.x : p2.y - uv.y;
    bool darker = m < edge;
    bool right = ((l1 < l2 ? d1 : d2) < 0.0) != darker;
    float shift = right ? 0.5 - min(l1, l2) / (l1 + l2) : 0.0;

    float mean = (2.0 * (n + s + w + e) + nw + ne + sw + se) / 12.0;
    float sub = smoothstep(0.0, 1.0, clamp(abs(mean - m) / range, 0.0, 1.0));
    shift = max(shift, sub * sub * kSubpixel);
    color = vec4(textureLod(tex0, uv + (h ? vec2(0, shift * across) : vec2(shift * across, 0)), 0.0).rgb, 1.0);
}
