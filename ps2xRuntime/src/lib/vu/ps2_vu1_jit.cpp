// VU microprogram recompiler (x86-64, AVX2).
//
// The interpreter models every pipeline at run time. Here the same timing is resolved while translating: a unit is
// explored as a graph of (pc, pipeline state) blocks, so stalls, the visible MAC/CLIP flag instance and the cycle a
// Q/P result lands on are all known statically. VF, VI, ACC and memory writes interlock on the hardware and can be
// committed at once.
//
// STATUS is kept as a list of updates, status = (status & and) | or, applied in order when something reads it.
//
// Approximation: XGKICK captures a whole packet instead of shifting it out over guest cycles.
// MAC underflow/overflow bits are not produced by this experimental backend.
#if defined(_WIN32) && !defined(NOMINMAX)
#define NOMINMAX
#endif

#include "ps2_vu1_jit.h"
#include "ps2_vu1_detail.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/ps2_memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <tuple>
#include <limits>
#include <memory>
#include <new>
#include <vector>

#if defined(PS2X_ENABLE_VU_JIT) && defined(__x86_64__) && defined(__GNUC__)
#include <immintrin.h>
#include <cpuid.h>
#define XBYAK_NO_OP_NAMES
#include "../../../third_party/xbyak/xbyak.h"

namespace
{
    using namespace Xbyak;

    constexpr uint8_t kMaxLat = 0xFFu;
    constexpr uint32_t kLocalSlots = 512u;

    struct GifBatch
    {
        static constexpr size_t kMaxBytes = 1024u * 1024u;
        std::vector<uint8_t> data;
        std::vector<uint32_t> packetSizes;
        bool failed = false;

        void reset()
        {
            data.clear();
            packetSizes.clear();
            failed = false;
        }
    };

    struct alignas(32) JitCtx
    {
        float spill[4];
        uint32_t pendMac[8];
        uint32_t pendClip[8];
        uint32_t macLocal[kLocalSlots];
        uint32_t clipLocal[kLocalSlots];
        uint32_t pendStat[8][2];
        uint32_t statLocal[kLocalSlots][2];
        uint32_t pendDi;
        uint32_t workClip;
        float pendQ;
        float pendP[4];
        int32_t viBackup;
        int32_t cond[2];
        uint32_t kickAddress;
        int32_t budget;
        uint32_t branchPc;
        uint32_t exitKind;
        VU1Interpreter *vu;
        GifBatch *gif;
    };
    enum ExitKind : uint32_t { ExitEnd = 0, ExitJump = 1, ExitBudget = 2 };

    struct alignas(32) Pool
    {
        uint32_t maxPos[4], maxNeg[4], sign[4], absm[4], exponent[4], guard[4], clipMin[4], vf0[4], one[4], two31[4];
        float itof[4][4], ftoi[4][4];
        uint32_t statLanes[16][4]; // [lanes]: the sign bits that count, a byte for each
        uint32_t statBits[16];     // what the status flags gain: bit 0 no zero, 1 no negative, 2 and 3 the same for the product
    };
    Pool g_pool = []
    {
        Pool p{};
        for (int i = 0; i < 4; ++i)
        {
            p.maxPos[i] = 0x7F7FFFFFu; p.maxNeg[i] = 0xFF7FFFFFu; p.sign[i] = 0x80000000u; p.absm[i] = 0x7FFFFFFFu;
            p.exponent[i] = 0x7F800000u; p.guard[i] = 0xFFFFFF80u; p.clipMin[i] = 0x007FFFFFu; p.vf0[i] = i == 3 ? 0x3F800000u : 0u;
            p.one[i] = 0x3F800000u; p.two31[i] = 0x4F000000u;
            const float s[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
            for (int k = 0; k < 4; ++k) { p.itof[k][i] = 1.0f / s[k]; p.ftoi[k][i] = s[k]; }
            for (uint32_t lanes = 0; lanes < 16u; ++lanes)
                for (uint32_t c = 0; c < 4u; ++c)
                    if (lanes & (1u << c)) p.statLanes[lanes][i] |= 0x80u << (c * 8u);
        }
        for (uint32_t none = 0; none < 16u; ++none)
        {
            const uint32_t result = ~none & 3u, product = (~none >> 2) & 3u;
            p.statBits[none] = result | ((result | product) << 6);
        }
        return p;
    }();

    // What is still in flight, in cycles after the next pair's earliest issue.
    struct PipeState
    {
        std::array<std::array<uint8_t, 4>, 32> vf;
        std::array<uint8_t, 16> vi;
        uint8_t q, efu;
        std::array<uint8_t, 2> p;
        uint8_t mac, clip, stat; // bit r: an instance lands r cycles from now (1..4)
        uint8_t backup;    // VI register whose previous value is in viBackup
        uint8_t ebit;
        uint32_t forced;   // target + 1 of a branch taken in the previous delay slot: one pair runs first
        bool operator<(const PipeState &o) const
        {
            return std::tie(vf, vi, q, efu, p, mac, clip, stat, backup, ebit, forced) <
                   std::tie(o.vf, o.vi, o.q, o.efu, o.p, o.mac, o.clip, o.stat, o.backup, o.ebit, o.forced);
        }
    };
    using BlockKey = std::pair<uint32_t, PipeState>;

    uint8_t rev4(uint8_t d) { return static_cast<uint8_t>(((d & 1) << 3) | ((d & 2) << 1) | ((d & 4) >> 1) | ((d & 8) >> 3)); }
    uint8_t laneBit(uint32_t c) { return static_cast<uint8_t>(1u << (3u - c)); }

    struct Fn { using type = void (__attribute__((sysv_abi)) *)(VU1State *, JitCtx *, uint8_t *, const Pool *); };
}

struct VuUnit
{
    Fn::type fn = nullptr;
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> ranges; // code it was made from
    // Runs that ended properly, for a program entered here. A program that has proved itself runs without the
    // copy of its state and data that lets the interpreter start over.
    static constexpr uint32_t kProven = 32u;
    uint32_t goodRuns = 0;
    bool unreliable = false;
    bool matches(const uint8_t *code, uint32_t codeSize) const
    {
        for (const auto &[offset, bytes] : ranges)
            if (offset > codeSize || bytes.size() > codeSize - offset ||
                std::memcmp(code + offset, bytes.data(), bytes.size()) != 0)
                return false;
        return true;
    }
};

struct VuJitAccess
{
    using VU = VU1Interpreter;
    using Pair = VU::DecodedInstructionPair;
    using Usage = VU::InstructionUsage;

    // MinGW cannot emit exception tables for a sysv_abi function, so the handlers live in a normal one.
    __attribute__((noinline)) static void kickPacket(JitCtx *ctx, uint32_t vi) noexcept
    {
        VU &vu = *ctx->vu;
        GifBatch &batch = *ctx->gif;
        const uint8_t *mem = vu.m_activeVuData;
        const uint32_t size = vu.m_activeVuDataSize;
        if (vu.m_unit != VU::Unit::VU1 || batch.failed)
            return;

        const uint32_t start = ((vi & 0xFFFFu) * 16u) % size;
        uint32_t total = 0u;
        for (;;)
        {
            uint64_t tag;
            std::memcpy(&tag, mem + ((start + total) % size), sizeof(tag));
            const uint64_t nloop = tag & 0x7FFFu;
            const uint32_t format = static_cast<uint32_t>((tag >> 58) & 3u);
            uint32_t nreg = static_cast<uint32_t>((tag >> 60) & 0xFu);
            if (!nreg)
                nreg = 16u;
            const uint64_t body = format == 0u ? nloop * nreg * 16u :
                                  format == 1u ? ((nloop * nreg + 1u) & ~1ull) * 8u : nloop * 16u;
            if (total + 16u + body > 0x10000u)
            {
                batch.failed = true;
                return;
            }
            total += 16u + static_cast<uint32_t>(body);
            if ((tag >> 15) & 1u)
                break;
        }

        const size_t offset = batch.data.size();
        if (total > GifBatch::kMaxBytes - offset)
        {
            batch.failed = true;
            return;
        }

        // Do not submit from generated code. A later fallback must be able to retry without duplicate PATH1 traffic.
        try
        {
            batch.data.resize(offset + total);
            batch.packetSizes.push_back(total);
        }
        catch (...)
        {
            batch.failed = true;
            return;
        }
        for (uint32_t copied = 0; copied < total;)
        {
            const uint32_t source = (start + copied) % size;
            const uint32_t length = std::min(total - copied, size - source);
            std::memcpy(batch.data.data() + offset + copied, mem + source, length);
            copied += length;
        }
    }

    static __attribute__((sysv_abi)) void kick(JitCtx *ctx, uint32_t vi) noexcept { kickPacket(ctx, vi); }

    // EFU and random-number instructions: rare, so the interpreter does them. Returns the EFU result bits.
    static __attribute__((sysv_abi)) uint32_t slowLower(JitCtx *ctx, uint32_t instr)
    {
        VU &vu = *ctx->vu;
        vu.m_efu = {};
        vu.execLower(instr, vu.m_activeVuData, vu.m_activeVuDataSize, *vu.m_activeGs, vu.m_activeMemory, 0u);
        vu.m_state.vf[0][0] = vu.m_state.vf[0][1] = vu.m_state.vf[0][2] = 0.0f;
        vu.m_state.vf[0][3] = 1.0f;
        uint32_t bits = 0u;
        if (vu.m_efu[0].valid)
            std::memcpy(&bits, &vu.m_efu[0].value, 4);
        vu.m_efu = {};
        vu.m_efuResourceReady = 0u;
        return bits;
    }

