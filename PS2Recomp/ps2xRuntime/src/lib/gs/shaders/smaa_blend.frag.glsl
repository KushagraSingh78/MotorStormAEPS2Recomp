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
