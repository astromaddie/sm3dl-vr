// AArch64 counterpart of the xbyak vertex JIT in pica_shader_jit.cpp, for the
// Steam Frame. It uses the same arch-neutral flow (pica_shader_flow.h) and
// emits NEON with a small hand-written encoder below.
//
// Results match the interpreter (run_arithmetic in pica_shader_arithmetic.h,
// built for AArch64) bit for bit, NaN payloads included, because every step
// is the same instruction in the same operand order: FMUL plus the 0 * inf
// mask, the dot product's scalar FADDs in the interpreter's pinned order, MIN/MAX as compare and
// select (never FMINNM/FMAXNM), MOVA's INT32_MIN rule, no fused multiply-add.
// SM3DL_VERIFY_VERTEX and --verify-shader-jit check that.
#if defined(__aarch64__)

#include "pica_shader_jit.h"
#include "pica_shader_decode.h"
#include "pica_shader_flow.h"
#include "log.h"

#include <array>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#include <sys/mman.h>

namespace pica {
namespace {

// Registers. Generated code uses only caller-saved registers:
//   x0 uniforms, x1 inputs, x2 outputs (x3, the temporaries array, is unused)
//   w9, w13-w17 scratch, w10 a0.x, w11 a0.y, w12 condition bits (bit 0 cx, bit 1 cy)
//   v0-v6 scratch, v7 = 1.0 in every lane, v16-v31 the temporaries r0-r15
enum : unsigned { UNIFORMS = 0, INPUTS = 1, OUTPUTS = 2, A0X = 10, A0Y = 11, CONDITIONS = 12, ONES = 7 };
enum Cond : unsigned { EQ = 0, NE = 1, HS = 2, LO = 3, MI = 4, PL = 5, VS = 6, VC = 7, HI = 8, LS = 9, GE = 10, LT = 11, GT = 12, LE = 13 };

class Assembler {
public:
    struct Label {
        size_t bound = SIZE_MAX;
        std::vector<std::pair<size_t, unsigned>> uses; // instruction index, kind
    };

    std::vector<uint32_t> code;

    void emit(uint32_t word) { code.push_back(word); }

    // General purpose (32-bit forms)
    void ret() { emit(0xD65F03C0); }
    void movz(unsigned rd, uint32_t imm16, unsigned shift = 0) { emit(0x52800000 | (shift / 16) << 21 | (imm16 & 0xffff) << 5 | rd); }
    void movk(unsigned rd, uint32_t imm16, unsigned shift) { emit(0x72800000 | (shift / 16) << 21 | (imm16 & 0xffff) << 5 | rd); }
    void mov_imm(unsigned rd, uint32_t value) {
        movz(rd, value & 0xffff);
        if (value >> 16) movk(rd, value >> 16, 16);
    }
    void add_imm(unsigned rd, unsigned rn, uint32_t imm12) { emit(0x11000000 | imm12 << 10 | rn << 5 | rd); }
    void cmp_imm(unsigned rn, uint32_t imm12) { emit(0x71000000 | imm12 << 10 | rn << 5 | 31); }
    void cmp(unsigned rn, unsigned rm) { emit(0x6B000000 | rm << 16 | rn << 5 | 31); }
    void tst(unsigned rn, unsigned rm) { emit(0x6A000000 | rm << 16 | rn << 5 | 31); }
    void and_(unsigned rd, unsigned rn, unsigned rm) { emit(0x0A000000 | rm << 16 | rn << 5 | rd); }
    void eor(unsigned rd, unsigned rn, unsigned rm) { emit(0x4A000000 | rm << 16 | rn << 5 | rd); }
    void orr_lsl(unsigned rd, unsigned rn, unsigned rm, unsigned shift) { emit(0x2A000000 | rm << 16 | shift << 10 | rn << 5 | rd); }
    void csel(unsigned rd, unsigned rn, unsigned rm, Cond c) { emit(0x1A800000 | rm << 16 | c << 12 | rn << 5 | rd); }
    void cset(unsigned rd, Cond c) { emit(0x1A9F07E0 | (c ^ 1) << 12 | rd); }

    // Loads and stores of q registers
    void ldr_q(unsigned rt, unsigned rn, uint32_t offset) { emit(0x3DC00000 | (offset / 16) << 10 | rn << 5 | rt); }
    void str_q(unsigned rt, unsigned rn, uint32_t offset) { emit(0x3D800000 | (offset / 16) << 10 | rn << 5 | rt); }
    void ldr_q_uxtw4(unsigned rt, unsigned rn, unsigned wm) { emit(0x3CE05800 | wm << 16 | rn << 5 | rt); }
    void ldr_q_literal(unsigned rt, Label &label) { use(label, 1); emit(0x9C000000 | rt); }

