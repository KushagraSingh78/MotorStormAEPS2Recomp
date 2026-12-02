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

    // Lanczos-2 window approximation: (25/16 * (2/5 * x^2 - 1)^2 - 9/16) * (1/4 * x^2 - 1)^2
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
    vec2 invInput = 1.0 / max(uInputSize, vec2(1.0));
    vec2 pos = vUv * uInputSize - vec2(0.5);
    vec2 fp = floor(pos);
    vec2 pp = pos - fp;
    ivec2 base = ivec2(fp);
    ivec2 maxC = ivec2(uInputSize) - ivec2(1);

    // 12-tap FSR 1.0 EASU footprint:
    //      b c
    //    e f g h
    //    i j k l
    //      n o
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
