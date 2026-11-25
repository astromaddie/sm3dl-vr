// VR play area fade (src/vr_live_gpu.inc, vr_live_eye). After an eye's level is drawn, one
// fullscreen pass reads the eye's depth, puts each pixel back in the play space, and blends the
// game's sky over it by how far out it is: nothing within view_radius of the play area's centre,
// easing to all of it over fade_width, and the same easing below view_below and above view_above.
// The sky comes from a quarter-size picture of the eye's own sky (the dome and its cloud layers,
// drawn just before; in a course with no dome it's the sky fill alone, the game's colour above its
// view), so the level fades into what's behind it like fog, with no blending or discard in the
// level's draws.

struct VSOut {
    float4 position : SV_Position;
};

VSOut vs_main(uint id : SV_VertexID) {
    // one triangle over the whole target
    float2 q = float2((id << 1) & 2, id & 2);
    VSOut o;
    o.position = float4(q * 2 - 1, 0, 1);
    return o;
}

[[vk::combinedImageSampler]] Texture2D<float4> depth_tex : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState depth_sampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D<float4> sky_tex : register(t1, space2);
[[vk::combinedImageSampler]] SamplerState sky_sampler : register(s1, space2);

cbuffer Frag : register(b0, space3) {
    row_major float4x4 unproject; // eye clip (PICA depth: z = -depth * w) to the play space
    float4 centre;                // x, z: the play area's centre; y: the table top; w unused
    float4 radial;                // x: view_radius, y: 1 / fade_width, z: 1 / width (pixels), w: 1 / height
    float4 vertical;              // x: view_below, y: view_above, z: 1 / fade_width below, w: above
};

float4 ps_main(VSOut i) : SV_Target0 {
    float2 uv = i.position.xy * radial.zw;
    // the nearest depth of the pixel and its four neighbours: a silhouette's edge pixels can carry
    // its colour without its depth (the sky's), and would stay as a dotted outline in the sky.
    // A sky pixel that picks up a neighbour's depth fades toward the same sky, which changes nothing.
    float d = depth_tex.SampleLevel(depth_sampler, uv, 0).r;
    d = min(d, depth_tex.SampleLevel(depth_sampler, uv + float2(radial.z, 0), 0).r);
    d = min(d, depth_tex.SampleLevel(depth_sampler, uv - float2(radial.z, 0), 0).r);
    d = min(d, depth_tex.SampleLevel(depth_sampler, uv + float2(0, radial.w), 0).r);
    d = min(d, depth_tex.SampleLevel(depth_sampler, uv - float2(0, radial.w), 0).r);
    if (d >= 1.0) return float4(0, 0, 0, 0); // nothing drawn there but the fill
    // SDL_GPU's viewport puts NDC +y at the top row
    float4 q = mul(unproject, float4(uv.x * 2 - 1, 1 - uv.y * 2, -d, 1));
    float3 p = q.xyz / q.w;
    float r = length(p.xz - centre.xz);
    if (r > 50) return float4(0, 0, 0, 0); // the sky itself (400 m out)
    float h = p.y - centre.y;
    float f = saturate((r - radial.x) * radial.y);
    f = max(f, saturate((-h - vertical.x) * vertical.z));
    f = max(f, saturate((h - vertical.y) * vertical.w));
    f = f * f * (3 - 2 * f);
    return float4(sky_tex.SampleLevel(sky_sampler, uv, 0).rgb, f);
}