    // Vector, four single lanes or sixteen bytes
    void fadd4(unsigned d, unsigned n, unsigned m) { emit(0x4E20D400 | m << 16 | n << 5 | d); }
    void fmul4(unsigned d, unsigned n, unsigned m) { emit(0x6E20DC00 | m << 16 | n << 5 | d); }
    void fcmeq4(unsigned d, unsigned n, unsigned m) { emit(0x4E20E400 | m << 16 | n << 5 | d); }
    void fcmge4(unsigned d, unsigned n, unsigned m) { emit(0x6E20E400 | m << 16 | n << 5 | d); }
    void fcmgt4(unsigned d, unsigned n, unsigned m) { emit(0x6EA0E400 | m << 16 | n << 5 | d); }
    void and16(unsigned d, unsigned n, unsigned m) { emit(0x4E201C00 | m << 16 | n << 5 | d); }
    void bic16(unsigned d, unsigned n, unsigned m) { emit(0x4E601C00 | m << 16 | n << 5 | d); }
    void orr16(unsigned d, unsigned n, unsigned m) { emit(0x4EA01C00 | m << 16 | n << 5 | d); }
    void bsl16(unsigned d, unsigned n, unsigned m) { emit(0x6E601C00 | m << 16 | n << 5 | d); }
    void mov16(unsigned d, unsigned n) {
        if (d != n) orr16(d, n, n);
    }
    void fneg4(unsigned d, unsigned n) { emit(0x6EA0F800 | n << 5 | d); }
    void frintm4(unsigned d, unsigned n) { emit(0x4E219800 | n << 5 | d); }
    void zero(unsigned d) { emit(0x6F00E400 | d); } // movi vd.2d, #0
    void fmov4_one(unsigned d) { emit(0x4F03F600 | d); }
    void tbl(unsigned d, unsigned n, unsigned m) { emit(0x4E000000 | m << 16 | n << 5 | d); }
    void dup4(unsigned d, unsigned n, unsigned lane) { emit(0x4E000400 | ((lane << 3) | 4) << 16 | n << 5 | d); }
    void dup_s(unsigned d, unsigned n, unsigned lane) { emit(0x5E000400 | ((lane << 3) | 4) << 16 | n << 5 | d); }
    void ins_s(unsigned d, unsigned dl, unsigned n, unsigned nl) {
        emit(0x6E000400 | ((dl << 3) | 4) << 16 | (nl << 2) << 11 | n << 5 | d);
    }

    // Scalar single
    void fadd_s(unsigned d, unsigned n, unsigned m) { emit(0x1E202800 | m << 16 | n << 5 | d); }
    void fdiv_s(unsigned d, unsigned n, unsigned m) { emit(0x1E201800 | m << 16 | n << 5 | d); }
    void fsqrt_s(unsigned d, unsigned n) { emit(0x1E21C000 | n << 5 | d); }
    void fmaxnm_s(unsigned d, unsigned n, unsigned m) { emit(0x1E206800 | m << 16 | n << 5 | d); }
    void fminnm_s(unsigned d, unsigned n, unsigned m) { emit(0x1E207800 | m << 16 | n << 5 | d); }
    void fcsel_s(unsigned d, unsigned n, unsigned m, Cond c) { emit(0x1E200C00 | m << 16 | c << 12 | n << 5 | d); }
    void fcmp_s(unsigned n, unsigned m) { emit(0x1E202000 | m << 16 | n << 5); }
    void fcvtzs_ws(unsigned d, unsigned n) { emit(0x1E380000 | n << 5 | d); }
    void fmov_sw(unsigned d, unsigned n) { emit(0x1E270000 | n << 5 | d); }

