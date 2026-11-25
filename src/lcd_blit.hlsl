// Convert rotated PICA rows to an upright 3DS LCD image.
[[vk::combinedImageSampler]] Texture2D<float4> Source : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState Filter : register(s0, space2);

cbuffer Blit : register(b0, space3) {
    float4 Size;
    int4 Mode;
};

// The lower screen's backdrop: near white, with a faint grey dot pattern (247 to 255).
float backdrop(float3 c) {
    const float lo = min(c.r, min(c.g, c.b)), spread = max(c.r, max(c.g, c.b)) - lo;
    return smoothstep(0.92, 0.95, lo) * (1.0 - smoothstep(0.03, 0.05, spread));
}

float4 main(float4 position : SV_Position) : SV_Target0 {
    if ((Mode.x & 4) != 0) {
        // Copy the reserve item's circular slot into the rotated HUD atlas.
        const float2 lcd_size = float2(320, 240);
        const float2 center = float2(Mode.yz);
        float2 offset = float2(position.y - Size.y, Size.x - position.x) * Size.z;
        if (dot(offset, offset) > Size.w * Size.w) discard;
        if (Mode.w != 0) {
            // Keep the enlarged caption on an empty slot, even if a hidden
            // caption draw is still submitted when the filled slot has a gold rim.
            const float3 rim = Source.SampleLevel(Filter, (center - float2(0, 70)) / lcd_size, 0).rgb;
            if (min(rim.r, rim.g) - rim.b < 0.4) discard;
        }
        const float3 c = Source.SampleLevel(Filter, (center + offset) / lcd_size, 0).rgb;
        if ((Mode.x & 8) != 0) {
            // Clear the lower screen's white backdrop inside the ring (premultiplied).
            // A pixel only goes if the backdrop runs unbroken from it out to the
            // copy's edge, so white parts inside the item model stay.
            const float len = length(offset);
            const float2 dir = len > 0.5 ? offset / len : float2(0, -1);
            float clear = backdrop(c);
            for (int i = 1; i <= 30 && clear > 0.0; ++i) {
                const float d = len + 2.0 * i;
                if (d > Size.w) break;
                clear = min(clear, backdrop(Source.SampleLevel(Filter, (center + dir * d) / lcd_size, 0).rgb));
            }
            return float4(c * (1.0 - clear), 1.0 - clear);
        }
        return float4(c, 1.0);
    }
    int x = int(Size.y) - 1 - int(position.y);
    int y = (Mode.x & 1) != 0 ? int(Size.x) - 1 - int(position.x) : int(position.x);
    float2 block = float2(1 << Mode.y, 1 << Mode.z);
    float2 texel = (float2(x, y) + float2(0, Mode.w)) * block + block * 0.5;
    float3 sampled = Source.SampleLevel(Filter, texel / Size.zw, 0).rgb;
    if ((Mode.x & 2) == 0) return float4(sampled, 1.0);
    uint3 rgb = uint3(saturate(sampled) * 255.0 + 0.5);
    uint r = rgb.r >> 3, g = rgb.g >> 2, b = rgb.b >> 3;
    return float4(float3((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)) / 255.0, 1.0);
}
