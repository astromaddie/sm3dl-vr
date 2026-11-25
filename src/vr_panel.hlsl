// VR panels drawn into the headset eyes: a textured quad (the floating course HUD,
// or the top and bottom screens in menus). The quad is the unit square around its centre; `mvp`
// takes it to the eye's clip space (PICA depth convention, z in [-w, 0], as the world draws).

struct VSOut {
    float4 position : SV_Position;
    [[vk::location(0)]] float2 uv : TEXCOORD0;
};

cbuffer Vert : register(b0, space1) {
    row_major float4x4 mvp;
    float4 uv_rect; // x, y, w, h of the texture to show
};

VSOut vs_main(uint id : SV_VertexID) {
    // two triangles: 0 1 2, 2 1 3 over the corners (0,0) (1,0) (0,1) (1,1)
    static const uint corner[6] = {0, 1, 2, 2, 1, 3};
    uint c = corner[id];
    float2 q = float2(c & 1, c >> 1);
    float4 p = mul(mvp, float4(q.x - 0.5, 0.5 - q.y, 0, 1));
    VSOut o;
    o.position = float4(p.xy, -p.z, p.w);
    o.uv = uv_rect.xy + q * uv_rect.zw;
    return o;
}

[[vk::combinedImageSampler]] Texture2D<float4> image : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState image_sampler : register(s0, space2);

cbuffer Frag : register(b0, space3) {
    float4 opts; // x: the least alpha (a dark backing under a HUD), y: 1 = colour is already premultiplied,
                 // z: 1 = a flat colour (tint) instead of the texture; 2 = the average of a row of the
                 // texture (uv_rect.y, from tint.x to tint.y), at weight opts.w (the sky fill);
                 // for a texture, w fades it out (0 shown, 1 gone)
    float4 tint;
};

float4 ps_main(VSOut i) : SV_Target0 {
    if (opts.z > 1.5) {
        float3 c = 0;
        for (int k = 0; k < 8; k++)
            c += image.Sample(image_sampler, float2(lerp(tint.x, tint.y, (k + 0.5) / 8.0), tint.z)).rgb;
        return float4(c / 8.0 * opts.w, opts.w);
    }
    if (opts.z > 0.5) return tint;
    float4 c = image.Sample(image_sampler, i.uv);
    float a = max(c.a, opts.x);
    float3 rgb = opts.y > 0.5 ? c.rgb : c.rgb * c.a;
    return float4(rgb, a) * (1.0 - opts.w);
}