    // 64-bit forms, the stack and calls, for EX2 and LG2 (call_lane0)
    void sub_sp(uint32_t imm12) { emit(0xD10003FF | imm12 << 10); }
    void add_sp(uint32_t imm12) { emit(0x910003FF | imm12 << 10); }
    void stp_q(unsigned t1, unsigned t2, unsigned rn, uint32_t offset) { emit(0xAD000000 | (offset / 16) << 15 | t2 << 10 | rn << 5 | t1); }
    void ldp_q(unsigned t1, unsigned t2, unsigned rn, uint32_t offset) { emit(0xAD400000 | (offset / 16) << 15 | t2 << 10 | rn << 5 | t1); }
    void stp_x(unsigned t1, unsigned t2, unsigned rn, uint32_t offset) { emit(0xA9000000 | (offset / 8) << 15 | t2 << 10 | rn << 5 | t1); }
    void ldp_x(unsigned t1, unsigned t2, unsigned rn, uint32_t offset) { emit(0xA9400000 | (offset / 8) << 15 | t2 << 10 | rn << 5 | t1); }
    void mov_imm64(unsigned rd, uint64_t value) {
        emit(0xD2800000 | uint32_t(value & 0xffff) << 5 | rd);
        for (unsigned shift = 16; shift < 64; shift += 16)
            if ((value >> shift) & 0xffff) emit(0xF2800000 | (shift / 16) << 21 | uint32_t((value >> shift) & 0xffff) << 5 | rd);
    }
    void blr(unsigned rn) { emit(0xD63F0000 | rn << 5); }

    // Branches
    void b(Label &label) { use(label, 2); emit(0x14000000); }
    void b_cond(Cond c, Label &label) { use(label, 1); emit(0x54000000 | c); }

    void bind(Label &label) {
        label.bound = code.size();
        for (auto [at, kind] : label.uses) patch(at, kind, label.bound);
        label.uses.clear();
    }

    // Literals go after the code, 16-byte aligned.
    void bind_data(Label &label, const void *bytes, size_t size) {
        while (code.size() % 4) emit(0);
        bind(label);
        const size_t first = code.size();
        code.resize(first + (size + 3) / 4);
        std::memcpy(code.data() + first, bytes, size);
    }

    bool in_range = true;

private:
    void use(Label &label, unsigned kind) {
        if (label.bound != SIZE_MAX) patch(code.size(), kind, label.bound, true);
        else label.uses.push_back({code.size(), kind});
    }

    // kind 1: imm19 at bit 5 (B.cond, LDR literal); kind 2: imm26 (B)
    void patch(size_t at, unsigned kind, size_t target, bool pending = false) {
        const int64_t delta = int64_t(target) - int64_t(at);
        if (pending) {
            // The instruction isn't emitted yet: remember and patch once it is.
            backward.push_back({at, kind, target});
            return;
        }
        if (kind == 1) {
            if (delta < -(1 << 18) || delta >= (1 << 18)) in_range = false;
            code[at] |= uint32_t(delta & 0x7ffff) << 5;
        } else {
            if (delta < -(1 << 25) || delta >= (1 << 25)) in_range = false;
            code[at] |= uint32_t(delta & 0x3ffffff);
        }
    }

public:
    struct Backward {
        size_t at;
        unsigned kind;
        size_t target;
    };
    std::vector<Backward> backward;

    void resolve_backward() {
        for (auto &b : backward) patch(b.at, b.kind, b.target);
        backward.clear();
    }
};

class CodeBlock {
public:
    ~CodeBlock() {
        if (memory) munmap(memory, size);
    }
    bool load(const std::vector<uint32_t> &words) {
        size = (words.size() * 4 + 4095) & ~size_t(4095);
        void *p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) return false;
        memory = p;
        std::memcpy(memory, words.data(), words.size() * 4);
        if (mprotect(memory, size, PROT_READ | PROT_EXEC) != 0) return false;
        __builtin___clear_cache(static_cast<char *>(memory), static_cast<char *>(memory) + words.size() * 4);
        return true;
    }
    CompiledVertex entry() const { return reinterpret_cast<CompiledVertex>(memory); }

private:
    void *memory = nullptr;
    size_t size = 0;
};

class VertexEmitter final : public Assembler {
public:
    bool compile(const ShaderSetup &shader, uint32_t entry, bool graph) {
        fmov4_one(ONES);
        movz(CONDITIONS, 0);
        if (graph) {
            if (!emit_graph(shader, entry)) return false;
        } else if (!emit_specialized(shader, entry)) {
            return false;
        }
        for (auto &[order, label] : swizzles) {
            uint8_t bytes[16];
            for (unsigned lane = 0; lane < 4; ++lane)
                for (unsigned byte = 0; byte < 4; ++byte)
                    bytes[lane * 4 + byte] = uint8_t(((order >> (6 - 2 * lane)) & 3) * 4 + byte);
            while (code.size() % 4) emit(0);
            bind_data(label, bytes, sizeof bytes);
        }
        resolve_backward();
        return in_range;
    }

private:
    std::array<bool, 16> initialized{};
    std::array<bool, 2> moved_address{};
    int32_t loop_address = 0;
    unsigned instructions_left = 4096;
    std::map<uint32_t, Label> swizzles;

