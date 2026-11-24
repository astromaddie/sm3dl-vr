// VR replay vertex stage. Same interface as the runtime's pica.vert, plus one matrix that
// moves a captured clip-space vertex to another eye:
//   E = P_eye * V_eye * T_table * V_cap^-1 * P_cap^-1
// The PICA depth rules stay as in pica.vert: clip distances for z in [-w, 0], then the
// game's depth scale and offset.

struct VSIn {
    [[vk::location(0)]] float4 pos : TEXCOORD0;
    [[vk::location(1)]] float4 color : TEXCOORD1;
    [[vk::location(2)]] float4 tc01 : TEXCOORD2;
    [[vk::location(3)]] float4 tc2w : TEXCOORD3;
    [[vk::location(4)]] float4 quat : TEXCOORD4;
    [[vk::location(5)]] float4 view : TEXCOORD5;
};

struct VSOut {
    float4 position : SV_Position;
    float2 clip : SV_ClipDistance0;
    [[vk::location(0)]] float4 color : TEXCOORD0;
    [[vk::location(1)]] float4 tc01 : TEXCOORD1;
    [[vk::location(2)]] float4 tc2w : TEXCOORD2;
    [[vk::location(3)]] float4 quat : TEXCOORD3;
    [[vk::location(4)]] float4 view : TEXCOORD4;
    [[vk::location(5)]] float wdepth : TEXCOORD5;
};

[[vk::binding(0, 1)]] cbuffer Vert {
    float4 depth;     // x: scale, y: offset
    row_major float4x4 eye; // E, then the viewport refit the runtime applies
};

VSOut main(VSIn v) {
    float4 p = mul(eye, v.pos);
    VSOut o;
    float z = p.z * depth.x + depth.y * p.w;
    o.position = float4(p.xy, z, p.w);
    o.clip = float2(-p.z, p.z + p.w);
    o.color = v.color;
    o.tc01 = v.tc01;
    o.tc2w = v.tc2w;
    o.quat = v.quat;
    o.view = v.view;
    o.wdepth = z;
    return o;
}