    static bool upperSetsMac(uint32_t u)
    {
        if (DEST(u) == 0u) return false;
        const uint32_t op = u & 0x3Fu;
        const uint32_t k = op >= 0x3Cu ? ((u & 3u) | ((u >> 4) & 0x7Cu)) : op;
        if (op >= 0x3Cu && k >= 0x10u && k <= 0x17u) return false;
        return k <= 0x0Fu || (k >= 0x18u && k <= 0x1Cu) || k == 0x1Eu || (k >= 0x20u && k <= 0x2Au) || (k >= 0x2Cu && k <= 0x2Eu);
    }

    struct Step
    {
        uint32_t pc;
        const Pair *d;
        uint32_t issue;
        bool qCommit = false;
        uint8_t pCommit = 0;
        int macLoc = -1;  // reader: -1 state, 0..7 pending slot, 8+ local
        int clipLoc = -1;
        std::vector<int> statDue; // updates to apply before this pair
        bool needMac = false;
        bool saveBackup = false;
        bool useBackupS = false, useBackupT = false;
        bool second = false; // branch in a branch delay slot
    };
    struct Node
    {
        uint32_t pc;
        PipeState in;
        Label label;
    };

    struct Compiler : CodeGenerator
    {
        VU &vu;
        const uint8_t *code;
        uint32_t codeSize, dataSize, pcMask;
        std::map<uint32_t, Pair> pairs;
        std::map<BlockKey, Node *> index;
        std::vector<std::unique_ptr<Node>> nodes;
        std::map<uint32_t, uint32_t> variants;
        bool hasMacReader = false;
        bool hasStatus = false;
        const char *why = nullptr;

        // register use: rbx state, r12 ctx, r13 VU data, r14 pool; xmm0 upper result, xmm1-7 scratch, xmm8-15 VF cache
        int cacheReg[8];
        uint32_t cacheUse[8];
        uint32_t useClock = 0;
        uint8_t clean[32];

        Compiler(VU &v, const uint8_t *c, uint32_t cs, uint32_t ds, void *buf, size_t size)
            : CodeGenerator(size, buf), vu(v), code(c), codeSize(cs), dataSize(ds), pcMask(v.microAddressMask()) {}

        static constexpr size_t oVf(uint32_t r, uint32_t c = 0) { return offsetof(VU1State, vf) + r * 16u + c * 4u; }
        static constexpr size_t oVi(uint32_t r) { return offsetof(VU1State, vi) + r * 4u; }
        Address st(size_t o) { return ptr[rbx + o]; }
        Address st32(size_t o) { return dword[rbx + o]; }
        Address cx32(size_t o) { return dword[r12 + o]; }
        Address pool(const void *p) { return ptr[r14 + (reinterpret_cast<const uint8_t *>(p) - reinterpret_cast<const uint8_t *>(&g_pool))]; }

        const Pair *pair(uint32_t pc)
        {
            if (pc + 8u > codeSize) { why = "PC outside micro memory"; return nullptr; }
            auto it = pairs.find(pc);
            if (it == pairs.end())
                it = pairs.emplace(pc, vu.decodeInstructionPair(code, pc)).first;
            return &it->second;
        }

        static bool isBranch(const Pair &d) { return !d.iBit && d.lowerUsage.pipeline == VU::PipelineBranch; }
        static uint32_t hi(const Pair &d) { return d.iBit ? 0xFFu : (d.lower >> 25) & 0x7Fu; }
        static bool isNop(uint32_t l) { return l == 0u || l == 0x8000033Cu; }
        static uint32_t special(const Pair &d)
        {
            if (hi(d) != 0x40u || isNop(d.lower) || (d.lower & 0x3Fu) < 0x3Cu) return 0u;
            return (d.lower & 3u) | ((d.lower >> 4) & 0x7Cu);
        }

        // ---- timing-free scan: finds what the unit contains
        bool scan(uint32_t entry)
        {
            std::vector<uint32_t> todo{entry};
            std::map<uint32_t, bool> seen;
            while (!todo.empty())
            {
                uint32_t pc = todo.back();
                todo.pop_back();
                while (!seen[pc])
                {
                    seen[pc] = true;
                    const Pair *d = pair(pc);
                    if (!d) return false;
                    if (d->upperUsage.reserved || d->lowerUsage.reserved) { why = "reserved instruction"; return false; }
                    const uint32_t h = hi(*d);
                    if (!isNop(d->lower))
                    {
                        if (h >= 0x14u && h <= 0x17u) hasStatus = true;
                        if (h == 0x18u || h == 0x1Au || h == 0x1Bu) hasMacReader = true;
                    }
                    const uint32_t next = (pc + 8u >= codeSize) ? 0u : pc + 8u;
                    if (isBranch(*d))
                    {
                        const Pair *slot = pair(next);
                        if (!slot) return false;
                        if (isBranch(*slot))
                        {
                            const uint32_t sh = hi(*slot);
                            if (h == 0x24u || h == 0x25u || sh == 0x21u || sh == 0x24u || sh == 0x25u) { why = "unsupported branch delay slot"; return false; }
                            todo.push_back((next + 8u + IMM11(slot->lower) * 8) & pcMask);
                        }
                        const uint32_t target = (pc + 8u + IMM11(d->lower) * 8) & pcMask;
                        if (h == 0x20u || h == 0x21u) { seen.emplace(next, false); todo.push_back(target); scanSlot(next); break; }
                        if (h == 0x24u || h == 0x25u) { scanSlot(next); break; }
                        todo.push_back(target);
                    }
                    if (d->eBit)
                    {
                        const Pair *slot = pair(next);
                        if (!slot) return false;
                        if (isBranch(*slot)) { why = "branch at program end"; return false; }
                        scanSlot(next);
                        break;
                    }
                    pc = next;
                }
            }
            return why == nullptr;
        }
        void scanSlot(uint32_t pc)
        {
            const Pair *d = pair(pc);
            if (!d) return;
            if (d->upperUsage.reserved || d->lowerUsage.reserved) why = "reserved instruction";
            const uint32_t h = hi(*d);
            if (isNop(d->lower)) return;
            if (h >= 0x14u && h <= 0x17u) hasStatus = true;
            if (h == 0x18u || h == 0x1Au || h == 0x1Bu) hasMacReader = true;
        }

        Node *node(uint32_t pc, PipeState s)
        {
            auto it = index.find({pc, s});
            if (it != index.end()) return it->second;
            if (++variants[pc] > 6u)
            {
                // Too many timings for one address: keep what changes results, forget the stall history.
                s.vf = {};
                s.vi = {};
                it = index.find({pc, s});
                if (it != index.end()) return it->second;
            }
            nodes.push_back(std::make_unique<Node>());
            Node *n = nodes.back().get();
            n->pc = pc;
            n->in = s;
            index[{pc, s}] = n;
            return n;
        }

        bool compile(uint32_t entry)
        {
            if (!scan(entry)) return false;
            push(rbx); push(rbp); push(r12); push(r13); push(r14); // 5 pushes + return address: rsp is 16-aligned
            mov(rbx, rdi); mov(r12, rsi); mov(r13, rdx); mov(r14, rcx);
            PipeState s{};
            node(entry, s);
            for (size_t i = 0; i < nodes.size(); ++i)
            {
                if (nodes.size() > 6000u) { why = "too many blocks"; return false; }
                if (getSize() + 65536u > maxSize_) { why = "generated code exceeds its size limit"; return false; }
                if (!block(nodes[i].get())) return false;
            }
            ready();
            return true;
        }

        void epilogue(uint32_t kind)
        {
            mov(cx32(offsetof(JitCtx, exitKind)), kind);
            pop(r14); pop(r13); pop(r12); pop(rbp); pop(rbx);
            ret();
        }

        // ---- VF cache (write-through)
        void cacheClear() { for (int &r : cacheReg) r = -1; }
        int cacheFind(uint32_t reg)
        {
            for (int i = 0; i < 8; ++i)
                if (cacheReg[i] == static_cast<int>(reg)) { cacheUse[i] = ++useClock; return i; }
            return -1;
        }
        int cacheSlot(uint32_t reg)
        {
            int i = cacheFind(reg);
            if (i >= 0) return i;
            int best = 0;
            for (i = 0; i < 8; ++i)
            {
                if (cacheReg[i] < 0) { best = i; break; }
                if (cacheUse[i] < cacheUse[best]) best = i;
            }
            cacheReg[best] = static_cast<int>(reg);
            cacheUse[best] = ++useClock;
            return best;
        }
        Xmm vfRaw(uint32_t reg)
        {
            int i = cacheFind(reg);
            if (i >= 0) return Xmm(8 + i);
            i = cacheSlot(reg);
            if (reg == 0u) vmovaps(Xmm(8 + i), pool(g_pool.vf0));
            else vmovups(Xmm(8 + i), st(oVf(reg)));
            return Xmm(8 + i);
        }
        // exponent 0xFF counts as the largest finite value; denormals are handled by DAZ
        Xmm vfNorm(uint32_t reg, uint8_t lanes, const Xmm &tmp, bool flush = false)
        {
            const Xmm r = vfRaw(reg);
            if (reg == 0u || (clean[reg] & lanes) == lanes) return r;
            vpminsd(tmp, r, pool(g_pool.maxPos));
            vpminud(tmp, tmp, pool(g_pool.maxNeg));
            if (flush) vmulps(tmp, tmp, pool(g_pool.one));
            return tmp;
        }
        void vfWrite(uint32_t reg, const Xmm &src, uint8_t dest, bool isClean)
        {
            if (reg == 0u || dest == 0u) return;
            if (dest == 0xFu)
            {
                const Xmm c(8 + cacheSlot(reg));
                vmovaps(c, src);
                vmovups(st(oVf(reg)), c);
            }
            else
            {
                const Xmm c = vfRaw(reg);
                vblendps(c, c, src, rev4(dest));
                vmovups(st(oVf(reg)), c);
            }
            clean[reg] = isClean ? static_cast<uint8_t>(clean[reg] | dest) : static_cast<uint8_t>(clean[reg] & ~dest);
        }

