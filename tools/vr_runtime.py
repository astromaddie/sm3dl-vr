"""Hooks for the VR capture and replay (src/vr_replay_gpu.inc), applied only to SM3DL_VR builds."""


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'Unexpected VR anchor: {old[:60]!r}')
    return source.replace(old, new)


def vr_gpu(source):
    edits = [
        ('#include "gpu.h"\n',
         '#include "gpu.h"\n#include <array>\n#include <bit>\n#include <deque>\n#include <filesystem>\n#include <fstream>\n'
         '#include <map>\n#include <mutex>\n#include <sstream>\n#include <thread>\n\n'
         'namespace sm3dl_vr {  // src/vr_camera.cpp\nbool real_camera(float out[9], float cap[9]);\nfloat capture_fov();\nfloat game_cot();\n'
         'extern bool probe_on;\nvoid probe_gpu(uint32_t kind, uint32_t a, uint32_t b);\n}\n'),
        ('#include "sm3dl_interpolate.inc"\n', '#include "sm3dl_interpolate.inc"\n#include "sm3dl_vr_replay.inc"\n'),
        ('void begin_list() {', '#include "vr_replay_gpu.inc"\n\nvoid begin_list() {'),
        # a cached frozen actor's draw: its own vertex buffer and the replay vertex stage's matrix
        ('    bool interpolated = false;\n};\n\nstruct TextureUpload',
         '    bool interpolated = false;\n    SDL_GPUBuffer *vr_vbuf = nullptr;\n    SDL_GPUTexture *vr_lut = nullptr;\n'
         '    float vr_eye[16] = {};\n};\n\nstruct TextureUpload'),
        ('    d.pipeline = pipeline(k);', '    d.pipeline = pipeline(k);\n    vr_note_key(k);\n    vr_cache_note_key(k);\n'
         '    if (sm3dl_vr::probe_on) sm3dl_vr::probe_gpu(1, vr_cmd_word, 0);'),
        ('    d.first = uint32_t(vertices.size());\n    cur_skip = false;',
         '    vr_cache_insert_due(d.color, d.depth);\n    d.first = uint32_t(vertices.size());\n    cur_skip = false;'),
        ('    uint32_t tri = cur_tris++;',
         '    uint32_t tri = cur_tris++;\n    vr_raw_triangle(v0, v1, v2);\n    vr_cache_triangle(v0, v1, v2);'),
        ('        batch.push_back(cur);\n    }\n}',
         '        batch.push_back(cur);\n    }\n    vr_end_draw(cur.count != 0);\n    vr_cache_end_draw(cur.count != 0);\n}'),
        ('    clear_new_depth(cmd);\n    if (!vbuf) batch.clear();',
         '    clear_new_depth(cmd);\n    vr_before_draws(cmd);\n    vr_cache_before_draws(cmd);\n'
         '    if (!vbuf) std::erase_if(batch, [](const DrawRec &d) { return !d.vr_vbuf; });'),
        ('        SDL_GPUBufferBinding vb{vbuf, 0};\n        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);\n'
         '        SDL_GPUTextureSamplerBinding tex[4] = {\n'
         '            {d.tex[0], d.samp[0]}, {d.tex[1], d.samp[1]}, {d.tex[2], d.samp[2]}, {d.lut ? d.lut : lut_tex, nearest_clamp}};\n'
         '        SDL_BindGPUFragmentSamplers(pass, 0, tex, 4);\n'
         '        SDL_PushGPUVertexUniformData(cmd, 0, d.depth_map, sizeof d.depth_map);\n',
         '        SDL_GPUBufferBinding vb{d.vr_vbuf ? d.vr_vbuf : vbuf, 0};\n        SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);\n'
         '        SDL_GPUTextureSamplerBinding tex[4] = {\n'
         '            {d.tex[0], d.samp[0]}, {d.tex[1], d.samp[1]}, {d.tex[2], d.samp[2]}, {d.vr_lut ? d.vr_lut : d.lut ? d.lut : lut_tex, nearest_clamp}};\n'
         '        SDL_BindGPUFragmentSamplers(pass, 0, tex, 4);\n'
         '        if (d.vr_vbuf) {\n'
         '            struct {\n                float depth[4];\n                float eye[16];\n            } u{};\n'
         '            std::memcpy(u.depth, d.depth_map, sizeof u.depth);\n'
         '            std::memcpy(u.eye, d.vr_eye, sizeof u.eye);\n'
         '            SDL_PushGPUVertexUniformData(cmd, 0, &u, sizeof u);\n'
         '        } else {\n'
         '            SDL_PushGPUVertexUniformData(cmd, 0, d.depth_map, sizeof d.depth_map);\n'
         '        }\n'),
        ('        s->reload = false;\n        if (s->depth) {',
         '        s->reload = false;\n        vr_fill(s.get(), value, control);\n        if (s->depth) {'),
        ('    flush();\n    if (alias && overwritten(src)) return false;',
         '    flush();\n    vr_transfer(src, top, right_eye);\n    if (alias && overwritten(src)) return false;'),
    ]
    for old, new in edits:
        source = replace_once(source, old, new)
    return source + '''
namespace pica::gpu {
uint32_t vr_cmd_word = 0;
bool vr_capturing() { return vr_capture_active(); }
void vr_note_input(const float *in16x4, const float *out) { vr_note_input_impl(in16x4, out); }
void vr_cache_list(bool start) { vr_cache_run(start); }
void vr_cache_jump_from(uint32_t word) { vr_cache_jump(word); }
void vr_cache_walk(const float view[12]) { vr_cache_walk_impl(view); }
void vr_cache_span(uint32_t lo, uint32_t hi, uint32_t actor, int mode) { vr_cache_span_impl(lo, hi, actor, mode); }
void vr_cache_insert(uint32_t at, uint32_t actor) { vr_cache_insert_impl(at, actor); }
int vr_cache_state(uint32_t actor) { return vr_cache_state_impl(actor); }
void vr_cache_measure_only() { vr_cache_measure_only_impl(); }
void vr_cache_drop(uint32_t actor, bool woke) { vr_cache_drop_impl(actor, woke); }
void vr_cache_log(uint32_t tick) { vr_cache_log_impl(tick); }
} // namespace pica::gpu
'''


