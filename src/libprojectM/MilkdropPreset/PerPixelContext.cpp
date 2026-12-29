#include "PerPixelContext.hpp"

#include "MilkdropPresetExceptions.hpp"
#include "PerFrameContext.hpp"

#include <Logging.hpp>
#include <cmath>
#ifdef PROJECTM_NEON_PAIR
#include "PerPixelWarp.hpp"
#include <arm_neon.h>
#include <unordered_map>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#endif
#include <vector>
#include <unordered_set>
extern "C" {
#include <projectm-eval/TreeFunctions.h>
}

#define REG_VAR(var) \
    var = projectm_eval_context_register_variable(perPixelCodeContext, #var);

namespace libprojectM {
namespace MilkdropPreset {

// The bundled evaluator owns all nodes and variables until the code handle
// is destroyed. Only lower pure RHS expressions and simple assignments.
// Keep statement order and a distinct rounded result for every operation.
struct PerPixelContext::Arithmetic
{
    using Node = prjm_eval_exptreenode_t;
    using F = PRJM_EVAL_F;
    enum Op { Add, Sub, Mul, Div, Above, Below, Equal, Min, Max, Neg, Sin, Cos, Abs, Copy, Sqrt, Square, Atan, Select };
    bool extended{false};
    struct Instruction
    {
        Op op;
        F* dst;
        const F* a;
        const F* b;
        const F* alternative{};
    };
    std::vector<Instruction> code;

    const F* Expression(Node* n, unsigned depth, F* target = nullptr)
    {
        if (!n || depth > 64 || code.size() >= 4096) return nullptr;
        auto fn = n->func;
        if (fn == prjm_eval_func_var) return n->var;
        if (fn == prjm_eval_func_const) return &n->value;
        Op op;
        if (fn == prjm_eval_func_add) op = Add;
        else if (fn == prjm_eval_func_sub) op = Sub;
        else if (fn == prjm_eval_func_mul) op = Mul;
        else if (fn == prjm_eval_func_div) op = Div;
        else if (fn == prjm_eval_func_above) op = Above;
        else if (fn == prjm_eval_func_below) op = Below;
        else if (fn == prjm_eval_func_equal) op = Equal;
        else if (fn == prjm_eval_func_neg) op = Neg;
        else if (fn == prjm_eval_func_sin) op = Sin;
        else if (fn == prjm_eval_func_cos) op = Cos;
        else if (fn == prjm_eval_func_abs) op = Abs;
        else if (!extended) return nullptr;
        else if (fn == prjm_eval_func_sqrt) op = Sqrt;
        else if (fn == prjm_eval_func_sqr) op = Square;
        else if (fn == prjm_eval_func_atan) op = Atan;
        else if (fn == prjm_eval_func_min) op = Min;
        else if (fn == prjm_eval_func_max) op = Max;
        else if (fn == prjm_eval_func_if) op = Select;
        else return nullptr;

        auto* a = Expression(n->args[0], depth + 1);
        if (!a) return nullptr;
        auto* b = (op <= Max || op == Select) ? Expression(n->args[1], depth + 1) : a;
        if (!b) return nullptr;
        F* dst = target ? target : &n->value;
        // Only pure expressions can reach this point. Both arms must
        // compile without assignments, random calls or buffer accesses.
        const F* alternative = nullptr;
        if (op == Select)
        {
            alternative = Expression(n->args[2], depth + 1);
            if (!alternative) return nullptr;
        }
        code.push_back({op, dst, a, b, alternative});
        return dst;
    }

    bool Statement(Node* n)
    {
        if (!n || n->func != prjm_eval_func_set ||
            n->args[0]->func != prjm_eval_func_var) return false;
        F* dst = n->args[0]->var;
        const F* value = Expression(n->args[1], 0, dst);
        if (!value) return false;
        if (value != dst) code.push_back({Copy, dst, value, value});
        return true;
    }

    bool Compile(projectm_eval_code* handle)
    {
        auto* root = reinterpret_cast<prjm_eval_program_t*>(handle)->program;
        if (!root) return false;
        if (root->func != prjm_eval_func_execute_list) return Statement(root);
        for (auto* item = root->list; item; item = item->next)
        {
            if (!Statement(item->expr)) return false;
        }
        return !code.empty();
    }

    std::vector<Instruction> frameCode;

    void SplitFrameCode(const PerPixelContext& p)
    {
        // These slots are reset inside the vertex loop. Never move their
        // reads or writes, even if the frame supplies the same initial value.
        std::unordered_set<const F*> varying{
            p.x, p.y, p.rad, p.ang, p.zoom, p.zoomexp, p.rot, p.warp,
            p.cx, p.cy, p.dx, p.dy, p.sx, p.sy};
        // Include aliases by address. A read before (or during) assignment
        // can see the previous vertex's result. Multiple writers must also
        // stay in order, even if one expression is constant.
        std::unordered_set<const F*> seen;
        for (const auto& i : code)
        {
            seen.insert(i.a);
            seen.insert(i.b);
            if (i.alternative) seen.insert(i.alternative);
            if (!seen.insert(i.dst).second) varying.insert(i.dst);
        }

        // Remaining destinations are single assignments before first use.
        // Propagate dependencies in program order, keeping both lists stable.
        size_t count = 0;
        for (const auto& i : code)
        {
            if (varying.count(i.a) || varying.count(i.b) || varying.count(i.alternative))
                varying.insert(i.dst);
            if (varying.count(i.dst)) code[count++] = i;
            else frameCode.push_back(i);
        }
        code.resize(count);
    }

#ifdef PROJECTM_NEON_PAIR
    // Slots 0..3 are coordinates, 4..13 are reset from the frame for
    // each pair. Other slots are read-only broadcasts or local writes.
    using V = float64x2_t;
    struct PairInstruction { Op op; unsigned dst, a, b, alt; };
    std::vector<PairInstruction> pairs;
    std::vector<V> slots;
    std::vector<std::pair<unsigned, const F*>> broadcasts;
    V initial[10];

    void CompilePairs(const PerPixelContext& p)
    {
        if (code.empty()) return;
        std::unordered_set<const F*> written;
        for (const auto& i : code) written.insert(i.dst);
        std::unordered_map<const F*, unsigned> ids;
        auto slot = [&](const F* ptr) {
            return ids.emplace(ptr, static_cast<unsigned>(ids.size())).first->second;
        };
        for (auto ptr : {p.x, p.y, p.rad, p.ang, p.zoom, p.zoomexp, p.rot, p.warp,
                         p.cx, p.cy, p.dx, p.dy, p.sx, p.sy})
            slot(ptr);
        if (ids.size() != 14) return;
        for (const auto& i : code)
        {
            // An uninitialized read of a destination can depend on the
            // last vertex. Detect aliases by address, including both arms.
            for (auto src : {i.a, i.b, i.alternative})
            {
                if (!src || ids.count(src)) continue;
                if (written.count(src))
                {
                    pairs.clear();
                    return;
                }
                broadcasts.emplace_back(slot(src), src);
            }
            pairs.push_back({i.op, slot(i.dst), slot(i.a), slot(i.b),
                             i.alternative ? slot(i.alternative) : 0});
        }
        slots.resize(ids.size());
    }

    void RunPair()
    {
        const auto zero = vdupq_n_f64(0);
        const auto one = vdupq_n_f64(1);
        const auto epsilon = vdupq_n_f64(0.00001);
        auto* values = slots.data();
        for (const auto& i : pairs)
        {
            const auto a = values[i.a];
            const auto b = values[i.b];
            auto& dst = values[i.dst];
            switch (i.op)
            {
                case Add: dst = vaddq_f64(a, b); break;
                case Sub: dst = vsubq_f64(a, b); break;
                case Mul: dst = vmulq_f64(a, b); break;
                case Div: {
                    const auto small = vcltq_f64(vabsq_f64(b), epsilon);
                    dst = vbslq_f64(small, zero, vdivq_f64(a, vbslq_f64(small, one, b)));
                    break;
                }
                case Above: dst = vbslq_f64(vcgtq_f64(a, b), one, zero); break;
                case Below: dst = vbslq_f64(vcltq_f64(a, b), one, zero); break;
                case Equal: dst = vbslq_f64(vcltq_f64(vabdq_f64(a, b), epsilon), one, zero); break;
                case Min: dst = vbslq_f64(vcltq_f64(a, b), a, b); break;
                case Max: dst = vbslq_f64(vcgtq_f64(a, b), a, b); break;
                case Neg: dst = vnegq_f64(a); break;
                case Abs: dst = vabsq_f64(a); break;
                case Sqrt: dst = vsqrtq_f64(vabsq_f64(a)); break;
                case Square: dst = vmulq_f64(a, a); break;
                case Select: dst = vbslq_f64(vceqq_f64(a, zero), values[i.alt], b); break;
                case Copy: dst = a; break;
                // Preserve the same libm rounding as the scalar evaluator.
                case Sin: dst = V{std::sin(a[0]), std::sin(a[1])}; break;
                case Cos: dst = V{std::cos(a[0]), std::cos(a[1])}; break;
                case Atan: dst = V{std::atan(a[0]), std::atan(a[1])}; break;
            }
        }
    }
#endif

    static void Execute(const std::vector<Instruction>& code)
    {
        constexpr F epsilon = static_cast<F>(0.00001);
        for (const auto& i : code)
        {
            const F a = *i.a;
            const F b = *i.b;
            switch (i.op)
            {
                case Add: *i.dst = a + b; break;
                case Sub: *i.dst = a - b; break;
                case Mul: *i.dst = a * b; break;
                case Div: *i.dst = std::abs(b) < epsilon ? 0 : a / b; break;
                case Above: *i.dst = a > b; break;
                case Below: *i.dst = a < b; break;
                case Equal: *i.dst = std::abs(a - b) < epsilon; break;
                case Neg: *i.dst = -a; break;
                case Sin: *i.dst = std::sin(static_cast<double>(a)); break;
                case Cos: *i.dst = std::cos(static_cast<double>(a)); break;
                case Abs: *i.dst = std::abs(a); break;
                // Match the bundled evaluator, including negative sqrt
                // operands and the second operand on min/max ties.
                case Sqrt: *i.dst = std::sqrt(std::abs(static_cast<double>(a))); break;
                case Square: *i.dst = a * a; break;
                case Atan: *i.dst = std::atan(static_cast<double>(a)); break;
                case Min: *i.dst = a < b ? a : b; break;
                case Max: *i.dst = a > b ? a : b; break;
                case Select: *i.dst = a != 0 ? b : *i.alternative; break;
                case Copy: *i.dst = a; break;
            }
        }
    }
};

PerPixelContext::PerPixelContext(projectm_eval_mem_buffer gmegabuf, PRJM_EVAL_F (*globalRegisters)[100])
    : perPixelCodeContext(projectm_eval_context_create(gmegabuf, globalRegisters))
{
}

PerPixelContext::~PerPixelContext()
{
    if (perPixelCodeHandle != nullptr)
    {
        projectm_eval_code_destroy(perPixelCodeHandle);
    }

    if (perPixelCodeContext != nullptr)
    {
        projectm_eval_context_destroy(perPixelCodeContext);
    }
}

void PerPixelContext::RegisterBuiltinVariables()
{
    projectm_eval_context_reset_variables(perPixelCodeContext);

    REG_VAR(zoom);
    REG_VAR(zoomexp);
    REG_VAR(rot);
    REG_VAR(warp);
    REG_VAR(cx);
    REG_VAR(cy);
    REG_VAR(dx);
    REG_VAR(dy);
    REG_VAR(sx);
    REG_VAR(sy);
    REG_VAR(time);
    REG_VAR(fps);
    REG_VAR(bass);
    REG_VAR(mid);
    REG_VAR(treb);
    REG_VAR(bass_att);
    REG_VAR(mid_att);
    REG_VAR(treb_att);
    REG_VAR(frame);
    REG_VAR(x);
    REG_VAR(y);
    REG_VAR(rad);
    REG_VAR(ang);
    for (int q = 0; q < QVarCount; q++)
    {
        std::string qvar = "q" + std::to_string(q + 1);
        q_vars[q] = projectm_eval_context_register_variable(perPixelCodeContext, qvar.c_str());
    }
    REG_VAR(progress);
    REG_VAR(meshx);
    REG_VAR(meshy);
    REG_VAR(pixelsx);
    REG_VAR(pixelsy);
    REG_VAR(aspectx);
    REG_VAR(aspecty);
}

void PerPixelContext::LoadStateReadOnlyVariables(PresetState& state, PerFrameContext& perFrameState)
{
    *time = static_cast<PRJM_EVAL_F>(*perFrameState.time);
    *fps = static_cast<PRJM_EVAL_F>(*perFrameState.fps);
    *frame = static_cast<PRJM_EVAL_F>(*perFrameState.frame);
    *progress = static_cast<PRJM_EVAL_F>(*perFrameState.progress);
    *bass = static_cast<PRJM_EVAL_F>(*perFrameState.bass);
    *mid = static_cast<PRJM_EVAL_F>(*perFrameState.mid);
    *treb = static_cast<PRJM_EVAL_F>(*perFrameState.treb);
    *bass_att = static_cast<PRJM_EVAL_F>(*perFrameState.bass_att);
    *mid_att = static_cast<PRJM_EVAL_F>(*perFrameState.mid_att);
    *treb_att = static_cast<PRJM_EVAL_F>(*perFrameState.treb_att);
    *meshx = static_cast<PRJM_EVAL_F>(state.renderContext.perPixelMeshX);
    *meshy = static_cast<PRJM_EVAL_F>(state.renderContext.perPixelMeshY);
    *pixelsx = static_cast<PRJM_EVAL_F>(state.renderContext.viewportSizeX);
    *pixelsy = static_cast<PRJM_EVAL_F>(state.renderContext.viewportSizeY);
    *aspectx = static_cast<PRJM_EVAL_F>(state.renderContext.aspectX);
    *aspecty = static_cast<PRJM_EVAL_F>(state.renderContext.aspectY);
}

void PerPixelContext::LoadPerFrameQVariables(PresetState& state, PerFrameContext& perFrameState)
{
    for (int q = 0; q < QVarCount; q++)
    {
        state.frameQVariables[q] = *perFrameState.q_vars[q];
        *q_vars[q] = *perFrameState.q_vars[q];
    }
}

void PerPixelContext::CompilePerPixelCode(const EquationCode& perPixelCode, bool accelerate, bool invariants, bool extended, bool neon)
{
    (void)neon;
    m_arithmetic.reset();
    if (perPixelCode.Empty())
    {
        return;
    }

    perPixelCodeHandle = projectm_eval_code_compile(perPixelCodeContext, perPixelCode.Code().c_str());
    if (perPixelCodeHandle == nullptr)
    {
        std::string error;
        int line;
        int col;
        auto* errmsg = projectm_eval_get_error(perPixelCodeContext, &line, &col);
        if (errmsg)
        {
            error = "[PerPixelContext] Could not compile per-pixel code: ";
            error += errmsg;
            error += perPixelCode.FormatPresetLocation(line, col);
        }
        else
        {
            error = "[PerPixelContext] Could not compile per-pixel code.";
        }
        LOG_DEBUG("[PerPixelContext] Failed per-pixel code:\n" + perPixelCode.Code());
        // Like Milkdrop, only this code block is disabled, the preset is still used.
        LOG_WARN(error);
        return;
    }
    if (accelerate)
    {
        auto arithmetic = std::make_unique<Arithmetic>();
        arithmetic->extended = extended;
        if (arithmetic->Compile(perPixelCodeHandle))
        {
            if (invariants) arithmetic->SplitFrameCode(*this);
#ifdef PROJECTM_NEON_PAIR
            if (neon) arithmetic->CompilePairs(*this);
#endif
            m_arithmetic = std::move(arithmetic);
        }
    }
}

#ifdef PROJECTM_NEON_PAIR
bool PerPixelContext::BeginPairs(const PerFrameContext& frameContext)
{
    if (!m_arithmetic || m_arithmetic->pairs.empty()) return false;
    auto& program = *m_arithmetic;
    for (auto [index, src] : program.broadcasts) program.slots[index] = vdupq_n_f64(*src);
    int i = 0;
    for (auto src : {frameContext.zoom, frameContext.zoomexp, frameContext.rot, frameContext.warp, frameContext.cx, frameContext.cy,
                     frameContext.dx, frameContext.dy, frameContext.sx, frameContext.sy})
        program.initial[i++] = vdupq_n_f64(*src);
    return true;
}

void PerPixelContext::ExecutePair(const float input[2][4], WarpVertexParameters output[2])
{
    auto& program = *m_arithmetic;
    auto* v = program.slots.data();
    for (int i = 0; i < 4; ++i) v[i] = Arithmetic::V{double(input[0][i]), double(input[1][i])};
    std::copy_n(program.initial, 10, v + 4);
    program.RunPair();
#ifdef PROJECTM_VERIFY_NEON
    static thread_local bool reported = false;
    if (!reported)
    {
        std::fputs("NEON pair executed\n", stderr);
        reported = true;
    }
#endif
    for (int lane = 0; lane < 2; ++lane)
    {
        output[lane] = {float(v[4][lane]), float(v[5][lane]), float(v[6][lane]), float(v[7][lane]),
                        float(v[8][lane]), float(v[9][lane]), float(v[10][lane]), float(v[11][lane]),
                        float(v[12][lane]), float(v[13][lane])};
#ifdef PROJECTM_VERIFY_NEON
        // Test builds compare every destination before narrowing to float.
        int k = 0;
        for (auto dst : {x, y, rad, ang}) { *dst = input[lane][k++]; }
        k = 0;
        for (auto dst : {zoom, zoomexp, rot, warp, cx, cy, dx, dy, sx, sy})
            *dst = program.initial[k++][lane];
        Arithmetic::Execute(program.code);
        for (size_t j = 0; j < program.code.size(); ++j)
        {
            const double result = v[program.pairs[j].dst][lane];
            if (std::memcmp(&result, program.code[j].dst, sizeof(result))) std::abort();
        }
#endif
    }
}
#endif

void PerPixelContext::BeginMesh()
{
    if (m_arithmetic) Arithmetic::Execute(m_arithmetic->frameCode);
}

void PerPixelContext::ExecutePerPixelCode()
{
    if (m_arithmetic) Arithmetic::Execute(m_arithmetic->code);
    else if (perPixelCodeHandle != nullptr)
    {
        projectm_eval_code_execute(perPixelCodeHandle);
    }
}

} // namespace MilkdropPreset
} // namespace libprojectM