        // PS2 adder: of the smaller operand only the bits down to one below the larger one's last count, and none at all
        // from 25 places on. Clobbers xmm4-7.
        void ps2Add(const Xmm &dst, const Xmm &a, const Xmm &b)
        {
            const Xmm d(4), mask(5), small(6), t(7);
            vpand(d, a, pool(g_pool.exponent));
            vpand(t, b, pool(g_pool.exponent));
            vpsubd(d, d, t);
            vpsrad(d, d, 23);
            vblendvps(small, b, a, d); // where the difference is negative
            vblendvps(t, a, b, d);
            vpabsd(d, d);
            vmovdqa(mask, pool(g_pool.guard));
            vpsllvd(mask, mask, d);
            vpsrad(mask, mask, 8);
            vandps(small, small, mask);
            vaddps(dst, t, small);
        }

        // Leaves the result in xmm0 and returns the target: -1 none, 0..31 VF, 32 ACC
        int upper(const Step &s, bool &isClean)
        {
            const uint32_t u = s.d->upper;
            const uint32_t op = u & 0x3Fu;
            const bool acc = op >= 0x3Cu;
            const uint32_t k = acc ? ((u & 3u) | ((u >> 4) & 0x7Cu)) : op;
            const uint32_t fs = FS(u), ft = FT(u), fd = FD(u);
            const uint8_t dest = DEST(u);
            const Xmm r(0);
            isClean = true;
            if (acc && (k == 0x2Fu || k == 0x30u)) return -1;
            if (acc && k == 0x1Fu)
            {
                const Xmm a = vfRaw(fs), b = vfRaw(ft);
                vpshufd(xmm1, b, 0xFF);
                vpand(xmm1, xmm1, pool(g_pool.absm));
                vpmaxsd(xmm1, xmm1, pool(g_pool.clipMin));
                vpcmpgtd(xmm2, a, xmm1);
                vpxor(xmm3, a, pool(g_pool.sign));
                vpcmpgtd(xmm3, xmm3, xmm1);
                vpunpckldq(xmm4, xmm2, xmm3);
                vpunpckhdq(xmm5, xmm2, xmm3);
                vmovmskps(eax, xmm4);
                vmovmskps(ecx, xmm5);
                and_(ecx, 3);
                shl(ecx, 4);
                or_(eax, ecx);
                mov(ecx, cx32(offsetof(JitCtx, workClip)));
                shl(ecx, 6);
                or_(eax, ecx);
                and_(eax, 0xFFFFFF);
                mov(cx32(offsetof(JitCtx, workClip)), eax);
                return -2; // clip instance made
            }
            if (acc && k >= 0x10u && k <= 0x13u)
            {
                vcvtdq2ps(r, vfRaw(fs));
                if (k != 0x10u) vmulps(r, r, pool(g_pool.itof[k & 3u]));
                return static_cast<int>(ft);
            }
            if (acc && k >= 0x14u && k <= 0x17u)
            {
                Xmm a = vfNorm(fs, dest, xmm1);
                if (k != 0x14u) { vmulps(xmm1, a, pool(g_pool.ftoi[k & 3u])); a = xmm1; }
                vcvttps2dq(r, a);
                vcmpps(xmm2, a, pool(g_pool.two31), 13);
                vpxor(r, r, xmm2);
                isClean = false;
                return static_cast<int>(ft);
            }
            if (acc && k == 0x1Du)
            {
                vandps(r, vfNorm(fs, dest, xmm1, true), pool(g_pool.absm));
                return static_cast<int>(ft);
            }

            const bool minmax = !acc && ((k >= 0x10u && k <= 0x17u) || k == 0x1Du || k == 0x1Fu || k == 0x2Bu || k == 0x2Fu);
            const bool outer = k == 0x2Eu;
            Xmm a = vfNorm(fs, outer ? 0xEu : dest, xmm1, minmax);
            Xmm b(2);
            if (k <= 0x1Bu)
            {
                const Xmm t = vfNorm(ft, laneBit(k & 3u), xmm2, minmax);
                vshufps(xmm2, t, t, static_cast<uint8_t>((k & 3u) * 0x55u));
            }
            else if (k >= 0x28u)
                b = vfNorm(ft, outer ? 0xEu : dest, xmm2, minmax);
            else
            {
                const bool useQ = k == 0x1Cu || k == 0x20u || k == 0x21u || k == 0x24u || k == 0x25u;
                vbroadcastss(xmm2, st32(useQ ? offsetof(VU1State, q) : offsetof(VU1State, i)));
            }
            if (minmax)
            {
                const bool isMax = k <= 0x13u || k == 0x1Du || k == 0x2Bu;
                if (isMax) vmaxps(r, a, b); else vminps(r, a, b);
                return static_cast<int>(fd);
            }
            if (outer)
            {
                vshufps(xmm1, a, a, 0xC9);  // y z x w
                vshufps(xmm2, b, b, 0xD2);  // z x y w
                vmulps(xmm1, xmm1, xmm2);
                if (acc) { vxorps(xmm2, xmm2, xmm2); vblendps(r, xmm1, xmm2, 8); }
                else
                {
                    if (hasStatus) vmovaps(ptr[r12 + offsetof(JitCtx, spill)], xmm1);
                    vxorps(xmm1, xmm1, pool(g_pool.sign));
                    vmovups(xmm3, st(offsetof(VU1State, acc)));
                    ps2Add(r, xmm3, xmm1);
                    vxorps(xmm2, xmm2, xmm2);
                    vblendps(r, r, xmm2, 8);
                }
                return acc ? 32 : static_cast<int>(fd);
            }
            enum { Add, Sub, Madd, Msub, Mul } kind;
            if (k <= 0x03u || k == 0x20u || k == 0x22u || k == 0x28u) kind = Add;
            else if (k <= 0x07u || k == 0x24u || k == 0x26u || k == 0x2Cu) kind = Sub;
            else if (k <= 0x0Bu || k == 0x21u || k == 0x23u || k == 0x29u) kind = Madd;
            else if (k <= 0x0Fu || k == 0x25u || k == 0x27u || k == 0x2Du) kind = Msub;
            else kind = Mul;
            switch (kind)
            {
            case Mul: vmulps(r, a, b); break;
            case Add: ps2Add(r, a, b); break;
            case Sub: vxorps(xmm2, b, pool(g_pool.sign)); ps2Add(r, a, xmm2); break;
            case Madd:
            case Msub:
                vmulps(xmm2, a, b);
                if (hasStatus) vmovaps(ptr[r12 + offsetof(JitCtx, spill)], xmm2);
                if (kind == Msub) vxorps(xmm2, xmm2, pool(g_pool.sign));
                vmovups(xmm3, st(offsetof(VU1State, acc)));
                ps2Add(r, xmm3, xmm2);
                break;
            }
            return acc ? 32 : static_cast<int>(fd);
        }

        void macFlags(uint8_t dest, size_t where)
        {
            vshufps(xmm1, xmm0, xmm0, 0x1B);
            vmovmskps(ecx, xmm1);
            vxorps(xmm2, xmm2, xmm2);
            vcmpeqps(xmm1, xmm1, xmm2);
            vmovmskps(eax, xmm1);
            and_(ecx, dest);
            and_(eax, dest);
            shl(ecx, 4);
            or_(eax, ecx);
            mov(cx32(where), eax);
        }

        static size_t statAt(int loc) { return loc < 8 ? offsetof(JitCtx, pendStat) + loc * 8u : offsetof(JitCtx, statLocal) + (loc - 8) * 8u; }
        // xmm0 result, xmm3 product when there is one; "and" word 0xFF0, "or" word from the Z and S flags
        void statusFlags(uint8_t dest, bool product, size_t where)
        {
            // Four classes, a dword of lane signs for each: zero and negative, of the result and of the product.
            vxorps(xmm2, xmm2, xmm2);
            vcmpeqps(xmm1, xmm0, xmm2);
            vpackssdw(xmm1, xmm1, xmm0);
            if (product)
            {
                vmovaps(xmm3, ptr[r12 + offsetof(JitCtx, spill)]);
                vcmpeqps(xmm4, xmm3, xmm2);
                vpackssdw(xmm4, xmm4, xmm3);
                vpacksswb(xmm1, xmm1, xmm4);
            }
            else
                vpacksswb(xmm1, xmm1, xmm1);
            vpand(xmm1, xmm1, pool(g_pool.statLanes[rev4(dest)]));
            vpcmpeqd(xmm1, xmm1, xmm2);
            vmovmskps(eax, xmm1);
            mov(eax, ptr[r14 + rax * 4 + static_cast<uint32_t>(offsetof(Pool, statBits))]);
            mov(cx32(where), 0xFF0u);
            mov(cx32(where + 4u), eax);
        }
        void statApply(int loc)
        {
            mov(eax, st32(offsetof(VU1State, status)));
            and_(eax, cx32(statAt(loc)));
            or_(eax, cx32(statAt(loc) + 4u));
            mov(st32(offsetof(VU1State, status)), eax);
        }