def vr_gpu_header(source):
    return replace_once(source, 'extern Costs costs;\n',
                        'extern Costs costs;\n\n// VR capture (SM3DL_VR builds)\nbool vr_capturing();\n'
                        '// the guest address of the command being processed (pica.cpp)\nextern uint32_t vr_cmd_word;\n'
                        'void vr_note_input(const float *in16x4, const float *out);\n'
                        '// the frozen-actor cache (vr_replay_gpu.inc): a run of a command list starts or ends, a jump\n'
                        'void vr_cache_list(bool start);\nvoid vr_cache_jump_from(uint32_t word);\n')


def vr_pica(source):
    # the guest address of each command word, so a draw can be traced back to who wrote it
    source = replace_once(source, '            p += 2;\n            uint32_t id = header & 0xFFFF',
                          '            gpu::vr_cmd_word = addr + uint32_t(reinterpret_cast<const uint8_t *>(p) - mem::ptr(addr));\n'
                          '            p += 2;\n            uint32_t id = header & 0xFFFF')
    source = replace_once(source, '    if (gpu::active()) gpu::begin_list();\n    process_command_list(addr, size);',
                          '    if (gpu::active()) gpu::begin_list();\n'
                          '    if (sm3dl_vr::probe_on) sm3dl_vr::probe_gpu(0, addr, size);\n'
                          '    if (gpu::active()) gpu::vr_cache_list(true);\n    process_command_list(addr, size);')
    source = replace_once(source, '    flush_draws(); // the GPU is done with this list once everything in it is drawn\n',
                          '    if (gpu::active()) gpu::vr_cache_list(false);\n'
                          '    flush_draws(); // the GPU is done with this list once everything in it is drawn\n')
    source = replace_once(source, '        if (jump < 0) return;\n',
                          '        if (jump < 0) return;\n        if (gpu::active()) gpu::vr_cache_jump_from(gpu::vr_cmd_word);\n')
    source = replace_once(source, 'namespace pica {', 'namespace sm3dl_vr { // src/vr_camera.cpp\nextern bool probe_on;\n'
                          'void probe_gpu(uint32_t kind, uint32_t a, uint32_t b);\n}\n\nnamespace pica {')
    return replace_once(
        source,
        '        return shade(attrs, map, compiled);\n    };\n    if (n >= 512 && !indexed) {',
        '''        return shade(attrs, map, compiled);
    };
    if (n && gpu::vr_capturing()) {
        Vec4 attrs[16]{}, in[16]{};
        loader.read(index_at(0), attrs);
        for (uint32_t i = 0; i < map.input_count; ++i) in[map.input_registers[i]] = attrs[i];
        const Vertex first = shade_index(index_at(0));
        gpu::vr_note_input(&in[0].v[0], first.a);
    }
    if (n >= 512 && !indexed) {''')