    static constexpr unsigned temporary(unsigned index) { return 16 + index; }

    bool emit_specialized(const ShaderSetup &shader, uint32_t entry) {
        auto emit_one = [&](uint32_t word, int32_t loop) {
            if (!instructions_left) return false;
            --instructions_left;
            loop_address = loop;
            const auto decoded = decode_arithmetic(word);
            return arithmetic(decoded, shader.swizzle[decoded.descriptor]);
        };
        auto branch = [&](uint32_t word, uint32_t start, uint32_t alternate, uint32_t end, int32_t loop) {
            loop_address = loop;
            return conditional(shader, word, start, alternate, end);
        };
        if (!specialize_vertex_program(shader, entry, emit_one, branch)) return false;
        ret();
        return true;
    }

    // Loads a source operand and returns the register holding it, which is
    // `scratch` or, for an unswizzled temporary, the temporary itself.
    unsigned operand(unsigned scratch, unsigned reg, unsigned relative, uint32_t selector) {
        unsigned source = scratch;
        if (reg < 16) {
            ldr_q(scratch, INPUTS, reg * 16);
        } else if (reg < 32) {
            if (initialized[reg - 16]) source = temporary(reg - 16);
            else zero(scratch);
        } else {
            const unsigned offset = reg - 32;
            if (relative == 1 || relative == 2) {
                if (moved_address[relative - 1]) {
                    Label out_of_range, loaded;
                    add_imm(9, relative == 1 ? A0X : A0Y, offset);
                    cmp_imm(9, 96);
                    b_cond(HS, out_of_range);
                    ldr_q_uxtw4(scratch, UNIFORMS, 9);
                    b(loaded);
                    bind(out_of_range);
                    mov16(scratch, ONES);
                    bind(loaded);
                } else {
                    ldr_q(scratch, UNIFORMS, offset * 16);
                }
            } else {
                const unsigned index = offset + (relative == 3 ? loop_address : 0);
                if (index < 96) ldr_q(scratch, UNIFORMS, index * 16);
                else mov16(scratch, ONES);
            }
        }
        const uint32_t order = (selector >> 1) & 255;
        if (order != 0x1b) {
            const unsigned x = order >> 6;
            if (order == x * 0x55) {
                dup4(scratch, source, x);
            } else {
                ldr_q_literal(6, swizzles[order]);
                tbl(scratch, source, 6);
            }
            source = scratch;
        }
        if (selector & 1) {
            fneg4(scratch, source);
            source = scratch;
        }
        return source;
    }

    // shader_multiply: FMUL, then zero the lanes where ordered inputs made a NaN.
    void multiply(unsigned d, unsigned a, unsigned b) {
        fmul4(3, a, b);
        fcmeq4(4, a, a);
        fcmeq4(5, b, b);
        and16(4, 4, 5);
        fcmeq4(5, 3, 3);
        bic16(4, 4, 5);
        bic16(d, 3, 4);
    }

    void load_float(unsigned s, float value) {
        uint32_t bits;
        std::memcpy(&bits, &value, 4);
        mov_imm(13, bits);
        fmov_sw(s, 13);
    }

    // shader_fmax on AArch64: any NaN gives the bound, otherwise FMAXNM.
    void fmax_bound(unsigned d, unsigned x, unsigned bound) {
        fmaxnm_s(d, x, bound);
        fcmp_s(x, x);
        fcsel_s(d, bound, d, VS);
    }

    void compare_lane(unsigned result, unsigned a, unsigned b, unsigned mode) {
        static constexpr Cond conditions[] = {EQ, NE, MI, LS, GT, GE};
        if (mode >= 6) {
            movz(result, 1);
        } else {
            fcmp_s(a, b);
            cset(result, conditions[mode]);
        }
    }

    void prepare_branch_state() {
        // Both paths may write temporaries and address registers. Give untouched
        // registers their interpreter defaults before the split.
        for (unsigned i = 0; i < initialized.size(); ++i)
            if (!initialized[i]) zero(temporary(i));
        initialized.fill(true);
        if (!moved_address[0]) movz(A0X, 0);
        if (!moved_address[1]) movz(A0Y, 0);
        moved_address.fill(true);
    }