        static size_t macAt(int loc) { return loc < 8 ? offsetof(JitCtx, pendMac) + loc * 4u : offsetof(JitCtx, macLocal) + (loc - 8) * 4u; }
        static size_t clipAt(int loc) { return loc < 8 ? offsetof(JitCtx, pendClip) + loc * 4u : offsetof(JitCtx, clipLocal) + (loc - 8) * 4u; }

        void viLoad(const Reg32 &r, uint32_t reg) { if (reg) mov(r, st32(oVi(reg))); else xor_(r, r); }
        void viStore(uint32_t reg, const Reg32 &r) { if (reg) mov(st32(oVi(reg)), r); }
        void address(uint32_t reg, int32_t imm)
        {
            const uint32_t mask = (dataSize - 1u) & ~0xFu;
            if (!reg) { mov(eax, (static_cast<uint32_t>(imm) * 16u) & mask); return; }
            mov(eax, st32(oVi(reg)));
            if (imm) add(eax, imm);
            shl(eax, 4);
            and_(eax, mask);
        }
        void loadVf(uint32_t reg, uint8_t dest)
        {
            if (!reg || !dest) return;
            vmovups(xmm1, ptr[r13 + rax]);
            vfWrite(reg, xmm1, dest, false);
        }
        void storeVf(uint32_t reg, uint8_t dest)
        {
            if (!dest) return;
            const Xmm r = vfRaw(reg);
            if (dest == 0xFu) { vmovups(ptr[r13 + rax], r); return; }
            vmovups(xmm1, ptr[r13 + rax]);
            vblendps(xmm1, xmm1, r, rev4(dest));
            vmovups(ptr[r13 + rax], xmm1);
        }
        void storeVi(uint32_t reg, uint8_t dest)
        {
            if (reg) movzx(ecx, word[rbx + oVi(reg)]); else xor_(ecx, ecx);
            for (uint32_t c = 0; c < 4u; ++c)
                if (dest & laneBit(c)) mov(dword[r13 + rax + c * 4u], ecx);
        }
        void loadVi(uint32_t reg, uint8_t dest)
        {
            const uint32_t c = (dest & 8u) ? 0u : (dest & 4u) ? 1u : (dest & 2u) ? 2u : 3u;
            if (!reg) return;
            movsx(ecx, word[r13 + rax + c * 4u]);
            viStore(reg, ecx);
        }
        void scalar(const Xmm &dst, uint32_t reg, uint32_t comp)
        {
            const Xmm r = vfNorm(reg, laneBit(comp), dst);
            vshufps(dst, r, r, static_cast<uint8_t>(comp * 0x55u));
        }
        void negativeDi(const Xmm &v)
        {
            vxorps(xmm3, xmm3, xmm3);
            vcmpltss(xmm3, v, xmm3);
            vmovd(eax, xmm3);
            and_(eax, 0x10);
            mov(cx32(offsetof(JitCtx, pendDi)), eax);
        }
        void commitQ()
        {
            mov(eax, cx32(offsetof(JitCtx, pendQ)));
            mov(st32(offsetof(VU1State, q)), eax);
            if (!hasStatus) return;
            mov(eax, st32(offsetof(VU1State, status)));
            and_(eax, 0xFCF);
            mov(ecx, cx32(offsetof(JitCtx, pendDi)));
            or_(eax, ecx);
            shl(ecx, 6);
            or_(eax, ecx);
            mov(st32(offsetof(VU1State, status)), eax);
        }
        void setcVi(uint32_t reg, bool equal)
        {
            // flags are set by the caller
            if (equal) sete(al); else setne(al);
            movzx(eax, al);
            viStore(reg, eax);
        }

        void callOut(const void *fn, uint32_t arg, bool argInEcx, bool keepUpper)
        {
            if (keepUpper) vmovaps(ptr[r12 + offsetof(JitCtx, spill)], xmm0);
            mov(rdi, r12);
            if (argInEcx) mov(esi, ecx); else mov(esi, arg);
            mov(rax, reinterpret_cast<uint64_t>(fn));
            call(rax);
            if (keepUpper) vmovaps(xmm0, ptr[r12 + offsetof(JitCtx, spill)]);
            cacheClear();
        }

