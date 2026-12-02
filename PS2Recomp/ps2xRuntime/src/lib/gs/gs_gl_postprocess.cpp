#include "gs_gl_postprocess.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

namespace msae_gs
{
    namespace
    {
        constexpr const char *kFullscreenVert = R"GLSL(
#version 330 core
out vec2 vUv;
void main()
{
    vec2 pos = vec2((gl_VertexID == 1) ? 3.0 : -1.0, (gl_VertexID == 2) ? 3.0 : -1.0);
    vUv = pos * 0.5 + 0.5;
    gl_Position = vec4(pos, 0.0, 1.0);
}
)GLSL";

        constexpr const char *kBlitFrag = R"GLSL(
#version 330 core
in vec2 vUv;
uniform sampler2D uTex;
out vec4 outColor;
void main()
{
    outColor = vec4(texture(uTex, vUv).rgb, 1.0);
}
)GLSL";

        constexpr const char *kSmaaEdgeFrag = R"GLSL(
#version 330 core
in vec2 vUv;
uniform sampler2D uColorTex;
uniform vec2 uTexelSize;
uniform float uThreshold;
out vec2 fragEdges;

float calcLuma(vec3 rgb)
{
    return dot(rgb, vec3(0.2126, 0.7152, 0.0722));
}

void main()
{
    float L = calcLuma(texture(uColorTex, vUv).rgb);
    float Lleft = calcLuma(texture(uColorTex, vUv + vec2(-uTexelSize.x, 0.0)).rgb);
    float Ltop  = calcLuma(texture(uColorTex, vUv + vec2(0.0,  uTexelSize.y)).rgb);

    vec2 delta;
    delta.x = abs(L - Lleft);
    delta.y = abs(L - Ltop);
    vec2 edges = step(vec2(uThreshold), delta);

    if (dot(edges, vec2(1.0)) == 0.0)
    {
        fragEdges = vec2(0.0);
        return;
    }

    float Lright  = calcLuma(texture(uColorTex, vUv + vec2( uTexelSize.x, 0.0)).rgb);
    float Lbottom = calcLuma(texture(uColorTex, vUv + vec2(0.0, -uTexelSize.y)).rgb);
    float Lleft2  = calcLuma(texture(uColorTex, vUv + vec2(-2.0 * uTexelSize.x, 0.0)).rgb);
    float Ltop2   = calcLuma(texture(uColorTex, vUv + vec2(0.0,  2.0 * uTexelSize.y)).rgb);

    vec4 maxDelta = vec4(
        max(delta.x, abs(L - Lright)),
        max(delta.y, abs(L - Lbottom)),
        abs(Lleft - Lleft2),
        abs(Ltop - Ltop2)
    );
    float finalMax = max(max(maxDelta.x, maxDelta.y), max(maxDelta.z, maxDelta.w));
    edges *= step(vec2(finalMax * 0.5), delta);
    fragEdges = edges;
}
)GLSL";

        constexpr const char *kSmaaWeightFrag = R"GLSL(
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
)GLSL";

        constexpr const char *kSmaaBlendFrag = R"GLSL(
#version 330 core
in vec2 vUv;
uniform sampler2D uColorTex;
uniform sampler2D uBlendTex;
uniform vec2 uTexelSize;
out vec4 outColor;

void main()
{
    vec4 a;
    a.x = texture(uBlendTex, vUv + vec2(uTexelSize.x, 0.0)).a;
    a.y = texture(uBlendTex, vUv + vec2(0.0, -uTexelSize.y)).g;
    a.wz = texture(uBlendTex, vUv).xz;

    if (dot(a, vec4(1.0)) < 1e-5)
    {
        outColor = texture(uColorTex, vUv);
        return;
    }

    bool horiz = max(a.x, a.z) > max(a.y, a.w);
    vec4 blendingOffset = vec4(0.0, a.y, 0.0, a.w);
    vec2 blendingWeight = a.yw;
    if (horiz)
    {
        blendingOffset = vec4(a.x, 0.0, a.z, 0.0);
        blendingWeight = a.xz;
    }

    blendingWeight /= max(dot(blendingWeight, vec2(1.0)), 1e-5);

    vec4 coord0 = vec4(vUv, vUv) + blendingOffset * vec4(uTexelSize.x, -uTexelSize.y, -uTexelSize.x, uTexelSize.y);
    vec3 color = blendingWeight.x * texture(uColorTex, coord0.xy).rgb;
    color += blendingWeight.y * texture(uColorTex, coord0.zw).rgb;
    outColor = vec4(color, 1.0);
}
)GLSL";

        constexpr const char *kFsr1EasuFrag = R"GLSL(