    void jump_on_condition(uint32_t word, Label &target, bool when_true) {
        const uint32_t reference = ((word >> 25) & 1) | (((word >> 24) & 1) << 1);
        unsigned bits = CONDITIONS;
        if (reference) {
            movz(14, reference);
            eor(9, CONDITIONS, 14);
            bits = 9;
        }
        const unsigned mode = (word >> 22) & 3;
        if (mode == 0) {
            movz(14, 3);
            and_(9, bits, 14);
            cmp_imm(9, 3);
            b_cond(when_true ? NE : EQ, target);
        } else {
            movz(14, mode == 1 ? 3 : mode - 1);
            tst(bits, 14);
            b_cond(when_true ? EQ : NE, target);
        }
    }

    bool conditional(const ShaderSetup &shader, uint32_t word, uint32_t start, uint32_t alternate, uint32_t end) {
        prepare_branch_state();
        Label otherwise, done;
        jump_on_condition(word, otherwise, false);
        auto emit_range = [&](uint32_t begin, uint32_t limit) {
            for (uint32_t pc = begin; pc < limit; ++pc) {
                const auto ins = decode_arithmetic(shader.code[pc & 4095]);
                const uint32_t op = ins.word >> 26;
                if (!instructions_left) return false;
                --instructions_left;
                if (op == 0x21) continue;
                if (op >= 0x20 && op < 0x2e) return false;
                if (!arithmetic(ins, shader.swizzle[ins.descriptor])) return false;
            }
            return true;
        };
        if (!emit_range(start, alternate)) return false;
        if (alternate != end) b(done);
        bind(otherwise);
        if (!emit_range(alternate, end)) return false;
        bind(done);
        return true;
    }

    struct FlowFrame {
        uint32_t end, resume;
        auto operator<=>(const FlowFrame &) const = default;
    };

    struct FlowState {
        uint32_t pc;
        size_t depth = 0;
        std::array<FlowFrame, 16> frames{};
        auto operator<=>(const FlowState &) const = default;

        void resolve_returns() {
            while (depth && pc == frames[depth - 1].end) {
                pc = frames[depth - 1].resume;
                frames[--depth] = {};
            }
        }

        bool enter(uint32_t first, uint32_t end, uint32_t resume) {
            if (depth == frames.size()) return false;
            frames[depth++] = {end, resume};
            pc = first;
            return true;
        }
    };

    // Same block graph as the x86 JIT: the PICA return stack is part of the key.
    bool emit_graph(const ShaderSetup &shader, uint32_t entry) {
        prepare_branch_state();
        struct Block {
            FlowState state;
            Label label;
            std::vector<size_t> successors;
        };
        std::map<FlowState, size_t> indices;
        std::deque<Block> blocks;
        auto enqueue = [&](FlowState state) {
            state.resolve_returns();
            auto [it, added] = indices.try_emplace(state, blocks.size());
            if (added) blocks.push_back({state, {}, {}});
            return it->second;
        };
        enqueue(FlowState{entry});
        for (size_t block_index = 0; block_index < blocks.size(); ++block_index) {
            auto state = blocks[block_index].state;
            const auto branch_target = [&](FlowState target) -> Label & {
                const size_t next = enqueue(target);
                blocks[block_index].successors.push_back(next);
                return blocks[next].label;
            };
            bind(blocks[block_index].label);
            for (;;) {
                if (!instructions_left) return false;
                --instructions_left;
                const uint32_t pc = state.pc++;
                const uint32_t word = shader.code[pc & 4095], op = word >> 26;
                const uint32_t count = word & 255, target = (word >> 10) & 4095;
                const bool uniform = (shader.b >> ((word >> 22) & 15)) & 1;
                if (op == 0x22) {
                    ret();
                    break;
                }
                if (op < 0x20 || op >= 0x2e) {
                    const auto ins = decode_arithmetic(word);
                    if (!arithmetic(ins, shader.swizzle[ins.descriptor])) return false;
                } else if (op >= 0x24 && op <= 0x26) {
                    if (op == 0x25) {
                        auto taken = state;
                        if (!taken.enter(target, target + count, state.pc)) return false;
                        jump_on_condition(word, branch_target(taken), true);
                    } else if (op == 0x24 || uniform) {
                        if (!state.enter(target, target + count, state.pc)) return false;
                    }
                } else if (op == 0x27 || op == 0x28) {
                    const uint32_t resume = target + count;
                    if (target < state.pc) return false;
                    if (op == 0x28) {
                        auto otherwise = state;
                        if (!otherwise.enter(target, resume, resume)) return false;
                        jump_on_condition(word, branch_target(otherwise), false);
                    }
                    const bool taken = op == 0x28 || uniform;
                    if (!state.enter(taken ? state.pc : target, taken ? target : resume, resume)) return false;
                } else if (op == 0x2c || op == 0x2d) {
                    if (target < state.pc) return false;
                    if (op == 0x2c) {
                        auto taken = state;
                        taken.pc = target;
                        jump_on_condition(word, branch_target(taken), true);
                    } else if (uniform != bool(count & 1)) {
                        state.pc = target;
                    }
                } else if (op != 0x21) {
                    return false;
                }
                state.resolve_returns();
                if (auto found = indices.find(state); found != indices.end()) {
                    blocks[block_index].successors.push_back(found->second);
                    b(blocks[found->second].label);
                    break;
                }
            }
        }
        // Reject cycles, as the x86 JIT does.
        std::vector<size_t> incoming(blocks.size());
        for (const auto &block : blocks)
            for (size_t next : block.successors) ++incoming[next];
        std::vector<size_t> ready;
        for (size_t i = 0; i < incoming.size(); ++i)
            if (!incoming[i]) ready.push_back(i);
        for (size_t i = 0; i < ready.size(); ++i)
            for (size_t next : blocks[ready[i]].successors)
                if (!--incoming[next]) ready.push_back(next);
        return ready.size() == blocks.size();
    }

