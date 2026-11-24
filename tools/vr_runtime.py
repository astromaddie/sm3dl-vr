"""Hooks for the VR capture and replay (src/vr_replay_gpu.inc), applied only to SM3DL_VR builds."""


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f'Unexpected VR anchor: {old[:60]!r}')
    return source.replace(old, new)


def vr_gpu(source):
    edits = [
        ('#include "gpu.h"\n',
         '#include "gpu.h"\n#include <array>\n#include <bit>\n#include <filesystem>\n#include <fstream>\n'
         '#include <map>\n#include <sstream>\n#include <thread>\n\n'
         'namespace sm3dl_vr {  // src/vr_camera.cpp\nbool real_camera(float out[9], float cap[9]);\nfloat capture_fov();\nfloat game_cot();\n}\n'),
        ('#include "sm3dl_interpolate.inc"\n', '#include "sm3dl_interpolate.inc"\n#include "sm3dl_vr_replay.inc"\n'),
        ('void begin_list() {', '#include "vr_replay_gpu.inc"\n\nvoid begin_list() {'),
        ('    d.pipeline = pipeline(k);', '    d.pipeline = pipeline(k);\n    vr_note_key(k);'),
        ('    uint32_t tri = cur_tris++;', '    uint32_t tri = cur_tris++;\n    vr_raw_triangle(v0, v1, v2);'),
        ('        batch.push_back(cur);\n    }\n}',
         '        batch.push_back(cur);\n    }\n    vr_end_draw(cur.count != 0);\n}'),
        ('    clear_new_depth(cmd);\n    if (!vbuf) batch.clear();',
         '    clear_new_depth(cmd);\n    vr_before_draws(cmd);\n    if (!vbuf) batch.clear();'),
        ('        s->reload = false;\n        if (s->depth) {',
         '        s->reload = false;\n        vr_fill(s.get(), value, control);\n        if (s->depth) {'),
        ('    flush();\n    if (alias && overwritten(src)) return false;',
         '    flush();\n    vr_transfer(src, top, right_eye);\n    if (alias && overwritten(src)) return false;'),
    ]
    for old, new in edits:
        source = replace_once(source, old, new)
    return source + '''
namespace pica::gpu {
bool vr_capturing() { return vr_capture_active(); }
void vr_note_input(const float *in16x4, const float *out) { vr_note_input_impl(in16x4, out); }
} // namespace pica::gpu
'''


def vr_gpu_header(source):
    return replace_once(source, 'extern Costs costs;\n',
                        'extern Costs costs;\n\n// VR capture (SM3DL_VR builds)\nbool vr_capturing();\n'
                        'void vr_note_input(const float *in16x4, const float *out);\n')


def vr_pica(source):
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


def apply(src, edit):
    edit(src / 'video/gpu/gpu.cpp', vr_gpu)
    edit(src / 'video/gpu/gpu.h', vr_gpu_header)
    edit(src / 'video/pica.cpp', vr_pica)
    edit(src / 'kernel/kernel.cpp', vr_kernel)
    edit(src / 'hle/hid.cpp', vr_hid)