#version 330 core
in vec2 vUv;
uniform sampler2D uInputTex;
uniform vec2 uInputSize;
uniform vec2 uOutputSize;
uniform int uOutputSrgb;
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

void easuSet(inout vec2 dir, inout float len, vec2 pp, bool biS, bool biT, bool biU, bool biV,
             float lA, float lB, float lC, float lD, float lE)
{
    float w = 0.0;
    if (biS) w = (1.0 - pp.x) * (1.0 - pp.y);
    if (biT) w =        pp.x  * (1.0 - pp.y);
    if (biU) w = (1.0 - pp.x) *        pp.y;
    if (biV) w =        pp.x  *        pp.y;

    float dc = lD - lC;
    float cb = lC - lB;
    float lenX = max(abs(dc), abs(cb));
    lenX = (lenX > 0.0) ? (1.0 / lenX) : 0.0;
    float dirX = lD - lB;
    dir.x += dirX * w;
    lenX = clamp(abs(dirX) * lenX, 0.0, 1.0);
    lenX *= lenX;
    len += lenX * w;

    float ec = lE - lC;
    float ca = lC - lA;
    float lenY = max(abs(ec), abs(ca));
    lenY = (lenY > 0.0) ? (1.0 / lenY) : 0.0;
    float dirY = lE - lA;
    dir.y += dirY * w;
    lenY = clamp(abs(dirY) * lenY, 0.0, 1.0);
    lenY *= lenY;
    len += lenY * w;
}

void easuTap(inout vec3 aC, inout float aW, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec3 c)
{
    vec2 v;
    v.x = (off.x * ( dir.x)) + (off.y * dir.y);
    v.y = (off.x * (-dir.y)) + (off.y * dir.x);
    v *= len2;
    float d2 = min(dot(v, v), clp);

    float wB = (2.0 / 5.0) * d2 - 1.0;
    float wA = lob * d2 - 1.0;
    wB *= wB;
    wA *= wA;
    wB = (25.0 / 16.0) * wB - (9.0 / 16.0);
    float w = wB * wA;
    aC += c * w;
    aW += w;
}

vec3 fetchLinear(ivec2 coord, ivec2 maxCoord)
{
    ivec2 c = clamp(coord, ivec2(0), maxCoord);
    return srgbToLinear(texelFetch(uInputTex, c, 0).rgb);
}