        // returns true when it queued a clip instance
        bool lower(const Step &s, bool keepUpper, int pSlot)
        {
            const Pair &d = *s.d;
            const uint32_t l = d.lower;
            if (d.iBit)
            {
                float f;
                std::memcpy(&f, &l, 4);
                f = vu.normalizeOperand(f);
                uint32_t bits;
                std::memcpy(&bits, &f, 4);
                mov(st32(offsetof(VU1State, i)), bits);
                return false;
            }
            if (isNop(l)) return false;
            const uint32_t h = hi(d);
            const uint32_t vt = FT(l), vs = FS(l), it = VIT(l), is = VIS(l), id = VID(l);
            const uint8_t dest = DEST(l);
            const bool noVf = d.suppressedLowerVf != 0u;
            const auto condPrep = [&](uint32_t reg, bool backup, const Reg32 &r)
            {
                if (backup) mov(r, cx32(offsetof(JitCtx, viBackup))); else viLoad(r, reg);
            };
            switch (h)
            {
            case 0x00: address(is, IMM11(l)); if (!noVf) loadVf(vt, dest); return false;
            case 0x01: address(it, IMM11(l)); storeVf(vs, dest); return false;
            case 0x04: address(is, IMM11(l)); loadVi(it, dest); return false;
            case 0x05: address(is, IMM11(l)); storeVi(it, dest); return false;
            case 0x08:
            case 0x09:
            {
                const int32_t imm = static_cast<int16_t>(static_cast<int16_t>(l & 0x7FFu) | ((l >> 10) & 0x7800u));
                viLoad(eax, is);
                if (h == 0x08u) add(eax, imm); else sub(eax, imm);
                movsx(eax, ax);
                viStore(it, eax);
                return false;
            }
            case 0x10:
            case 0x12:
            case 0x13:
            {
                if (s.clipLoc < 0) mov(eax, st32(offsetof(VU1State, clip))); else mov(eax, cx32(clipAt(s.clipLoc)));
                const uint32_t imm = l & 0xFFFFFFu;
                if (h == 0x10u) { and_(eax, 0xFFFFFF); cmp(eax, imm); setcVi(1, true); }
                else if (h == 0x12u) { test(eax, imm); setcVi(1, false); }
                else { or_(eax, imm); cmp(eax, 0xFFFFFF); setcVi(1, true); }
                return false;
            }
            case 0x11:
                mov(cx32(offsetof(JitCtx, workClip)), l & 0xFFFFFFu);
                return true;
            case 0x15:
                return false; // queued by block()
            case 0x14:
            case 0x16:
            case 0x17:
            {
                const uint32_t imm = (((l >> 21) & 1u) << 11) | (l & 0x7FFu);
                mov(eax, st32(offsetof(VU1State, status)));
                and_(eax, 0xFFF);
                if (h == 0x14u) { cmp(eax, imm); setcVi(it, true); }
                else { if (h == 0x16u) and_(eax, imm); else or_(eax, imm); viStore(it, eax); }
                return false;
            }
            case 0x18:
            case 0x1A:
            case 0x1B:
                if (s.macLoc < 0) mov(eax, st32(offsetof(VU1State, mac))); else mov(eax, cx32(macAt(s.macLoc)));
                if (is) movzx(ecx, word[rbx + oVi(is)]); else xor_(ecx, ecx);
                if (h == 0x18u) { and_(eax, 0xFFFF); cmp(eax, ecx); setcVi(it, true); }
                else { if (h == 0x1Au) and_(eax, ecx); else or_(eax, ecx); movsx(eax, ax); viStore(it, eax); }
                return false;
            case 0x1C:
                if (s.clipLoc < 0) mov(eax, st32(offsetof(VU1State, clip))); else mov(eax, cx32(clipAt(s.clipLoc)));
                and_(eax, 0xFFF);
                viStore(it, eax);
                return false;
            case 0x20:
                if (s.second) mov(cx32(offsetof(JitCtx, cond) + 4u), 1);
                return false;
            case 0x21:
                if (it) mov(st32(oVi(it)), (s.pc + 16u) / 8u);
                return false;
            case 0x24:
            case 0x25:
                if (is) movzx(eax, word[rbx + oVi(is)]); else xor_(eax, eax);
                shl(eax, 3);
                and_(eax, pcMask);
                mov(cx32(offsetof(JitCtx, branchPc)), eax);
                if (h == 0x25u && it) mov(st32(oVi(it)), (s.pc + 16u) / 8u);
                return false;
            case 0x28:
            case 0x29:
                condPrep(is, s.useBackupS, eax);
                condPrep(it, s.useBackupT, ecx);
                cmp(ax, cx);
                if (h == 0x28u) sete(al); else setne(al);
                movzx(eax, al);
                mov(cx32(offsetof(JitCtx, cond) + (s.second ? 4u : 0u)), eax);
                return false;
            case 0x2C:
            case 0x2D:
            case 0x2E:
            case 0x2F:
                condPrep(is, s.useBackupS, eax);
                test(ax, ax);
                if (h == 0x2Cu) setl(al); else if (h == 0x2Du) setg(al); else if (h == 0x2Eu) setle(al); else setge(al);
                movzx(eax, al);
                mov(cx32(offsetof(JitCtx, cond) + (s.second ? 4u : 0u)), eax);
                return false;
            default: break;
            }
            if (h != 0x40u)
            {
                why = "lower opcode has no native implementation";
                return false;
            }
            switch (l & 0x3Fu)
            {
            case 0x30: viLoad(eax, is); viLoad(ecx, it); add(eax, ecx); movsx(eax, ax); viStore(id, eax); return false;
            case 0x31: viLoad(eax, is); viLoad(ecx, it); sub(eax, ecx); movsx(eax, ax); viStore(id, eax); return false;
            case 0x32:
                viLoad(eax, is);
                add(eax, static_cast<int32_t>((l >> 6) << 27) >> 27);
                movsx(eax, ax);
                viStore(it, eax);
                return false;
            case 0x34: viLoad(eax, is); viLoad(ecx, it); and_(eax, ecx); viStore(id, eax); return false;
            case 0x35: viLoad(eax, is); viLoad(ecx, it); or_(eax, ecx); viStore(id, eax); return false;
            default: break;
            }
            const uint32_t k = (l & 3u) | ((l >> 4) & 0x7Cu);
            const uint32_t fsf = (l >> 21) & 3u, ftf = (l >> 23) & 3u;
            const auto bump = [&](uint32_t reg, int32_t by)
            {
                if (!reg) return;
                mov(ecx, st32(oVi(reg)));
                add(ecx, by);
                movsx(ecx, cx);
                mov(st32(oVi(reg)), ecx);
            };
            switch (k)
            {
            case 0x30:
                if (noVf || !vt || !dest) return false;
                { const Xmm r = vfRaw(vs); vmovaps(xmm1, r); const uint8_t c = vs ? clean[vs] : 0xFu; vfWrite(vt, xmm1, dest, (c & dest) == dest); }
                return false;
            case 0x31:
                if (noVf || !vt || !dest) return false;
                { const Xmm r = vfRaw(vs); vshufps(xmm1, r, r, 0x39); vfWrite(vt, xmm1, dest, vs == 0u || clean[vs] == 0xFu); }
                return false;
            case 0x34: address(is, 0); if (!noVf) loadVf(vt, dest); bump(is, 1); return false;
            case 0x35: address(it, 0); storeVf(vs, dest); bump(it, 1); return false;
            case 0x36: bump(is, -1); address(is, 0); if (!noVf) loadVf(vt, dest); return false;
            case 0x37: bump(it, -1); address(it, 0); storeVf(vs, dest); return false;
            case 0x38:
            {
                scalar(xmm1, vs, fsf);
                scalar(xmm2, vt, ftf);
                Label zero, done;
                vxorps(xmm3, xmm3, xmm3);
                if (hasStatus) mov(cx32(offsetof(JitCtx, pendDi)), 0);
                vucomiss(xmm2, xmm3);
                je(zero);
                vdivss(xmm1, xmm1, xmm2);
                jmp(done);
                L(zero);
                if (hasStatus) { vucomiss(xmm1, xmm3); mov(eax, 0x20); mov(ecx, 0x10); cmove(eax, ecx); mov(cx32(offsetof(JitCtx, pendDi)), eax); }
                vxorps(xmm1, xmm1, xmm2);
                vandps(xmm1, xmm1, pool(g_pool.sign));
                vorps(xmm1, xmm1, pool(g_pool.maxPos));
                L(done);
                vmovss(cx32(offsetof(JitCtx, pendQ)), xmm1);
                return false;
            }
            case 0x39:
                scalar(xmm1, vt, ftf);
                if (hasStatus) negativeDi(xmm1);
                vandps(xmm1, xmm1, pool(g_pool.absm));
                vsqrtss(xmm1, xmm1, xmm1);
                vmovss(cx32(offsetof(JitCtx, pendQ)), xmm1);
                return false;
            case 0x3A:
            {
                scalar(xmm1, vs, fsf);
                scalar(xmm2, vt, ftf);
                if (hasStatus) negativeDi(xmm2);
                vandps(xmm2, xmm2, pool(g_pool.absm));
                vsqrtss(xmm2, xmm2, xmm2);
                Label zero, done;
                vxorps(xmm3, xmm3, xmm3);
                vucomiss(xmm2, xmm3);
                je(zero);
                vdivss(xmm1, xmm1, xmm2);
                jmp(done);
                L(zero);
                if (hasStatus) { vucomiss(xmm1, xmm3); mov(eax, 0x20); mov(ecx, 0x10); cmove(eax, ecx); mov(cx32(offsetof(JitCtx, pendDi)), eax); }
                vandps(xmm1, xmm1, pool(g_pool.sign));
                vorps(xmm1, xmm1, pool(g_pool.maxPos));
                L(done);
                vmovss(cx32(offsetof(JitCtx, pendQ)), xmm1);
                return false;
            }
            case 0x3B: return false;
            case 0x3C:
                if (!it) return false;
                if (vs) movsx(eax, word[rbx + oVf(vs, fsf)]); else xor_(eax, eax); // vf0.w = 0x3F800000: low half is 0
                viStore(it, eax);
                return false;
            case 0x3D:
                if (noVf) return false;
                if (is) movsx(eax, word[rbx + oVi(is)]); else xor_(eax, eax);
                vmovd(xmm1, eax);
                vpshufd(xmm1, xmm1, 0);
                vfWrite(vt, xmm1, dest, false);
                return false;
            case 0x3E: address(is, 0); loadVi(it, dest); return false;
            case 0x3F: address(is, 0); storeVi(it, dest); return false;
            case 0x64:
                if (noVf) return false;
                vbroadcastss(xmm1, st32(offsetof(VU1State, p)));
                vfWrite(vt, xmm1, dest, true);
                return false;
            case 0x68:
            case 0x69:
                mov(eax, st32(k == 0x68u ? offsetof(VU1State, top) : offsetof(VU1State, itop)));
                and_(eax, 0x3FF);
                viStore(it, eax);
                return false;
            case 0x6C:
                // sent after the next pair: programs store the last qword of the packet right after XGKICK
                viLoad(ecx, is);
                mov(cx32(offsetof(JitCtx, kickAddress)), ecx);
                return false;
            case 0x7B: return false;
            default:
                // Only these helpers are known to leave work in JIT-owned state or in the EFU result slot.
                if (!((k >= 0x40u && k <= 0x43u && (!noVf || k >= 0x42u)) ||
                      (d.lowerUsage.pipeline == VU::PipelineEfu && !d.lowerUsage.waitP)))
                {
                    why = "lower special opcode has no native implementation";
                    return false;
                }
                callOut(reinterpret_cast<const void *>(&slowLower), l, false, keepUpper);
                if (vt) clean[vt] = 0u;
                if (k >= 0x70u) mov(cx32(offsetof(JitCtx, pendP) + pSlot * 4u), eax);
                return false;
            }
        }