    bool arithmetic(const ArithmeticInstruction &ins, uint32_t desc) {
        const uint32_t op = ins.word >> 26;
        const uint32_t mask = desc & 15;
        if (op == 0x2e || op == 0x2f) { // CMP
            const unsigned a = operand(0, ins.source[0], ins.address[0], desc >> 4);
            const unsigned b = operand(1, ins.source[1], ins.address[1], desc >> 13);
            compare_lane(9, a, b, (ins.word >> 24) & 7);
            dup_s(3, a, 1);
            dup_s(4, b, 1);
            compare_lane(13, 3, 4, (ins.word >> 21) & 7);
            orr_lsl(CONDITIONS, 9, 13, 1);
            return true;
        }
        if (op == 0x07) { // LIT, which also sets the condition flags
            const unsigned a = operand(0, ins.source[0], ins.address[0], desc >> 4);
            zero(5);
            fmax_bound(3, a, 5); // x
            dup_s(4, a, 1);      // y
            load_float(6, -127.9961f);
            fmax_bound(2, 4, 6);
            load_float(6, 127.9961f);
            fminnm_s(2, 2, 6);
            dup_s(4, a, 3); // w
            fmax_bound(6, 4, 5);
            fcmp_s(a, 5);
            cset(9, GE);
            fcmp_s(4, 5);
            cset(13, GE);
            orr_lsl(CONDITIONS, 9, 13, 1);
            if (!mask) return true;
            ins_s(3, 1, 2, 0); // z stays +0 from the scalar write
            ins_s(3, 3, 6, 0);
            store(ins, mask, 3);
            return true;
        }
        if (!mask) return true;
        const unsigned a = operand(0, ins.source[0], ins.address[0], desc >> 4);
        unsigned result = 0;
        switch (op) {
        case 0x0b: // FLR
            frintm4(0, a);
            break;
        case 0x05: // EX2
        case 0x06: // LG2
            call_lane0(op == 0x05 ? exp2_lane : log2_lane, a);
            dup4(0, 0, 0);
            break;
        case 0x0e: // RCP
            fdiv_s(0, ONES, a);
            dup4(0, 0, 0);
            break;
        case 0x0f: // RSQ
            fsqrt_s(3, a);
            fdiv_s(0, ONES, 3);
            dup4(0, 0, 0);
            break;
        case 0x12: { // MOVA
            mov_imm(16, 0x80000000u);
            mov_imm(17, 0x7fffffffu);
            auto address = [&](unsigned rd, unsigned lane) {
                // FCVTZS saturates and makes NaN 0; the interpreter wants INT32_MIN.
                fcvtzs_ws(9, lane);
                cmp(9, 17);
                csel(9, 16, 9, EQ);
                fcmp_s(lane, lane);
                csel(rd, 16, 9, VS);
            };
            if (mask & 8) {
                address(A0X, a);
                moved_address[0] = true;
            }
            if (mask & 4) {
                dup_s(3, a, 1);
                address(A0Y, 3);
                moved_address[1] = true;
            }
            return true;
        }
        case 0x13: // MOV
            result = a;
            break;
        default: {
            const unsigned b = operand(1, ins.source[1], ins.address[1], desc >> 13);
            switch (op) {
            case 0x00: fadd4(0, a, b); break;
            case 0x01:
            case 0x02:
            case 0x03:
            case 0x18: { // DP3, DP4, DPH
                // The interpreter's order: p2 + (p0 + p1), then w + sum.
                multiply(2, a, b);
                dup_s(3, 2, 1);
                fadd_s(4, 2, 3);
                dup_s(3, 2, 2);
                fadd_s(4, 3, 4);
                if (op != 0x01) {
                    dup_s(3, op == 0x02 ? 2 : b, 3);
                    fadd_s(4, 3, 4);
                }
                dup4(0, 4, 0);
                break;
            }
            case 0x04:
            case 0x19: // DST
                multiply(2, a, b);
                mov16(3, ONES);
                ins_s(3, 1, 2, 1);
                ins_s(3, 2, a, 2);
                ins_s(3, 3, b, 3);
                result = 3;
                break;
            case 0x08: multiply(0, a, b); break;
            case 0x09:
            case 0x1a: // SGE
                fcmge4(0, a, b);
                and16(0, 0, ONES);
                break;
            case 0x0a:
            case 0x1b: // SLT
                fcmgt4(0, b, a);
                and16(0, 0, ONES);
                break;
            case 0x0c: // MAX: a > b ? a : b, so a NaN gives b
                fcmgt4(3, a, b);
                bsl16(3, a, b);
                result = 3;
                break;
            case 0x0d: // MIN: a < b ? a : b
                fcmgt4(3, b, a);
                bsl16(3, a, b);
                result = 3;
                break;
            default: {
                if (op < 0x30) return false; // EX2, LG2 and unknown opcodes
                multiply(2, a, b);
                const unsigned c = operand(1, ins.source[2], ins.address[2], desc >> 22);
                fadd4(0, 2, c);
                break;
            }
            }
            break;
        }
        }
        store(ins, mask, result);
        return true;
    }