void main()
{
    vec2 pos = vUv * uInputSize - vec2(0.5);
    vec2 fp = floor(pos);
    vec2 pp = pos - fp;
    ivec2 base = ivec2(fp);
    ivec2 maxC = ivec2(uInputSize) - ivec2(1);

    vec3 b = fetchLinear(base + ivec2( 0, -1), maxC);
    vec3 c = fetchLinear(base + ivec2( 1, -1), maxC);
    vec3 e = fetchLinear(base + ivec2(-1,  0), maxC);
    vec3 f = fetchLinear(base + ivec2( 0,  0), maxC);
    vec3 g = fetchLinear(base + ivec2( 1,  0), maxC);
    vec3 h = fetchLinear(base + ivec2( 2,  0), maxC);
    vec3 i = fetchLinear(base + ivec2(-1,  1), maxC);
    vec3 j = fetchLinear(base + ivec2( 0,  1), maxC);
    vec3 k = fetchLinear(base + ivec2( 1,  1), maxC);
    vec3 l = fetchLinear(base + ivec2( 2,  1), maxC);
    vec3 n = fetchLinear(base + ivec2( 0,  2), maxC);
    vec3 o = fetchLinear(base + ivec2( 1,  2), maxC);

    float lb = lumaApprox(b), lc = lumaApprox(c);
    float le = lumaApprox(e), lf = lumaApprox(f), lg = lumaApprox(g), lh = lumaApprox(h);
    float li = lumaApprox(i), lj = lumaApprox(j), lk = lumaApprox(k), ll = lumaApprox(l);
    float ln = lumaApprox(n), lo = lumaApprox(o);

    vec2 dir = vec2(0.0);
    float len = 0.0;
    easuSet(dir, len, pp, true,  false, false, false, lb, le, lf, lg, lj);
    easuSet(dir, len, pp, false, true,  false, false, lc, lf, lg, lh, lk);
    easuSet(dir, len, pp, false, false, true,  false, lf, li, lj, lk, ln);
    easuSet(dir, len, pp, false, false, false, true,  lg, lj, lk, ll, lo);

    float dirR = dot(dir, dir);
    bool zro = dirR < (1.0 / 32768.0);
    dirR = inversesqrt(max(dirR, 1e-8));
    dir = zro ? vec2(1.0, 0.0) : (dir * dirR);

    len = len * 0.5;
    len *= len;
    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + ((1.0 / 4.0 - 0.04) - 0.5) * len;
    float clp = 1.0 / lob;

    vec3 min4 = min(min(f, g), min(j, k));
    vec3 max4 = max(max(f, g), max(j, k));

    vec3 aC = vec3(0.0);
    float aW = 0.0;
    easuTap(aC, aW, vec2( 0.0, -1.0) - pp, dir, len2, lob, clp, b);
    easuTap(aC, aW, vec2( 1.0, -1.0) - pp, dir, len2, lob, clp, c);
    easuTap(aC, aW, vec2(-1.0,  1.0) - pp, dir, len2, lob, clp, i);
    easuTap(aC, aW, vec2( 0.0,  1.0) - pp, dir, len2, lob, clp, j);
    easuTap(aC, aW, vec2(-1.0,  0.0) - pp, dir, len2, lob, clp, e);
    easuTap(aC, aW, vec2( 0.0,  0.0) - pp, dir, len2, lob, clp, f);
    easuTap(aC, aW, vec2( 1.0,  0.0) - pp, dir, len2, lob, clp, g);
    easuTap(aC, aW, vec2( 2.0,  0.0) - pp, dir, len2, lob, clp, h);
    easuTap(aC, aW, vec2( 1.0,  1.0) - pp, dir, len2, lob, clp, k);
    easuTap(aC, aW, vec2( 2.0,  1.0) - pp, dir, len2, lob, clp, l);
    easuTap(aC, aW, vec2( 0.0,  2.0) - pp, dir, len2, lob, clp, n);
    easuTap(aC, aW, vec2( 1.0,  2.0) - pp, dir, len2, lob, clp, o);

    vec3 pix = clamp(aC / max(aW, 1e-6), min4, max4);
    if (uOutputSrgb != 0)
        pix = linearToSrgb(pix);
    outColor = vec4(pix, 1.0);
}
)GLSL";

        constexpr const char *kFsr1RcasFrag = R"GLSL(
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

    float nz = 0.25 * (bL + dL + fL + hL) - eL;
    float maxL = max(max(bL, dL), max(eL, max(fL, hL)));
    float minL = min(min(bL, dL), min(eL, min(fL, hL)));
    nz = clamp(abs(nz) / max(maxL - minL, 1e-5), 0.0, 1.0);
    nz = -0.5 * nz + 1.0;

    vec3 mn4 = min(min(b, d), min(f, h));
    vec3 mx4 = max(max(b, d), max(f, h));

    vec3 hitMin = mn4 / max(4.0 * mx4, vec3(1e-5));
    vec3 hitMax = (1.0 - mx4) / max(4.0 * mn4 - 4.0, vec3(-1e-5));
    vec3 lobeRGB = max(-hitMin, hitMax);
    float lobe = max(-0.1875, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0));

    float stops = (1.0 - clamp(uSharpness, 0.0, 1.0)) * 2.0;
    float sharpScale = exp2(-stops);
    lobe *= sharpScale * nz;

    float rcpL = 1.0 / (4.0 * lobe + 1.0);
    vec3 pix = (lobe * (b + d + f + h) + e) * rcpL;
    pix = clamp(pix, mn4, mx4);

    outColor = vec4(linearToSrgb(pix), 1.0);
}
)GLSL";

        std::string toLowerCopy(const char *raw)
        {
            if (!raw)
                return {};
            std::string s(raw);
            for (char &ch : s)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            return s;
        }

        std::string loadShaderSource(const char *fileName, const char *fallbackSource)
        {
            if (const char *dir = std::getenv("MSAE_SHADER_DIR"))
            {
                if (dir[0] != '\0')
                {
                    std::string fullPath = std::string(dir) + "/" + fileName;
                    std::ifstream ifs(fullPath, std::ios::in);
                    if (ifs.is_open())
                    {
                        std::ostringstream ss;
                        ss << ifs.rdbuf();
                        std::string content = ss.str();
                        if (!content.empty())
                            return content;
                    }
                }
            }
            return std::string(fallbackSource);
        }

        GLuint compileShader(GLenum type, const std::string &src, const char *label)
        {
            const GLuint shader = glCreateShader(type);
            const char *cstr = src.c_str();
            glShaderSource(shader, 1, &cstr, nullptr);
            glCompileShader(shader);

            GLint ok = 0;
            glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
            if (!ok)
            {
                char log[2048]{};
                glGetShaderInfoLog(shader, static_cast<GLsizei>(sizeof(log)), nullptr, log);
                std::fprintf(stderr, "[gs_postfx] GLSL compile error (%s): %s\n", label, log);
                glDeleteShader(shader);
                return 0u;
            }
            return shader;
        }

        GLuint linkProgram(const std::string &vsSrc, const std::string &fsSrc, const char *label)
        {
            const GLuint vs = compileShader(GL_VERTEX_SHADER, vsSrc, label);
            if (!vs)
                return 0u;

            const GLuint fs = compileShader(GL_FRAGMENT_SHADER, fsSrc, label);
            if (!fs)
            {
                glDeleteShader(vs);
                return 0u;
            }

            const GLuint prog = glCreateProgram();
            glAttachShader(prog, vs);
            glAttachShader(prog, fs);
            glLinkProgram(prog);
            glDeleteShader(vs);
            glDeleteShader(fs);

            GLint ok = 0;
            glGetProgramiv(prog, GL_LINK_STATUS, &ok);
            if (!ok)
            {
                char log[2048]{};
                glGetProgramInfoLog(prog, static_cast<GLsizei>(sizeof(log)), nullptr, log);
                std::fprintf(stderr, "[gs_postfx] GLSL link error (%s): %s\n", label, log);
                glDeleteProgram(prog);
                return 0u;
            }
            return prog;
        }

        AaMode parseAaModeEnv()
        {
            const std::string val = toLowerCopy(std::getenv("MSAE_AA_MODE"));
            if (val == "smaa2x" || val == "2x" || val == "smaa_2x")
                return AaMode::Smaa2x;
            if (val == "smaa3x" || val == "3x" || val == "smaa_3x")
                return AaMode::Smaa3x;
            if (val == "smaa4x" || val == "4x" || val == "smaa_4x")
                return AaMode::Smaa4x;
            return AaMode::Off;
        }

        FsrMode parseFsrModeEnv()
        {
            const std::string val = toLowerCopy(std::getenv("MSAE_FSR_MODE"));
            if (val == "easu_rcas" || val == "fsr1" || val == "easu" || val == "on" || val == "1")
                return FsrMode::EasuRcas;
            if (val == "rcas" || val == "rcas_only")
                return FsrMode::RcasOnly;
            return FsrMode::Off;
        }

        float parseFsrSharpnessEnv()
        {
            if (const char *env = std::getenv("MSAE_FSR_SHARPNESS"))
            {
                if (env[0] != '\0')
                {
                    char *end = nullptr;
                    const float val = std::strtof(env, &end);
                    if (end != env && std::isfinite(val))
                        return std::clamp(val, 0.0f, 1.0f);
                }
            }
            return 0.50f;
        }
    } // namespace

    void GlPostProcessPipeline::init()
    {
        if (m_initialized)
            return;

        m_aaMode = parseAaModeEnv();
        m_fsrMode = parseFsrModeEnv();
        m_fsrSharpness = parseFsrSharpnessEnv();

        if (m_aaMode != AaMode::Off || m_fsrMode != FsrMode::Off)
        {
            compilePrograms();
            if (m_aaMode != AaMode::Off && m_smaaReady)
                createSmaaLuts();

            const char *aaLabel = m_aaMode == AaMode::Smaa2x ? "smaa2x" :
                                  m_aaMode == AaMode::Smaa3x ? "smaa3x" :
                                  m_aaMode == AaMode::Smaa4x ? "smaa4x" : "off";
            const char *fsrLabel = m_fsrMode == FsrMode::EasuRcas ? "easu_rcas" :
                                   m_fsrMode == FsrMode::RcasOnly ? "rcas" : "off";
            std::fprintf(stderr, "[gs_postfx] active: aa=%s fsr=%s sharpness=%.2f (smaa=%d easu=%d rcas=%d)\n",
                         aaLabel, fsrLabel, m_fsrSharpness,
                         m_smaaReady ? 1 : 0, m_easuReady ? 1 : 0, m_rcasReady ? 1 : 0);
        }

        m_initialized = true;
    }

    void GlPostProcessPipeline::shutdown()
    {
        destroyTarget(m_sceneTarget);
        destroyTarget(m_smaaSuperTarget);
        destroyTarget(m_smaaEdgesTarget);
        destroyTarget(m_smaaWeightsTarget);
        destroyTarget(m_smaaOutTarget);
        destroyTarget(m_smaaOut2Target);
        destroyTarget(m_easuTarget);

        if (m_areaTex) { glDeleteTextures(1, &m_areaTex); m_areaTex = 0u; }
        if (m_searchTex) { glDeleteTextures(1, &m_searchTex); m_searchTex = 0u; }

        if (m_smaaEdgeProg) { glDeleteProgram(m_smaaEdgeProg); m_smaaEdgeProg = 0u; }
        if (m_smaaWeightProg) { glDeleteProgram(m_smaaWeightProg); m_smaaWeightProg = 0u; }
        if (m_smaaBlendProg) { glDeleteProgram(m_smaaBlendProg); m_smaaBlendProg = 0u; }
        if (m_easuProg) { glDeleteProgram(m_easuProg); m_easuProg = 0u; }
        if (m_rcasProg) { glDeleteProgram(m_rcasProg); m_rcasProg = 0u; }
        if (m_blitProg) { glDeleteProgram(m_blitProg); m_blitProg = 0u; }

        m_smaaReady = false;
        m_easuReady = false;
        m_rcasReady = false;
        m_blitReady = false;
        m_initialized = false;
    }

    bool GlPostProcessPipeline::isEnabled() const noexcept
    {
        return (m_aaMode != AaMode::Off && m_smaaReady) ||
               (m_fsrMode == FsrMode::EasuRcas && (m_easuReady || m_rcasReady)) ||
               (m_fsrMode == FsrMode::RcasOnly && m_rcasReady);
    }

    void GlPostProcessPipeline::compilePrograms()
    {
        const std::string vsSrc = loadShaderSource("postprocess_fullscreen.vert.glsl", kFullscreenVert);

        m_blitProg = linkProgram(vsSrc, loadShaderSource("postprocess_blit.frag.glsl", kBlitFrag), "postfx_blit");
        if (m_blitProg)
        {
            m_locBlitTex = glGetUniformLocation(m_blitProg, "uTex");
            m_blitReady = true;
        }

        if (m_aaMode != AaMode::Off)
        {
            m_smaaEdgeProg = linkProgram(vsSrc, loadShaderSource("smaa_edge.frag.glsl", kSmaaEdgeFrag), "smaa_edge");
            m_smaaWeightProg = linkProgram(vsSrc, loadShaderSource("smaa_weight.frag.glsl", kSmaaWeightFrag), "smaa_weight");
            m_smaaBlendProg = linkProgram(vsSrc, loadShaderSource("smaa_blend.frag.glsl", kSmaaBlendFrag), "smaa_blend");

            if (m_smaaEdgeProg && m_smaaWeightProg && m_smaaBlendProg)
            {
                m_locEdgeColor = glGetUniformLocation(m_smaaEdgeProg, "uColorTex");
                m_locEdgeTexelSize = glGetUniformLocation(m_smaaEdgeProg, "uTexelSize");
                m_locEdgeThreshold = glGetUniformLocation(m_smaaEdgeProg, "uThreshold");

                m_locWeightEdges = glGetUniformLocation(m_smaaWeightProg, "uEdgesTex");
                m_locWeightArea = glGetUniformLocation(m_smaaWeightProg, "uAreaTex");
                m_locWeightSearch = glGetUniformLocation(m_smaaWeightProg, "uSearchTex");
                m_locWeightTexelSize = glGetUniformLocation(m_smaaWeightProg, "uTexelSize");
                m_locWeightMaxSteps = glGetUniformLocation(m_smaaWeightProg, "uMaxSearchSteps");
                m_locWeightMaxStepsDiag = glGetUniformLocation(m_smaaWeightProg, "uMaxSearchStepsDiag");
                m_locWeightCornerRounding = glGetUniformLocation(m_smaaWeightProg, "uCornerRounding");

                m_locBlendColor = glGetUniformLocation(m_smaaBlendProg, "uColorTex");
                m_locBlendWeights = glGetUniformLocation(m_smaaBlendProg, "uBlendTex");
                m_locBlendTexelSize = glGetUniformLocation(m_smaaBlendProg, "uTexelSize");
                m_smaaReady = true;
            }
        }

        if (m_fsrMode == FsrMode::EasuRcas)
        {
            m_easuProg = linkProgram(vsSrc, loadShaderSource("fsr1_easu.frag.glsl", kFsr1EasuFrag), "fsr1_easu");
            if (m_easuProg)
            {
                m_locEasuInput = glGetUniformLocation(m_easuProg, "uInputTex");
                m_locEasuInputSize = glGetUniformLocation(m_easuProg, "uInputSize");
                m_locEasuOutputSize = glGetUniformLocation(m_easuProg, "uOutputSize");
                m_locEasuOutputSrgb = glGetUniformLocation(m_easuProg, "uOutputSrgb");
                m_easuReady = true;
            }
        }

        if (m_fsrMode == FsrMode::EasuRcas || m_fsrMode == FsrMode::RcasOnly)
        {
            m_rcasProg = linkProgram(vsSrc, loadShaderSource("fsr1_rcas.frag.glsl", kFsr1RcasFrag), "fsr1_rcas");
            if (m_rcasProg)
            {
                m_locRcasInput = glGetUniformLocation(m_rcasProg, "uInputTex");
                m_locRcasInputSize = glGetUniformLocation(m_rcasProg, "uInputSize");
                m_locRcasSharpness = glGetUniformLocation(m_rcasProg, "uSharpness");
                m_locRcasInputIsLinear = glGetUniformLocation(m_rcasProg, "uInputIsLinear");
                m_rcasReady = true;
            }
        }
    }

    void GlPostProcessPipeline::createSmaaLuts()
    {
        // Procedural SMAA AreaTex (160x560 RG8): encodes subpixel coverage weights for (e1, e2)
        // edge crossing patterns and distances (0..15) across 16x16 sub-blocks.
        constexpr int kAreaW = 160;
        constexpr int kAreaH = 560;
        std::vector<uint8_t> areaData(static_cast<size_t>(kAreaW) * kAreaH * 2u, 0u);

        auto smoothArea = [](float d1, float d2, int e1, int e2) -> std::pair<float, float>
        {
            const float len = d1 + d2 + 1.0f;
            if (e1 == e2)
                return { 0.0f, 0.0f };
            const float p1 = 1.0f - (d1 + 0.5f) / len;
            const float p2 = 1.0f - (d2 + 0.5f) / len;
            float w1 = (e1 > e2) ? std::max(0.0f, 0.5f * p1) : 0.0f;
            float w2 = (e2 > e1) ? std::max(0.0f, 0.5f * p2) : 0.0f;
            return { std::clamp(w1, 0.0f, 1.0f), std::clamp(w2, 0.0f, 1.0f) };
        };

        for (int by = 0; by < 5; ++by)
        {
            for (int bx = 0; bx < 5; ++bx)
            {
                for (int dy = 0; dy < 16; ++dy)
                {
                    for (int dx = 0; dx < 16; ++dx)
                    {
                        const int px = bx * 16 + dx;
                        const int py = by * 16 + dy;
                        auto [w1, w2] = smoothArea(static_cast<float>(dx), static_cast<float>(dy), bx, by);
                        const size_t idx = (static_cast<size_t>(py) * kAreaW + px) * 2u;
                        areaData[idx + 0u] = static_cast<uint8_t>(std::round(w1 * 255.0f));
                        areaData[idx + 1u] = static_cast<uint8_t>(std::round(w2 * 255.0f));
                    }
                }
            }
        }

        glGenTextures(1, &m_areaTex);
        glBindTexture(GL_TEXTURE_2D, m_areaTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RG8, kAreaW, kAreaH, 0, GL_RG, GL_UNSIGNED_BYTE, areaData.data());

        // Procedural SMAA SearchTex (66x33 R8)
        constexpr int kSearchW = 66;
        constexpr int kSearchH = 33;
        std::vector<uint8_t> searchData(static_cast<size_t>(kSearchW) * kSearchH, 0u);
        for (int y = 0; y < kSearchH; ++y)
        {
            for (int x = 0; x < kSearchW; ++x)
            {
                const bool hasEdge = ((x & 1) != 0) || ((y & 1) != 0);
                searchData[static_cast<size_t>(y) * kSearchW + x] = hasEdge ? 127u : 0u;
            }
        }

        glGenTextures(1, &m_searchTex);
        glBindTexture(GL_TEXTURE_2D, m_searchTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, kSearchW, kSearchH, 0, GL_RED, GL_UNSIGNED_BYTE, searchData.data());
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    bool GlPostProcessPipeline::ensureTarget(
        RenderTarget &rt,
        int width,
        int height,
        GLenum preferredFormat,
        GLenum fallbackFormat,
        GLint filter)
    {
        const int w = std::max(1, width);
        const int h = std::max(1, height);
        if (rt.fbo != 0u && rt.tex != 0u && rt.width == w && rt.height == h)
            return true;

        destroyTarget(rt);

        auto tryCreate = [&](GLenum fmt) -> bool
        {
            GLuint tex = 0u;
            GLuint fbo = 0u;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

            const GLenum pixelFormat = (fmt == GL_RG8) ? GL_RG : GL_RGBA;
            const GLenum pixelType = (fmt == GL_RGBA16F) ? GL_FLOAT : GL_UNSIGNED_BYTE;
            glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(fmt), w, h, 0, pixelFormat, pixelType, nullptr);

            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);

            const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glBindTexture(GL_TEXTURE_2D, 0);

            if (status != GL_FRAMEBUFFER_COMPLETE)
            {
                glDeleteFramebuffers(1, &fbo);
                glDeleteTextures(1, &tex);
                return false;
            }

            rt.fbo = fbo;
            rt.tex = tex;
            rt.width = w;
            rt.height = h;
            rt.internalFormat = fmt;
            return true;
        };

        if (tryCreate(preferredFormat))
            return true;
        if (fallbackFormat != preferredFormat && tryCreate(fallbackFormat))
            return true;
        return false;
    }

    void GlPostProcessPipeline::destroyTarget(RenderTarget &rt)
    {
        if (rt.fbo)
        {
            glDeleteFramebuffers(1, &rt.fbo);
            rt.fbo = 0u;
        }
        if (rt.tex)
        {
            glDeleteTextures(1, &rt.tex);
            rt.tex = 0u;
        }
        rt.width = 0;
        rt.height = 0;
    }

    GLuint GlPostProcessPipeline::beginSceneCapture(int srcW, int srcH)
    {
        if (!isEnabled())
            return 0u;

        if (!ensureTarget(m_sceneTarget, srcW, srcH, GL_RGBA8, GL_RGBA8, GL_LINEAR))
            return 0u;

        glBindFramebuffer(GL_FRAMEBUFFER, m_sceneTarget.fbo);
        glViewport(0, 0, m_sceneTarget.width, m_sceneTarget.height);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        return m_sceneTarget.fbo;
    }

    void GlPostProcessPipeline::runSmaaPass(
        GLuint emptyVao,
        GLuint inputTex,
        int width,
        int height,
        RenderTarget &outTarget,
        float threshold,
        int maxSearchSteps,
        int maxSearchStepsDiag,
        float cornerRounding)
    {
        if (!m_smaaReady)
            return;

        if (!ensureTarget(m_smaaEdgesTarget, width, height, GL_RG8, GL_RGBA8, GL_LINEAR) ||
            !ensureTarget(m_smaaWeightsTarget, width, height, GL_RGBA8, GL_RGBA8, GL_LINEAR) ||
            !ensureTarget(outTarget, width, height, GL_RGBA8, GL_RGBA8, GL_LINEAR))
        {
            return;
        }

        const float invW = 1.0f / static_cast<float>(std::max(1, width));
        const float invH = 1.0f / static_cast<float>(std::max(1, height));

        glBindVertexArray(emptyVao);

        // Pass 1: Edge Detection
        glBindFramebuffer(GL_FRAMEBUFFER, m_smaaEdgesTarget.fbo);
        glViewport(0, 0, width, height);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(m_smaaEdgeProg);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, inputTex);
        glUniform1i(m_locEdgeColor, 0);
        glUniform2f(m_locEdgeTexelSize, invW, invH);
        glUniform1f(m_locEdgeThreshold, threshold);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // Pass 2: Blending Weight Calculation
        glBindFramebuffer(GL_FRAMEBUFFER, m_smaaWeightsTarget.fbo);
        glViewport(0, 0, width, height);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUseProgram(m_smaaWeightProg);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, m_smaaEdgesTarget.tex);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, m_areaTex);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, m_searchTex);
        glUniform1i(m_locWeightEdges, 0);
        glUniform1i(m_locWeightArea, 1);
        glUniform1i(m_locWeightSearch, 2);
        glUniform2f(m_locWeightTexelSize, invW, invH);
        glUniform1i(m_locWeightMaxSteps, maxSearchSteps);
        glUniform1i(m_locWeightMaxStepsDiag, maxSearchStepsDiag);
        glUniform1f(m_locWeightCornerRounding, cornerRounding);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // Pass 3: Neighborhood Blending
        glBindFramebuffer(GL_FRAMEBUFFER, outTarget.fbo);
        glViewport(0, 0, width, height);
        glUseProgram(m_smaaBlendProg);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, inputTex);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, m_smaaWeightsTarget.tex);
        glUniform1i(m_locBlendColor, 0);
        glUniform1i(m_locBlendWeights, 1);
        glUniform2f(m_locBlendTexelSize, invW, invH);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    void GlPostProcessPipeline::blitToOutput(GLuint emptyVao, GLuint tex, int vpX, int vpY, int dstW, int dstH)
    {
        if (!m_blitReady)
            return;

        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(vpX, vpY, std::max(1, dstW), std::max(1, dstH));
        glUseProgram(m_blitProg);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex);
        glUniform1i(m_locBlitTex, 0);
        glBindVertexArray(emptyVao);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    void GlPostProcessPipeline::executeAndPresent(
        GLuint emptyVao,
        int srcW,
        int srcH,
        int vpX,
        int vpY,
        int dstW,
        int dstH)
    {
        if (!m_sceneTarget.tex)
            return;

        GLuint currentTex = m_sceneTarget.tex;
        int curW = std::max(1, srcW);
        int curH = std::max(1, srcH);

        // 1. SMAA Stage (before FSR upscaling so upscaling doesn't amplify jagged edges)
        if (m_aaMode != AaMode::Off && m_smaaReady)
        {
            if (m_aaMode == AaMode::Smaa2x)
            {
                runSmaaPass(emptyVao, currentTex, curW, curH, m_smaaOutTarget, 0.08f, 16, 8, 25.0f);
                if (m_smaaOutTarget.tex)
                    currentTex = m_smaaOutTarget.tex;
            }
            else
            {
                // SMAA 3x & 4x: supersample 1.5x (capped at 3840x2160) for finer subpixel edge resolve
                const int superW = std::clamp((curW * 3) / 2, curW, 3840);
                const int superH = std::clamp((curH * 3) / 2, curH, 2160);
                if ((superW != curW || superH != curH) &&
                    m_blitReady &&
                    ensureTarget(m_smaaSuperTarget, superW, superH, GL_RGBA8, GL_RGBA8, GL_LINEAR))
                {
                    glBindFramebuffer(GL_FRAMEBUFFER, m_smaaSuperTarget.fbo);
                    glViewport(0, 0, superW, superH);
                    glUseProgram(m_blitProg);
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, currentTex);
                    glUniform1i(m_locBlitTex, 0);
                    glBindVertexArray(emptyVao);
                    glDrawArrays(GL_TRIANGLES, 0, 3);
                    currentTex = m_smaaSuperTarget.tex;
                    curW = superW;
                    curH = superH;
                }

                const float threshold = (m_aaMode == AaMode::Smaa4x) ? 0.04f : 0.05f;
                runSmaaPass(emptyVao, currentTex, curW, curH, m_smaaOutTarget, threshold, 32, 16, 25.0f);
                if (m_smaaOutTarget.tex)
                    currentTex = m_smaaOutTarget.tex;

                if (m_aaMode == AaMode::Smaa4x)
                {
                    // Secondary refinement pass for 4x-equivalent edge smoothness
                    runSmaaPass(emptyVao, currentTex, curW, curH, m_smaaOut2Target, 0.05f, 32, 16, 25.0f);
                    if (m_smaaOut2Target.tex)
                        currentTex = m_smaaOut2Target.tex;
                }
            }
        }

        // 2. AMD FidelityFX FSR 1.0 Stage (EASU -> RCAS -> FBO 0)
        const int outW = std::max(1, dstW);
        const int outH = std::max(1, dstH);

        if (m_fsrMode == FsrMode::EasuRcas && m_easuReady)
        {
            const bool runRcasAfter = m_rcasReady;
            if (runRcasAfter && ensureTarget(m_easuTarget, outW, outH, GL_RGBA16F, GL_RGBA8, GL_LINEAR))
            {
                // EASU into intermediate output-resolution target (keep linear for RCAS)
                glBindFramebuffer(GL_FRAMEBUFFER, m_easuTarget.fbo);
                glViewport(0, 0, outW, outH);
                glUseProgram(m_easuProg);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, currentTex);
                glUniform1i(m_locEasuInput, 0);
                glUniform2f(m_locEasuInputSize, static_cast<float>(curW), static_cast<float>(curH));
                glUniform2f(m_locEasuOutputSize, static_cast<float>(outW), static_cast<float>(outH));
                glUniform1i(m_locEasuOutputSrgb, 0);
                glBindVertexArray(emptyVao);
                glDrawArrays(GL_TRIANGLES, 0, 3);

                // RCAS directly into FBO 0
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glViewport(vpX, vpY, outW, outH);
                glUseProgram(m_rcasProg);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, m_easuTarget.tex);
                glUniform1i(m_locRcasInput, 0);
                glUniform2f(m_locRcasInputSize, static_cast<float>(outW), static_cast<float>(outH));
                glUniform1f(m_locRcasSharpness, m_fsrSharpness);
                glUniform1i(m_locRcasInputIsLinear, 1);
                glDrawArrays(GL_TRIANGLES, 0, 3);
                return;
            }

            // Fallback: EASU directly to FBO 0 (sRGB output)
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(vpX, vpY, outW, outH);
            glUseProgram(m_easuProg);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, currentTex);
            glUniform1i(m_locEasuInput, 0);
            glUniform2f(m_locEasuInputSize, static_cast<float>(curW), static_cast<float>(curH));
            glUniform2f(m_locEasuOutputSize, static_cast<float>(outW), static_cast<float>(outH));
            glUniform1i(m_locEasuOutputSrgb, 1);
            glBindVertexArray(emptyVao);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            return;
        }

        if (m_fsrMode == FsrMode::RcasOnly && m_rcasReady)
        {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(vpX, vpY, outW, outH);
            glUseProgram(m_rcasProg);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, currentTex);
            glUniform1i(m_locRcasInput, 0);
            glUniform2f(m_locRcasInputSize, static_cast<float>(curW), static_cast<float>(curH));
            glUniform1f(m_locRcasSharpness, m_fsrSharpness);
            glUniform1i(m_locRcasInputIsLinear, 0);
            glBindVertexArray(emptyVao);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            return;
        }

        // Only SMAA active (or FSR shader fallback): blit currentTex to FBO 0
        blitToOutput(emptyVao, currentTex, vpX, vpY, outW, outH);
    }
} // namespace msae_gs