        bool block(Node *n)
        {
            // ---- plan
            std::vector<Step> steps;
            uint32_t vfR[32][4], viR[16];
            for (int r = 0; r < 32; ++r) for (int c = 0; c < 4; ++c) vfR[r][c] = n->in.vf[r][c];
            for (int r = 0; r < 16; ++r) viR[r] = n->in.vi[r];
            uint32_t qAt = n->in.q, efuAt = n->in.efu;
            std::vector<uint32_t> pAt;
            for (uint8_t p : n->in.p) if (p) pAt.push_back(p);
            struct Inst { uint32_t at; int loc; int step; };
            std::vector<Inst> macs, clips, stats;
            for (int r = 1; r <= 4; ++r)
            {
                if (n->in.mac & (1u << r)) macs.push_back({static_cast<uint32_t>(r), r, -1});
                if (n->in.stat & (1u << r)) stats.push_back({static_cast<uint32_t>(r), r, -1});
                if (n->in.clip & (1u << r)) clips.push_back({static_cast<uint32_t>(r), r, -1});
            }
            uint32_t t = 0, pc = n->pc;
            uint8_t backup = n->in.backup;
            bool ending = n->in.ebit != 0u;
            int branchStep = -1;
            enum { Fall, Branch, Cond, Jump, End, Forced } out = Fall;
            uint32_t nextLocal = 8;
            for (;;)
            {
                const Pair *d = pair(pc);
                if (!d) return false;
                Step s;
                s.pc = pc;
                s.d = d;
                uint32_t at = t;
                for (const Usage *u : {&d->upperUsage, &d->lowerUsage})
                {
                    for (uint32_t i = 0; i < u->vfReadCount; ++i)
                        for (uint32_t c = 0; c < 4u; ++c)
                            if (u->vfRead[i].lanes & laneBit(c)) at = std::max(at, vfR[u->vfRead[i].reg][c]);
                    for (uint32_t r = 1; r < 16u; ++r)
                        if (u->viRead & (1u << r)) at = std::max(at, viR[r]);
                }
                const Usage &lo = d->lowerUsage;
                if ((lo.pipeline == VU::PipelineFdiv || lo.waitQ) && qAt) at = std::max(at, qAt);
                if (lo.pipeline == VU::PipelineEfu) at = std::max(at, efuAt);
                if (lo.waitP) for (uint32_t p : pAt) at = std::max(at, p);
                s.issue = at;
                if (qAt && qAt <= at) { s.qCommit = true; qAt = 0; }
                while (!pAt.empty() && pAt.front() <= at) { ++s.pCommit; pAt.erase(pAt.begin()); }

                while (!stats.empty() && stats.front().at <= at) { s.statDue.push_back(stats.front().loc); stats.erase(stats.begin()); }
                const uint32_t h = isNop(d->lower) ? 0xFFu : hi(*d);
                const auto visible = [&](const std::vector<Inst> &v)
                {
                    int best = -1;
                    for (size_t i = 0; i < v.size(); ++i) if (v[i].at <= at) best = static_cast<int>(i);
                    return best;
                };
                if (h == 0x18u || h == 0x1Au || h == 0x1Bu)
                {
                    const int i = visible(macs);
                    if (i >= 0) { s.macLoc = macs[i].loc; if (macs[i].step >= 0) steps[macs[i].step].needMac = true; }
                }
                if (h == 0x10u || h == 0x12u || h == 0x13u || h == 0x1Cu)
                {
                    const int i = visible(clips);
                    if (i >= 0) s.clipLoc = clips[i].loc;
                }
                if (h >= 0x28u && h <= 0x2Fu && backup)
                {
                    s.useBackupS = backup == VIS(d->lower);
                    s.useBackupT = h <= 0x29u && backup == VIT(d->lower);
                }
                backup = 0;

                const auto mark = [&](const Usage &u, bool skip)
                {
                    const uint32_t lat = u.vfLatency ? u.vfLatency : u.latency;
                    if (!skip && u.vfWrite.reg)
                        for (uint32_t c = 0; c < 4u; ++c)
                            if (u.vfWrite.lanes & laneBit(c)) vfR[u.vfWrite.reg][c] = at + lat;
                };
                mark(lo, d->suppressedLowerVf != 0u && d->suppressedLowerVf == lo.vfWrite.reg);
                mark(d->upperUsage, false);
                for (uint32_t r = 1; r < 16u; ++r)
                    if (lo.viWrite & (1u << r))
                    {
                        viR[r] = at + (lo.viLatency ? lo.viLatency : lo.latency);
                        if (lo.delaysNextBranchRead) backup = static_cast<uint8_t>(r);
                    }
                if (lo.pipeline == VU::PipelineFdiv && !lo.waitQ) qAt = at + lo.latency;
                if (lo.pipeline == VU::PipelineEfu && !lo.waitP) { pAt.push_back(at + lo.latency); efuAt = at + lo.latency - 1u; }
                if (pAt.size() > 2u) { why = "too many pending EFU results"; return false; }

                const int idx = static_cast<int>(steps.size());
                if (upperSetsMac(d->upper)) macs.push_back({at + 4u, static_cast<int>(nextLocal), idx});
                if (d->upperUsage.writesClip || lo.writesClip) clips.push_back({at + 4u, static_cast<int>(nextLocal), idx});
                if (hasStatus && (upperSetsMac(d->upper) || h == 0x15u)) stats.push_back({at + 4u, static_cast<int>(nextLocal), idx});
                ++nextLocal;
                s.saveBackup = backup != 0u;
                s.second = branchStep >= 0 && isBranch(*d);
                steps.push_back(s);
                t = at + 1u;
                const uint32_t next = (pc + 8u >= codeSize) ? 0u : pc + 8u;
                pc = next;

                if (branchStep >= 0 && idx == branchStep + 1)
                {
                    const uint32_t bh = hi(*steps[branchStep].d);
                    out = (bh == 0x20u || bh == 0x21u) ? Branch : (bh == 0x24u || bh == 0x25u) ? Jump : Cond;
                    if (s.second && (ending || d->eBit)) { why = "nested branch at program end"; return false; }
                    if (ending) { why = out == Branch || out == Cond ? nullptr : "jump at program end"; if (why) return false; }
                    break;
                }
                if (ending) { out = End; break; }
                if (n->in.forced)
                {
                    if (isBranch(*d) || d->eBit) { why = "unsupported nested branch"; return false; }
                    out = Forced;
                    break;
                }
                if (d->eBit) ending = true;
                if (isBranch(*d)) branchStep = idx;
                if (branchStep < 0 && !ending && steps.size() >= kLocalSlots - 16u) break;
            }
            // E bit in the delay slot: one more pair runs at the target
            const bool lastHasE = steps.back().d->eBit;
            const bool programEnds = out == End || (branchStep >= 0 && ending && steps[branchStep].d->eBit);
            if (ending && !programEnds) { why = "unexpected E-bit sequence"; return false; }
            const bool leaves = programEnds || out == Jump;

            // flag instances that matter past this block
            int lastMac = -1, lastClip = -1;
            for (size_t i = 0; i < macs.size(); ++i) if (leaves || macs[i].at <= t) lastMac = static_cast<int>(i);
            for (size_t i = 0; i < clips.size(); ++i) if (leaves || clips[i].at <= t) lastClip = static_cast<int>(i);
            const bool keepMac = hasMacReader || leaves;
            if (keepMac)
                for (size_t i = 0; i < macs.size(); ++i)
                    if (macs[i].step >= 0 && (static_cast<int>(i) == lastMac || (!leaves && macs[i].at > t)))
                        steps[macs[i].step].needMac = true;

            // Check the budget before this block changes any guest state.
            L(n->label);
            Label hasBudget;
            sub(cx32(offsetof(JitCtx, budget)), t);
            jns(hasBudget, T_NEAR);
            mov(st32(offsetof(VU1State, pc)), n->pc);
            epilogue(ExitBudget);
            L(hasBudget);
            cacheClear();
            std::memset(clean, 0, sizeof(clean));
            std::memset(cacheUse, 0, sizeof(cacheUse));
            int pCount = 0;
            for (uint8_t p : n->in.p) pCount += p != 0u;
            const auto commitP = [&](int count)
            {
                for (int i = 0; i < count; ++i)
                {
                    mov(eax, cx32(offsetof(JitCtx, pendP)));
                    mov(st32(offsetof(VU1State, p)), eax);
                    if (--pCount > 0) { mov(eax, cx32(offsetof(JitCtx, pendP) + 4u)); mov(cx32(offsetof(JitCtx, pendP)), eax); }
                }
            };
            bool kickPending = false;
            const auto sendKick = [&]()
            {
                kickPending = false;
                mov(ecx, cx32(offsetof(JitCtx, kickAddress)));
                callOut(reinterpret_cast<const void *>(&kick), 0u, true, false);
            };
            for (size_t i = 0; i < steps.size(); ++i)
            {
                const Step &s = steps[i];
                const Pair &d = *s.d;
                const bool kicks = !d.iBit && d.lowerUsage.pipeline == VU::PipelineXgkick;
                const bool kickNow = kickPending;
                if (kickNow && kicks) sendKick();
                for (int loc : s.statDue) statApply(loc);
                if (s.qCommit) commitQ();
                if (s.pCommit) commitP(s.pCommit);
                bool isClean = true;
                const int target = upper(s, isClean);
                const uint8_t dest = DEST(d.upper);
                if (hasStatus && !d.iBit && hi(d) == 0x15u && !isNop(d.lower))
                {
                    const uint32_t imm = (((d.lower >> 21) & 1u) << 11) | (d.lower & 0x7FFu);
                    mov(cx32(statAt(static_cast<int>(i) + 8)), 0x03Fu);
                    mov(cx32(statAt(static_cast<int>(i) + 8) + 4u), imm & 0xFC0u);
                }
                else if (hasStatus && upperSetsMac(d.upper))
                {
                    const uint32_t op = d.upper & 0x3Fu;
                    const uint32_t k = op >= 0x3Cu ? ((d.upper & 3u) | ((d.upper >> 4) & 0x7Cu)) : op;
                    const bool product = (k >= 0x08u && k <= 0x0Fu) || k == 0x21u || k == 0x23u || k == 0x25u || k == 0x27u ||
                                         k == 0x29u || k == 0x2Du || (k == 0x2Eu && op < 0x3Cu);
                    statusFlags(dest, product, statAt(static_cast<int>(i) + 8));
                }
                if (s.needMac) macFlags(dest, macAt(static_cast<int>(i) + 8));
                if (target == 32 && dest)
                {
                    if (dest == 0xFu) vmovups(st(offsetof(VU1State, acc)), xmm0);
                    else
                    {
                        vmovups(xmm1, st(offsetof(VU1State, acc)));
                        vblendps(xmm1, xmm1, xmm0, rev4(dest));
                        vmovups(st(offsetof(VU1State, acc)), xmm1);
                    }
                }
                if (s.saveBackup)
                {
                    uint32_t r = 1;
                    while (r < 16u && !(d.lowerUsage.viWrite & (1u << r))) ++r;
                    const bool wanted = i + 1u == steps.size() || (isBranch(*steps[i + 1u].d) && (steps[i + 1u].useBackupS || steps[i + 1u].useBackupT));
                    if (r < 16u && wanted) { mov(eax, st32(oVi(r))); mov(cx32(offsetof(JitCtx, viBackup)), eax); }
                }
                const bool vfTarget = target > 0 && target < 32;
                const bool isEfu = d.lowerUsage.pipeline == VU::PipelineEfu && !d.lowerUsage.waitP;
                const bool clipMade = lower(s, vfTarget, pCount) || target == -2;
                if (why)
                    return false;
                if (isEfu) ++pCount;
                if (vfTarget) vfWrite(static_cast<uint32_t>(target), xmm0, dest, isClean);
                if (clipMade)
                {
                    mov(eax, cx32(offsetof(JitCtx, workClip)));
                    mov(cx32(clipAt(static_cast<int>(i) + 8)), eax);
                }
                if (kickNow && kickPending) sendKick();
                if (kicks) kickPending = true;
            }
            if (kickPending) sendKick();

            // ---- block end
            const auto settle = [&](const std::vector<Inst> &v, int last, size_t (*at)(int), size_t stateOff)
            {
                if (last >= 0) { mov(eax, cx32(at(v[last].loc))); mov(st32(stateOff), eax); }
                if (leaves) return;
                for (size_t i = 0; i < v.size(); ++i) // ascending: a slot is read before it is overwritten
                    if (v[i].at > t)
                    {
                        const int slot = static_cast<int>(v[i].at - t);
                        if (slot != v[i].loc) { mov(eax, cx32(at(v[i].loc))); mov(cx32(at(slot)), eax); }
                    }
            };
            if (keepMac) settle(macs, lastMac, macAt, offsetof(VU1State, mac));
            {
                size_t i = 0;
                for (; i < stats.size() && (leaves || stats[i].at <= t); ++i) statApply(stats[i].loc);
                for (; i < stats.size(); ++i)
                {
                    const int slot = static_cast<int>(stats[i].at - t);
                    if (slot == stats[i].loc) continue;
                    for (size_t w : {size_t(0), size_t(4)}) { mov(eax, cx32(statAt(stats[i].loc) + w)); mov(cx32(statAt(slot) + w), eax); }
                }
            }
            settle(clips, lastClip, clipAt, offsetof(VU1State, clip));
            if (leaves && qAt) commitQ();
            if (leaves && pCount) commitP(pCount);
            if (!leaves && qAt && qAt <= t) { commitQ(); qAt = 0; }
            if (!leaves) { int c = 0; while (!pAt.empty() && pAt.front() <= t) { ++c; pAt.erase(pAt.begin()); } if (c) commitP(c); }

            PipeState o{};
            const auto left = [&](uint32_t at) { return static_cast<uint8_t>(at > t ? at - t : 0u); };
            if (!leaves)
            {
                for (int r = 1; r < 32; ++r) for (int c = 0; c < 4; ++c) o.vf[r][c] = left(vfR[r][c]);
                for (int r = 1; r < 16; ++r) o.vi[r] = left(viR[r]);
                o.q = left(qAt);
                o.efu = left(efuAt);
                for (size_t i = 0; i < pAt.size(); ++i) o.p[i] = left(pAt[i]);
                if (hasMacReader) for (const Inst &m : macs) if (m.at > t) o.mac |= static_cast<uint8_t>(1u << (m.at - t));
                for (const Inst &m : stats) if (m.at > t) o.stat |= static_cast<uint8_t>(1u << (m.at - t));
                for (const Inst &m : clips) if (m.at > t) o.clip |= static_cast<uint8_t>(1u << (m.at - t));
                o.backup = backup;
                o.ebit = lastHasE ? 1u : 0u;
            }
            const uint32_t target = branchStep >= 0 ? (steps[branchStep].pc + 8u + IMM11(steps[branchStep].d->lower) * 8) & pcMask : 0u;
            if (programEnds)
            {
                if (out == End) mov(st32(offsetof(VU1State, pc)), pc);
                else if (out == Branch) mov(st32(offsetof(VU1State, pc)), target);
                else
                {
                    mov(eax, pc);
                    mov(ecx, target);
                    cmp(cx32(offsetof(JitCtx, cond)), 0);
                    cmovne(eax, ecx);
                    mov(st32(offsetof(VU1State, pc)), eax);
                }
                epilogue(ExitEnd);
                return true;
            }
            if (out == Jump)
            {
                mov(eax, cx32(offsetof(JitCtx, branchPc)));
                mov(st32(offsetof(VU1State, pc)), eax);
                epilogue(ExitJump);
                return true;
            }
            if (branchStep >= 0 && steps.back().second)
            {
                const uint32_t t2 = (steps.back().pc + 8u + IMM11(steps.back().d->lower) * 8) & pcMask;
                PipeState f = o;
                f.forced = t2 + 1u;
                const auto pick = [&](const PipeState &q)
                {
                    if (out == Branch) { jmp(node(target, q)->label, T_NEAR); return; }
                    Node *a = node(target, q);
                    cmp(cx32(offsetof(JitCtx, cond)), 0);
                    jne(a->label, T_NEAR);
                    jmp(node(pc, q)->label, T_NEAR);
                };
                Label notTaken;
                cmp(cx32(offsetof(JitCtx, cond) + 4u), 0);
                je(notTaken, T_NEAR);
                pick(f);
                L(notTaken);
                pick(o);
            }
            else if (out == Forced)
                jmp(node(n->in.forced - 1u, o)->label, T_NEAR);
            else if (out == Cond)
            {
                Node *a = node(target, o);
                cmp(cx32(offsetof(JitCtx, cond)), 0);
                jne(a->label, T_NEAR);
                jmp(node(pc, o)->label, T_NEAR);
            }
            else
                jmp(node(out == Branch ? target : pc, o)->label, T_NEAR);
            return true;
        }
    };

