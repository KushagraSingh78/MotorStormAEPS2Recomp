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

    // Local contrast adaptation prevents false positives on noisy textures
    edges *= step(vec2(finalMax * 0.5), delta);
    fragEdges = edges;
}