    // EX2 and LG2 call the same libm functions as the interpreter (std::exp2, std::log2 of lane x),
    // so they round the same. Everything live between instructions is caller-saved: the
    // temporaries v16-v31, v7, x0-x2, w10-w12 and the return address; x9 and x13-x17 are dead.
    static float exp2_lane(float x) { return std::exp2(x); }
    static float log2_lane(float x) { return std::log2(x); }
    void call_lane0(float (*fn)(float), unsigned source) {
        constexpr uint32_t frame = 352;
        dup_s(0, source, 0);
        sub_sp(frame);
        for (unsigned r = 16; r < 32; r += 2) stp_q(r, r + 1, 31, (r - 16) * 16);
        str_q(ONES, 31, 256);
        stp_x(0, 1, 31, 272);
        stp_x(2, A0X, 31, 288);
        stp_x(A0Y, CONDITIONS, 31, 304);
        stp_x(30, 9, 31, 320);
        mov_imm64(16, reinterpret_cast<uint64_t>(fn));
        blr(16);
        for (unsigned r = 16; r < 32; r += 2) ldp_q(r, r + 1, 31, (r - 16) * 16);
        ldr_q(ONES, 31, 256);
        ldp_x(0, 1, 31, 272);
        ldp_x(2, A0X, 31, 288);
        ldp_x(A0Y, CONDITIONS, 31, 304);
        ldp_x(30, 9, 31, 320);
        add_sp(frame);
    }

    void store(const ArithmeticInstruction &ins, uint32_t mask, unsigned value) {
        const unsigned index = ins.destination & 15;
        if (ins.destination < 16) {
            const uint32_t offset = index * 16;
            if (mask == 15) {
                str_q(value, OUTPUTS, offset);
                return;
            }
            // The merge register: no result lives in v5.
            ldr_q(5, OUTPUTS, offset);
            for (unsigned lane = 0; lane < 4; ++lane)
                if (mask & (8 >> lane)) ins_s(5, lane, value, lane);
            str_q(5, OUTPUTS, offset);
            return;
        }
        const unsigned t = temporary(index);
        if (mask == 15) {
            mov16(t, value);
        } else if (value != t) {
            if (!initialized[index]) zero(t);
            for (unsigned lane = 0; lane < 4; ++lane)
                if (mask & (8 >> lane)) ins_s(t, lane, value, lane);
        }
        initialized[index] = true;
    }
};

struct ShaderKey {
    uint32_t entry, booleans;
    std::array<uint32_t, 4> integers;
    bool operator==(const ShaderKey &) const = default;
};

struct ShaderKeyHash {
    size_t operator()(const ShaderKey &key) const {
        size_t hash = (size_t(key.entry) << 16) | key.booleans;
        for (auto integer : key.integers) hash = (hash ^ integer) * 0x9e3779b185ebca87ull;
        return hash;
    }
};

std::unique_ptr<CodeBlock> build(const ShaderSetup &shader, uint32_t entry, bool graph) {
    VertexEmitter emitter;
    if (!emitter.compile(shader, entry, graph)) return nullptr;
    auto block = std::make_unique<CodeBlock>();
    if (!block->load(emitter.code)) return nullptr;
    return block;
}

} // namespace