    struct Cache
    {
        static constexpr size_t kArenaSize = 16u << 20;
        static constexpr size_t kUnitMaxSize = 3u << 20;
        static constexpr size_t kArenaLimit = 4u;
        static constexpr size_t kEntryLimit = 4096u;

        Allocator allocator;
        std::map<uint32_t, std::vector<std::unique_ptr<VuUnit>>> byPc;
        std::array<VuUnit *, 2048> current{};
        std::vector<uint8_t *> arenas;
        size_t arenaUsed = 0;
        size_t entries = 0;
        const uint8_t *code = nullptr;
        const PS2Memory *trackedMemory = nullptr;
        uint64_t generation = 0;
        uint32_t codeSize = 0;
        uint32_t dataSize = 0;
        JitCtx ctx{};
        GifBatch gif;
        std::array<uint8_t, PS2_VU1_DATA_SIZE> savedData{};
        VU1State savedState{};
        uint64_t builds = 0;

        ~Cache() { clear(); }

        void clear()
        {
            byPc.clear();
            current.fill(nullptr);
            for (uint8_t *arena : arenas)
            {
                // Return read-only code pages to the allocator in writable state.
                (void)CodeArray::protect(arena, kArenaSize, CodeArray::PROTECT_RW);
                allocator.free(arena);
            }
            arenas.clear();
            arenaUsed = 0;
            entries = 0;
        }

        VuUnit *build(VU &vu, const uint8_t *bytes, uint32_t pc)
        {
            static const bool log = std::getenv("PS2X_VUJIT_LOG") != nullptr;
            ++builds;
            if (arenas.empty() || arenaUsed + kUnitMaxSize > kArenaSize)
            {
                if (arenas.size() == kArenaLimit)
                {
                    clear();
                }
                uint8_t *arena = allocator.alloc(kArenaSize);
                if (!arena)
                    return nullptr;
                try
                {
                    arenas.push_back(arena);
                }
                catch (...)
                {
                    allocator.free(arena);
                    throw;
                }
                arenaUsed = 0;
            }

            auto unit = std::make_unique<VuUnit>();
            uint8_t *at = arenas.back() + arenaUsed;
            const char *why = nullptr;
            try
            {
                Compiler comp(vu, bytes, codeSize, dataSize, at, kUnitMaxSize);
                const bool ok = comp.compile(pc);
                why = comp.why;
                for (const auto &[offset, pair] : comp.pairs)
                {
                    (void)pair;
                    if (unit->ranges.empty() || unit->ranges.back().first + unit->ranges.back().second.size() != offset)
                        unit->ranges.push_back({offset, {}});
                    auto &source = unit->ranges.back().second;
                    source.insert(source.end(), bytes + offset, bytes + offset + 8u);
                }
                if (ok)
                {
                    const size_t pageSize = Xbyak::inner::getPageSize();
                    const size_t generatedSize = (comp.getSize() + pageSize - 1u) & ~(pageSize - 1u);
                    if (CodeArray::protect(at, generatedSize, CodeArray::PROTECT_RE))
                    {
#if defined(_WIN32)
                        FlushInstructionCache(GetCurrentProcess(), at, generatedSize);
#endif
                        unit->fn = reinterpret_cast<Fn::type>(at);
                        arenaUsed += generatedSize;
                        if (log)
                            std::fprintf(stderr, "[vujit] VU%d %04x: %zu pairs, %zu blocks, %zu bytes\n",
                                         vu.m_unit == VU::Unit::VU1 ? 1 : 0, pc, comp.pairs.size(),
                                         comp.nodes.size(), comp.getSize());
                    }
                    else
                        why = "executable page protection failed";
                }
            }
            catch (const std::exception &e)
            {
                // A failed compilation may have recorded only part of what it read.
                // Avoid caching that rejection against a partial code key.
                if (log)
                    std::fprintf(stderr, "[vujit] assembler error: %s\n", e.what());
                return nullptr;
            }
            if (!unit->fn)
            {
                if (log)
                    std::fprintf(stderr, "[vujit] VU%d %04x uses the interpreter: %s\n",
                                 vu.m_unit == VU::Unit::VU1 ? 1 : 0, pc, why ? why : "unsupported microprogram");
                unit->ranges.clear();
                unit->ranges.push_back({0u, std::vector<uint8_t>(bytes, bytes + codeSize)});
            }
            auto &list = byPc[pc];
            list.push_back(std::move(unit));
            ++entries;
            return list.back().get();
        }

