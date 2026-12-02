#version 330 core

in vec2 vUv;
uniform sampler2D uEdgesTex;
uniform sampler2D uAreaTex;
uniform sampler2D uSearchTex;
uniform vec2 uTexelSize;
uniform int uMaxSearchSteps;
uniform int uMaxSearchStepsDiag;
uniform float uCornerRounding;

out vec4 fragWeights;

float searchLength(sampler2D searchTex, vec2 e, float offset)
{
    vec2 scale = vec2(66.0, 33.0);
    vec2 uv = (vec2(offset * 32.0 + 0.5, 0.5) + e * vec2(2.0, 2.0)) / scale;
    return texture(searchTex, uv).r;
}

float searchXLeft(vec2 texcoord, float end)
{
    vec2 tc = texcoord;
    for (int i = 0; i < 32; ++i)
    {
        if (i >= uMaxSearchSteps || tc.x <= end) break;
        vec2 e = texture(uEdgesTex, tc).rg;
        if (e.g < 0.8281) break;
        tc.x -= 2.0 * uTexelSize.x;
    }
    float offset = -(255.0 / 127.0) * searchLength(uSearchTex, texture(uEdgesTex, tc).rg, 0.0) + 3.25;
    return tc.x + offset * uTexelSize.x;
}

float searchXRight(vec2 texcoord, float end)
{
    vec2 tc = texcoord;
    for (int i = 0; i < 32; ++i)
    {
        if (i >= uMaxSearchSteps || tc.x >= end) break;
        vec2 e = texture(uEdgesTex, tc).rg;
        if (e.g < 0.8281) break;
        tc.x += 2.0 * uTexelSize.x;
    }
    float offset = -(255.0 / 127.0) * searchLength(uSearchTex, texture(uEdgesTex, tc).rg, 0.5) + 3.25;
    return tc.x - offset * uTexelSize.x;
}

float searchYUp(vec2 texcoord, float end)
{
    vec2 tc = texcoord;
    for (int i = 0; i < 32; ++i)
    {
        if (i >= uMaxSearchSteps || tc.y >= end) break;
        vec2 e = texture(uEdgesTex, tc).rg;
        if (e.r < 0.8281) break;
        tc.y += 2.0 * uTexelSize.y;
    }
    float offset = -(255.0 / 127.0) * searchLength(uSearchTex, texture(uEdgesTex, tc).gr, 0.0) + 3.25;
    return tc.y - offset * uTexelSize.y;
}

float searchYDown(vec2 texcoord, float end)
{
    vec2 tc = texcoord;
    for (int i = 0; i < 32; ++i)
    {
        if (i >= uMaxSearchSteps || tc.y <= end) break;
        vec2 e = texture(uEdgesTex, tc).rg;
        if (e.r < 0.8281) break;
        tc.y -= 2.0 * uTexelSize.y;
    }
    float offset = -(255.0 / 127.0) * searchLength(uSearchTex, texture(uEdgesTex, tc).gr, 0.5) + 3.25;
    return tc.y + offset * uTexelSize.y;
}

vec2 sampleArea(vec2 dist, float e1, float e2)
{
    vec2 texcoord = vec2(16.0, 16.0) * round(4.0 * vec2(e1, e2)) + dist;
    texcoord = (texcoord + 0.5) / vec2(160.0, 560.0);
    return texture(uAreaTex, texcoord).rg;
}

vec2 searchDiag1(vec2 texcoord, vec2 dir, out vec2 e)
{
    vec2 tc = texcoord;
    e = vec2(0.0);
    for (int i = 0; i < 16; ++i)
    {
        if (i >= uMaxSearchStepsDiag) break;
        tc += dir * uTexelSize;
        e = texture(uEdgesTex, tc).rg;
        if (dot(e, vec2(1.0)) < 1.9) break;
    }
    return tc;
}

void main()
{
    vec4 weights = vec4(0.0);
    vec2 e = texture(uEdgesTex, vUv).rg;

    if (e.g > 0.0)
    {
        vec2 diagE;
        vec2 d1 = searchDiag1(vUv, vec2(-1.0, -1.0), diagE);
        vec2 d2 = searchDiag1(vUv, vec2( 1.0,  1.0), diagE);
        float diagLen = length(d2 - d1) / length(uTexelSize);

        float leftX  = searchXLeft(vUv - vec2(uTexelSize.x * 0.25, 0.0), vUv.x - float(uMaxSearchSteps) * uTexelSize.x);
        float rightX = searchXRight(vUv + vec2(uTexelSize.x * 1.25, 0.0), vUv.x + float(uMaxSearchSteps) * uTexelSize.x);
        vec2 d = vec2(abs(vUv.x - leftX) / uTexelSize.x, abs(rightX - vUv.x) / uTexelSize.x);
        d = clamp(d, vec2(0.0), vec2(15.0));

        float e1 = texture(uEdgesTex, vec2(leftX, vUv.y + uTexelSize.y * 0.5)).r;
        float e2 = texture(uEdgesTex, vec2(rightX + uTexelSize.x, vUv.y + uTexelSize.y * 0.5)).r;
        vec2 area = sampleArea(d, e1, e2);

        if (diagLen > 1.5 && uMaxSearchStepsDiag > 0)
            area = mix(area, vec2(0.35), 0.35);

        float cornerFactor = 1.0 - (uCornerRounding / 100.0) * 0.5 * step(0.5, e1 + e2);
        weights.rg = area * cornerFactor;
    }

    if (e.r > 0.0)
    {
        float upY   = searchYUp(vUv + vec2(0.0, uTexelSize.y * 0.25), vUv.y + float(uMaxSearchSteps) * uTexelSize.y);
        float downY = searchYDown(vUv - vec2(0.0, uTexelSize.y * 1.25), vUv.y - float(uMaxSearchSteps) * uTexelSize.y);
        vec2 d = vec2(abs(upY - vUv.y) / uTexelSize.y, abs(vUv.y - downY) / uTexelSize.y);
        d = clamp(d, vec2(0.0), vec2(15.0));

        float e1 = texture(uEdgesTex, vec2(vUv.x - uTexelSize.x * 0.5, upY)).g;
        float e2 = texture(uEdgesTex, vec2(vUv.x - uTexelSize.x * 0.5, downY - uTexelSize.y)).g;
        vec2 area = sampleArea(d, e1, e2);

        float cornerFactor = 1.0 - (uCornerRounding / 100.0) * 0.5 * step(0.5, e1 + e2);
        weights.ba = area * cornerFactor;
    }

    fragWeights = weights;
}