SLIDER = '''
    if (const char *slider = std::getenv("SM3DL_VR_SLIDER")) {
        float v = std::strtof(slider, nullptr);
        uint32_t bits;
        std::memcpy(&bits, &v, 4);
        mem::write32(mem::SHARED_PAGE + 0x80, bits);
        mem::write32(mem::SHARED_PAGE + 0x84, v > 0 ? 1 : 0);
    }
'''


def vr_kernel(source):
    # SM3DL_VR_SLIDER=<0..1>: the 3D slider position in the shared page (3D_SLIDERSTATE at +0x80,
    # 3D_LEDSTATE at +0x84). Above zero the game draws its own right eye, the replay's reference.
    anchor = '    mem::write32(mem::SHARED_PAGE + 0x04, 1);          // RUNNING_HW: product\n'
    return replace_once(source, anchor, anchor + SLIDER.lstrip('\n'))


HID_DECLS = '''
namespace sm3dl_vr { // src/vr_camera.cpp
bool hid_scripted();
frontend::Input hid_script_input();
}
'''

HID_PUMP = '''
void vr_hid_pump() {
    std::lock_guard lk(kernel::k().lock);
    if (vr_instance && vr_instance->shared->mapped) {
        vr_instance->pad_update(kernel::ticks(), current_input());
        vr_instance->pad0->signal();
    }
}
'''


def vr_hid(source):
    # SM3DL_VR_SCRIPT (src/vr_camera.cpp): while a tick-keyed input script runs, the timer stops
    # writing the pad ring and vr_hid_pump writes one pad sample just before each logic tick.
    source = replace_once(source, '#include <cstring>\n', '#include <cstring>\n' + HID_DECLS)
    source = replace_once(source, '    frontend::Input in = frontend::input();\n    constexpr int THRESHOLD',
                          '    frontend::Input in = sm3dl_vr::hid_scripted() ? sm3dl_vr::hid_script_input()'
                          ' : frontend::input();\n    constexpr int THRESHOLD')
    start = source.index('        // pad: header')
    end = source.index('        // touch: header')
    pad = source[start:end]
    source = (source[:start] + '        uint64_t last;\n        if (!sm3dl_vr::hid_scripted()) pad_update(now, in);\n\n'
              + source[end:])
    method = '    void pad_update(uint64_t now, const frontend::Input &in) {\n' + pad + '    }\n\n'
    source = replace_once(source, '    // one update of every ring', method + '    // one update of every ring')
    source = replace_once(source, '        shared->name = "HID";\n', '        shared->name = "HID";\n        vr_instance = this;\n')
    source = replace_once(source, 'struct Hid : Service {', 'struct Hid;\nHid *vr_instance = nullptr;\n\nstruct Hid : Service {')
    return replace_once(source, '} // namespace\n\nvoid register_hid()', '} // namespace\n' + HID_PUMP + '\nvoid register_hid()')


def vr_log(source):
    # every guest function entry, for the VR probes in src/vr_camera.cpp (null unless one is on)
    return replace_once(source, 'extern "C" void recomp_trace_enter(const Ctx *ctx, uint32_t addr) {\n',
                        'extern "C" void (*vr_trace_hook)(const Ctx *ctx, uint32_t addr) = nullptr;\n'
                        'extern "C" void recomp_trace_enter(const Ctx *ctx, uint32_t addr) {\n'
                        '    if (vr_trace_hook) vr_trace_hook(ctx, addr);\n')


def apply(src, edit):
    edit(src / 'log.cpp', vr_log)
    edit(src / 'video/gpu/gpu.cpp', vr_gpu)
    edit(src / 'video/gpu/gpu.h', vr_gpu_header)
    edit(src / 'video/pica.cpp', vr_pica)
    edit(src / 'kernel/kernel.cpp', vr_kernel)
    edit(src / 'hle/hid.cpp', vr_hid)