        VuUnit *find(VU &vu, const uint8_t *bytes, uint32_t codeBytes, uint32_t dataBytes,
                     PS2Memory *memory, uint32_t pc)
        {
            if ((pc & 7u) || pc >= codeBytes)
                return nullptr;

            const bool vu1 = vu.m_unit == VU::Unit::VU1;
            const bool tracked = memory && bytes == (vu1 ? memory->getVU1Code() : memory->getVU0Code());
            const uint64_t version = tracked ? (vu1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration()) : 0u;
            if (codeBytes != codeSize || dataBytes != dataSize || entries == kEntryLimit)
                clear();
            if (codeBytes != codeSize || dataBytes != dataSize || !tracked || memory != trackedMemory ||
                version != generation || bytes != code)
                current.fill(nullptr);

            code = bytes;
            trackedMemory = tracked ? memory : nullptr;
            codeSize = codeBytes;
            dataSize = dataBytes;
            generation = version;
            VuUnit *&slot = current[pc / 8u];
            if (slot)
                return slot;

            if (const auto it = byPc.find(pc); it != byPc.end())
            {
                auto &list = it->second;
                for (size_t i = 0; i < list.size(); ++i)
                    if (list[i]->matches(bytes, codeSize))
                    {
                        if (i != 0u)
                            std::swap(list[i], list[0]);
                        return slot = list.front().get();
                    }
            }
            slot = build(vu, bytes, pc);
            return slot;
        }
    };

    static bool run(VU &vu, uint8_t *code, uint32_t codeSize, uint8_t *data, uint32_t dataSize,
                    GS &gs, PS2Memory *memory, uint32_t maxCycles);
};

struct VU1Interpreter::JitCache : VuJitAccess::Cache {};

// The snapshot of VU data memory taken before every microprogram (16 KB, thousands of times a frame).
// The JIT only runs with AVX2; the library's memcpy is much slower at this.
__attribute__((target("avx2"))) static void copyVuData(uint8_t *to, const uint8_t *from, uint32_t size)
{
    for (uint32_t at = 0; at < size; at += 128u)
    {
        const __m256i a = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(from + at));
        const __m256i b = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(from + at + 32u));
        const __m256i c = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(from + at + 64u));
        const __m256i d = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(from + at + 96u));
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(to + at), a);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(to + at + 32u), b);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(to + at + 64u), c);
        _mm256_storeu_si256(reinterpret_cast<__m256i *>(to + at + 96u), d);
    }
}

bool VuJitAccess::run(VU &vu, uint8_t *code, uint32_t codeSize, uint8_t *data, uint32_t dataSize,
                      GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    const bool vu1 = vu.m_unit == VU::Unit::VU1;
    const uint32_t expectedCodeSize = vu1 ? PS2_VU1_CODE_SIZE : PS2_VU0_CODE_SIZE;
    const uint32_t expectedDataSize = vu1 ? PS2_VU1_DATA_SIZE : PS2_VU0_DATA_SIZE;
    if (!code || !data || codeSize != expectedCodeSize || dataSize != expectedDataSize || maxCycles == 0u ||
        maxCycles > static_cast<uint32_t>(std::numeric_limits<int32_t>::max()))
        return false;

    try
    {
        if (!vu.m_jitCache)
            vu.m_jitCache.reset(new VU::JitCache);
    }
    catch (const std::bad_alloc &)
    {
        return false;
    }

    Cache &cache = *vu.m_jitCache;
    JitCtx &ctx = cache.ctx;
    vu.m_activeVuData = data;
    vu.m_activeVuDataSize = dataSize;
    vu.m_activeGs = &gs;
    vu.m_activeMemory = memory;
    ctx.vu = &vu;
    ctx.gif = &cache.gif;
    ctx.budget = static_cast<int32_t>(maxCycles);
    cache.gif.reset();

    VuUnit *first = nullptr;
    try
    {
        first = cache.find(vu, code, codeSize, dataSize, memory, vu.m_state.pc);
    }
    catch (const std::bad_alloc &)
    {
        // Cache allocation occurs outside generated code.
    }
    if (!first || !first->fn)
        return false; // nothing has run yet

    // A late unsupported indirect target or exhausted budget can have earlier blocks already committed.
    // Retry the original invocation in the interpreter, with no externally submitted GIF packets. The copies this
    // takes cost more than most programs, so one that always ends properly soon goes without: should it fail after
    // all, it goes on from the last whole block and is guarded from then on.
    const bool guarded = first->unreliable || first->goodRuns < VuUnit::kProven;
    if (guarded)
    {
        cache.savedState = vu.m_state;
        copyVuData(cache.savedData.data(), data, dataSize);
    }
    const uint64_t builds = cache.builds; // building can clear the cache, and first with it
    bool finished = false;
    try
    {
        for (VuUnit *unit = first; ctx.budget > 0; unit = cache.find(vu, code, codeSize, dataSize, memory, vu.m_state.pc))
        {
            if (!unit || !unit->fn)
                break;

            ctx.workClip = vu.m_state.clip;
            const uint32_t csr = _mm_getcsr();
            _mm_setcsr(0xFFC0u); // round toward zero, FTZ, DAZ
            unit->fn(&vu.m_state, &ctx, data, &g_pool);
            _mm_setcsr(csr);
            if (cache.gif.failed || ctx.exitKind == ExitBudget)
                break;
            if (ctx.exitKind == ExitEnd)
            {
                finished = true;
                break;
            }
        }
    }
    catch (const std::bad_alloc &)
    {
        // Cache allocation occurs outside generated code.
    }

    if (cache.builds == builds)
    {
        if (!finished)
            first->unreliable = true;
        else if (first->goodRuns < VuUnit::kProven)
            ++first->goodRuns;
    }
    if (!finished && guarded)
    {
        vu.m_state = cache.savedState;
        std::memcpy(data, cache.savedData.data(), dataSize);
        vu.resetScheduler();
        return false;
    }

    const uint32_t left = static_cast<uint32_t>(std::max<int32_t>(ctx.budget, 0));
    vu.m_cycle += maxCycles - left;
    vu.m_state.cycles = vu.m_cycle;

    size_t offset = 0;
    for (uint32_t packetSize : cache.gif.packetSizes)
    {
        const uint8_t *packet = cache.gif.data.data() + offset;
        if (memory)
            memory->submitGifPacket(GifPathId::Path1, packet, packetSize);
        else
            gs.processGIFPacket(packet, packetSize);
        offset += packetSize;
    }
    if (!finished && ctx.exitKind != ExitEnd && left != 0u)
    {
        vu.resetScheduler();
        vu.run(code, codeSize, data, dataSize, gs, memory, left);
    }
    return true;
}

namespace
{
    std::atomic<int> g_jitOn{-1};

    // __builtin_cpu_supports needs __cpu_model, which clang for MinGW (zig) does not ship.
    bool hostHasAvx2()
    {
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (!__get_cpuid(1, &a, &b, &c, &d) || !(c & (1u << 27)) || !(c & (1u << 28)))
            return false; // no OSXSAVE or no AVX
        unsigned lo = 0, hi = 0;
        __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
        if ((lo & 6u) != 6u)
            return false; // the system does not save the YMM registers
        return __get_cpuid_count(7, 0, &a, &b, &c, &d) && (b & (1u << 5)) != 0;
    }
}

bool VuJit::enabled()
{
    int v = g_jitOn.load(std::memory_order_relaxed);
    if (v < 0)
    {
        const char *e = std::getenv("PS2X_VUJIT");
        // On unless PS2X_VUJIT=0: the interpreter cannot keep games with heavy VU1 work at full speed.
        const int requested = !(e && std::strcmp(e, "0") == 0) && hostHasAvx2() ? 1 : 0;
        if (g_jitOn.compare_exchange_strong(v, requested, std::memory_order_relaxed))
            v = requested;
    }
    return v != 0;
}
void VuJit::setEnabled(bool on) { g_jitOn.store(on && hostHasAvx2() ? 1 : 0); }
bool VuJit::run(VU1Interpreter &vu, uint8_t *code, uint32_t codeSize, uint8_t *data, uint32_t dataSize,
                GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    return VuJitAccess::run(vu, code, codeSize, data, dataSize, gs, memory, maxCycles);
}
#else
struct VU1Interpreter::JitCache {};

bool VuJit::enabled() { return false; }
void VuJit::setEnabled(bool) {}
bool VuJit::run(VU1Interpreter &, uint8_t *, uint32_t, uint8_t *, uint32_t, GS &, PS2Memory *, uint32_t) { return false; }
#endif

void VU1Interpreter::JitCacheDeleter::operator()(JitCache *cache) const noexcept
{
    delete cache;
}
