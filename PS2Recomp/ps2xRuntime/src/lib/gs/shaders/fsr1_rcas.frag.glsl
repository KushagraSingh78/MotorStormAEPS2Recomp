#version 330 core

in vec2 vUv;
uniform sampler2D uInputTex;
uniform vec2 uInputSize;
uniform float uSharpness;
uniform int uInputIsLinear;

out vec4 outColor;

vec3 srgbToLinear(vec3 c)
{
    return pow(max(c, vec3(0.0)), vec3(2.2));
}

vec3 linearToSrgb(vec3 c)
{
    return pow(max(c, vec3(0.0)), vec3(1.0 / 2.2));
}

float lumaApprox(vec3 c)
{
    return dot(c, vec3(0.25, 0.50, 0.25));
}

vec3 fetchInput(ivec2 coord, ivec2 maxC)
{
    vec3 c = texelFetch(uInputTex, clamp(coord, ivec2(0), maxC), 0).rgb;
    return (uInputIsLinear != 0) ? c : srgbToLinear(c);
}

void main()
{
    ivec2 maxC = ivec2(uInputSize) - ivec2(1);
    ivec2 sp = clamp(ivec2(vUv * uInputSize), ivec2(0), maxC);

    // 5-tap cross footprint:
    //     b
    //   d e f
    //     h
    vec3 b = fetchInput(sp + ivec2( 0, -1), maxC);
    vec3 d = fetchInput(sp + ivec2(-1,  0), maxC);
    vec3 e = fetchInput(sp,                 maxC);
    vec3 f = fetchInput(sp + ivec2( 1,  0), maxC);
    vec3 h = fetchInput(sp + ivec2( 0,  1), maxC);

    float bL = lumaApprox(b);
    float dL = lumaApprox(d);
    float eL = lumaApprox(e);
    float fL = lumaApprox(f);
    float hL = lumaApprox(h);

    // Noise detection
    float nz = 0.25 * (bL + dL + fL + hL) - eL;
    float maxL = max(max(bL, dL), max(eL, max(fL, hL)));
    float minL = min(min(bL, dL), min(eL, min(fL, hL)));
    nz = clamp(abs(nz) / max(maxL - minL, 1e-5), 0.0, 1.0);
    nz = -0.5 * nz + 1.0;

    // Min/max of 4 neighbors for anti-ringing
    vec3 mn4 = min(min(b, d), min(f, h));
    vec3 mx4 = max(max(b, d), max(f, h));

    // Limiters
    vec3 hitMin = mn4 / max(4.0 * mx4, vec3(1e-5));
    vec3 hitMax = (1.0 - mx4) / max(4.0 * mn4 - 4.0, vec3(-1e-5));
    vec3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-0.1875, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0));

    // Map UI sharpness [0.0, 1.0] -> AMD RCAS stop scale
    float stops = (1.0 - clamp(uSharpness, 0.0, 1.0)) * 2.0;
    float sharpScale = exp2(-stops);
    lobe *= sharpScale * nz;

    float rcpL = 1.0 / (4.0 * lobe + 1.0);
    vec3 pix = (lobe * (b + d + f + h) + e) * rcpL;
    pix = clamp(pix, mn4, mx4);

    outColor = vec4(linearToSrgb(pix), 1.0);
}
