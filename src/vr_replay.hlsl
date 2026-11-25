// VR replay vertex stage. Same interface as the runtime's pica.vert, plus one matrix that
// moves a captured clip-space vertex to another eye:
//   E = P_eye * V_eye * T_table * V_cap^-1 * P_cap^-1
// The PICA depth rules stay as in pica.vert: clip distances for z in [-w, 0], then the
// game's depth scale and offset. The play area's limit is six more clip distances: `box`,
// `floor_plane` and `ceiling_plane` hold a hexagon's six side planes just outside the fade's outer
// radius (vr_fade.hlsl does the fade itself), already composed with the draw's way back to world
// space, so each is one dot product with the captured vertex (zero rows: nothing cut).

struct VSIn {
    [[vk::location(0)]] float4 pos : TEXCOORD0;
    [[vk::location(1)]] float4 color : TEXCOORD1;
    [[vk::location(2)]] float4 tc01 : TEXCOORD2;
    [[vk::location(3)]] float4 tc2w : TEXCOORD3;
    [[vk::location(4)]] float4 quat : TEXCOORD4;
    [[vk::location(5)]] float4 view : TEXCOORD5;
    // the same vertex in the frame before (second vertex buffer; the eye's motion blend)
    [[vk::location(6)]] float4 prev : TEXCOORD6;
};

struct VSOut {
    float4 position : SV_Position;
    float4 clip : SV_ClipDistance0;
    float4 box : SV_ClipDistance1;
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
    float4 opts;      // x: 1 = fog from the source depth (headset eyes; see wdepth below)
                      // y: how much of the frame before (0: this frame's vertex as it is)
    row_major float4x4 box; // the play area's hexagon: four of its sides, inside >= 0
    float4 floor_plane;     // its fifth side (the name is the old table's)
    float4 ceiling_plane;   // and its sixth
    row_major float4x4 prev_m; // the frame before's captured clip space to this frame's: W^-1 W_prev
};

VSOut main(VSIn v) {
    // Motion between game frames: the same vertex in the frame before, moved into this draw's
    // captured clip space, and blended there. W takes both to world space with w 1, so this is a
    // straight blend of the two world positions; everything below (eye, planes, fog) sees it.
    if (opts.y > 0) v.pos = lerp(v.pos, mul(prev_m, v.prev), opts.y);
    float4 p = mul(eye, v.pos);
    VSOut o;
    float z = p.z * depth.x + depth.y * p.w;
    o.position = float4(p.xy, z, p.w);
    o.clip = float4(-p.z, p.z + p.w, dot(floor_plane, v.pos), dot(ceiling_plane, v.pos));
    o.box = mul(box, v.pos);
    o.color = v.color;
    o.tc01 = v.tc01;
    o.tc2w = v.tc2w;
    o.quat = v.quat;
    o.view = v.view;
    // The PICA fog reads depth. In a headset eye that depth is the eye's own, so the eye draws
    // set the W-buffer flag (which only steers fog in shaders that don't write depth) and get the
    // game's own depth here instead: what the fog would have seen from the game's camera.
    float zs = v.pos.z * depth.x + depth.y * v.pos.w;
    // A raw vertex behind the game's camera (w <= 0; the game never showed it, the table does) has
    // no meaningful depth there: it gets the near plane's, so its triangles don't fog up white.
    o.wdepth = opts.x > 0.5 ? (v.pos.w > 1e-3 ? zs / v.pos.w : depth.y) : z;
    return o;
}