// With SM3DL_FPS, a line every 5 s: draws that used compiled code or fell back
// to the interpreter, and the programs compiled and the time it took.
struct JitStats {
    bool enabled = std::getenv("SM3DL_FPS") != nullptr;
    uint64_t compiled_draws = 0, interpreted_draws = 0, compiles = 0, declined = 0, revisions = 0;
    std::chrono::steady_clock::duration compiling{};
    std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();

    void count(bool compiled) {
        (compiled ? compiled_draws : interpreted_draws)++;
        const auto now = std::chrono::steady_clock::now();
        if (now - since < std::chrono::seconds(5)) return;
        const double seconds = std::chrono::duration<double>(now - since).count();
        LOG("jit: per second %.0f draws compiled, %.0f interpreted, %.1f programs compiled (%.1f declined) "
            "in %.2f ms, %.1f shader revisions",
            compiled_draws / seconds, interpreted_draws / seconds, compiles / seconds, declined / seconds,
            std::chrono::duration<double, std::milli>(compiling).count() / seconds, revisions / seconds);
        *this = JitStats{};
    }
};

// The game rewrites the shader code between draws hundreds of times a second,
// mostly switching between the same few programs. So the cache is keyed by the
// program's contents (code and swizzle words, compared in full), and a revision
// change only costs a hash and a compare.
struct Program {
    std::array<uint32_t, 4096> code;
    std::array<uint32_t, 128> swizzle;
    std::unordered_map<ShaderKey, std::unique_ptr<CodeBlock>, ShaderKeyHash> compiled;

    bool same(const ShaderSetup &shader) const {
        return std::memcmp(code.data(), shader.code, sizeof shader.code) == 0 &&
               std::memcmp(swizzle.data(), shader.swizzle, sizeof shader.swizzle) == 0;
    }
};

uint64_t program_hash(const ShaderSetup &shader) {
    uint64_t hash = 0x9e3779b97f4a7c15ull;
    auto mix = [&](const uint32_t *words, size_t count) {
        for (size_t i = 0; i + 1 < count; i += 2) {
            uint64_t pair;
            std::memcpy(&pair, words + i, 8);
            hash = (hash ^ pair) * 0xff51afd7ed558ccdull;
            hash ^= hash >> 32;
        }
    };
    mix(shader.code, 4096);
    mix(shader.swizzle, 128);
    return hash;
}

CompiledVertex find_compiled_shader(const ShaderSetup &shader, uint32_t entry, uint64_t revision) {
    static thread_local JitStats stats;
    const auto result = [&](CompiledVertex code) {
        if (stats.enabled) stats.count(code != nullptr);
        return code;
    };
    static thread_local uint64_t last_revision = 0;
    static thread_local Program *program = nullptr;
    static thread_local std::unordered_multimap<uint64_t, std::unique_ptr<Program>> programs;
    if (revision != last_revision || !program) {
        last_revision = revision;
        ++stats.revisions;
        const uint64_t hash = program_hash(shader);
        program = nullptr;
        for (auto [it, end] = programs.equal_range(hash); it != end; ++it) {
            if (it->second->same(shader)) {
                program = it->second.get();
                break;
            }
        }
        if (!program) {
            if (programs.size() >= 64) programs.clear();
            auto added = std::make_unique<Program>();
            std::memcpy(added->code.data(), shader.code, sizeof shader.code);
            std::memcpy(added->swizzle.data(), shader.swizzle, sizeof shader.swizzle);
            program = programs.emplace(hash, std::move(added))->second.get();
        }
    }
    ShaderKey key{entry, shader.b, {}};
    std::memcpy(key.integers.data(), shader.i, sizeof(shader.i));
    auto &cache = program->compiled;
    if (auto it = cache.find(key); it != cache.end()) return result(it->second ? it->second->entry() : nullptr);
    if (cache.size() >= 64) cache.clear();
    auto &compiled = cache[key];
    const auto start = std::chrono::steady_clock::now();
    compiled = build(shader, entry, false);
    if (!compiled) compiled = build(shader, entry, true);
    stats.compiling += std::chrono::steady_clock::now() - start;
    ++(compiled ? stats.compiles : stats.declined);
    return result(compiled ? compiled->entry() : nullptr);
}

} // namespace pica

#endif
