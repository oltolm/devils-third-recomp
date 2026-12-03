#include "crash_dump.h"

#include "cafe/heap.h"
#include "guest.h"
#include "log.h"
#include "platform.h"

#include <zstd.h>

#include <chrono>
#include <cstring>
#include <fstream>

namespace crash_dump
{
namespace
{
std::string gPath;

// Memory is written in blocks of this size; all-zero ones (never touched, or cleared) are left out.
constexpr uint32_t Block = 0x10000;

struct Region
{
    uint32_t start, size;
};
constexpr Region Regions[] = {
    { guest::CodeBase, guest::Mem2End - guest::CodeBase },  // code, data and the game's heaps (MEM2)
    { guest::SystemBase, guest::SystemSize },               // the runtime's own guest allocations: thread stacks, ...
    { guest::ForegroundBase, guest::ForegroundSize },
    { guest::Mem1Base, guest::Mem1Size },
};

bool Zero(const uint8_t* p)
{
    uint64_t any = 0;
    for (uint32_t i = 0; i < Block; i += 64)
    {
        uint64_t w[8];
        memcpy(w, p + i, 64);
        any |= w[0] | w[1] | w[2] | w[3] | w[4] | w[5] | w[6] | w[7];
        if (any)
            return false;
    }
    return true;
}

// The core file is built in big-endian order, as a PowerPC Linux core: gdb then reads its registers.
struct Out
{
    std::string b;
    void U8(uint8_t v) { b.push_back(char(v)); }
    void U16(uint16_t v) { U8(uint8_t(v >> 8)), U8(uint8_t(v)); }
    void U32(uint32_t v) { U16(uint16_t(v >> 16)), U16(uint16_t(v)); }
    void U64(uint64_t v) { U32(uint32_t(v >> 32)), U32(uint32_t(v)); }
    void Bytes(const void* p, size_t n) { b.append(static_cast<const char*>(p), n); }
    void Pad4()
    {
        while (b.size() % 4)
            U8(0);
    }
};

constexpr uint32_t NT_PRSTATUS = 1, NT_PRFPREG = 2;
// "DT": dt-port's own notes. The reason and threads are text; a heap is big-endian words: handle, tag, start, end, whether
// its block list could be read (another thread may be in it), the block count, then each block's address and size.
constexpr uint32_t NT_DT_REASON = 0x44540000, NT_DT_THREAD = 0x44540001, NT_DT_HEAP = 0x44540002;

void Note(Out& o, const char* name, uint32_t type, const std::string& desc)
{
    const uint32_t namesz = uint32_t(strlen(name) + 1);
    o.U32(namesz), o.U32(uint32_t(desc.size())), o.U32(type);
    o.Bytes(name, namesz), o.Pad4();
    o.Bytes(desc.data(), desc.size()), o.Pad4();
}

// elf_prstatus of 32-bit PowerPC Linux (268 bytes): pr_pid at 24, pr_reg (48 words) at 72.
std::string PrStatus(const PPCContext& c, uint32_t pid, uint32_t pc)
{
    Out o;
    o.b.assign(24, '\0');
    o.U32(pid);
    o.b.resize(72, '\0');
    for (int i = 0; i < 32; i++)
        o.U32(c.r[i].u32);
    uint32_t cr = 0;
    for (int i = 0; i < 32; i++)
        cr |= uint32_t(c.cr[i] & 1) << (31 - i);
    const uint32_t xer = uint32_t(c.xer.so) << 31 | uint32_t(c.xer.ov) << 30 | uint32_t(c.xer.ca) << 29;
    o.U32(pc), o.U32(0), o.U32(c.r[3].u32), o.U32(c.ctr), o.U32(c.lr), o.U32(xer), o.U32(cr);  // nip msr orig_r3 ctr lr xer ccr
    for (int i = 0; i < 48 - 39; i++)
        o.U32(0);  // mq trap dar dsisr result, padding
    o.U32(1);      // pr_fpvalid
    return o.b;
}

// The floating-point registers (ps0 halves) and FPSCR: 33 doublewords.
std::string PrFpReg(const PPCContext& c)
{
    Out o;
    for (int i = 0; i < 32; i++)
    {
        uint64_t v;
        memcpy(&v, &c.f[i].ps0, 8);
        o.U64(v);
    }
    o.U64(c.fpscr);
    return o.b;
}

// What a core file cannot say: the thread's name, the paired singles' second halves, GQRs and the functions it
// entered last (the stopping thread is in the newest; gdb's pc is that function's address).
std::string ThreadText(const trace::ThreadState& t, uint32_t pid, bool stopping)
{
    std::string s = "pid " + std::to_string(pid) + "\nname " + t.name + "\n";
    if (stopping)
        s += "stopping\n";
    if (const char* imp = t.inImport.load())
        s += std::string("import ") + imp + "\n";
    char b[96];
    for (int i = 0; i < 32; i++)
        snprintf(b, sizeof(b), "ps1 %d %.17g\n", i, t.ctx->f[i].ps1), s += b;
    for (int i = 0; i < 8; i++)
        snprintf(b, sizeof(b), "gqr %d 0x%08X\n", i, t.ctx->gqr[i]), s += b;
    const uint32_t pos = t.ring->pos, n = std::min<uint32_t>(pos, 256);
    for (uint32_t i = pos - n; i != pos; i++)
        snprintf(b, sizeof(b), "entry 0x%08X\n", t.ring->addr[i & 255]), s += b;
    return s;
}

struct Segment
{
    uint32_t addr, size;
};
} // namespace

void SetPath(std::string path) { gPath = std::move(path); }
bool Enabled() { return !gPath.empty(); }

void Write(const char* reason, const std::vector<trace::ThreadState*>& threads, const trace::ThreadState* stopping)
{
    const auto started = std::chrono::steady_clock::now();
    std::ofstream f(platform::Utf8Path(gPath), std::ios::binary);
    if (!f)
    {
        dtlog::Important("[crash-dump] cannot write %s\n", gPath.c_str());
        return;
    }

    // Notes: the reason, then each live guest thread's registers.
    Out notes;
    Note(notes, "DTPORT", NT_DT_REASON, reason);
    uint32_t pid = 0;
    for (const trace::ThreadState* t : threads)
    {
        pid++;
        if (!t->ring || !t->ctx)
            continue;
        const uint32_t pos = t->ring->pos;
        const uint32_t pc = pos ? t->ring->addr[(pos - 1) & 255] : t->ctx->lr;
        Note(notes, "CORE", NT_PRSTATUS, PrStatus(*t->ctx, pid, pc));
        Note(notes, "CORE", NT_PRFPREG, PrFpReg(*t->ctx));
        Note(notes, "DTPORT", NT_DT_THREAD, ThreadText(*t, pid, t == stopping));
    }

    for (cafe::Heap* h : cafe::AllHeaps())
    {
        std::vector<std::pair<uint32_t, uint32_t>> blocks;
        const bool complete = h->UsedBlocks(blocks);
        Out o;
        o.U32(h->handle), o.U32(h->tag), o.U32(h->start), o.U32(h->end), o.U32(complete), o.U32(uint32_t(blocks.size()));
        for (auto [addr, size] : blocks)
            o.U32(addr), o.U32(size);
        Note(notes, "DTPORT", NT_DT_HEAP, o.b);
    }

    // Segments: the runs of blocks that are not all zero.
    std::vector<Segment> segments;
    for (const Region& r : Regions)
        for (uint32_t a = r.start; a - r.start < r.size; a += Block)
        {
            if (Zero(guest::Ptr(a)))
                continue;
            if (!segments.empty() && segments.back().addr + segments.back().size == a)
                segments.back().size += Block;
            else
                segments.push_back({ a, Block });
        }

    Out head;
    const uint32_t phnum = uint32_t(segments.size() + 1);
    const uint8_t ident[16] = { 0x7F, 'E', 'L', 'F', 1 /* 32-bit */, 2 /* big-endian */, 1, 0 };
    head.Bytes(ident, 16);
    head.U16(4 /* ET_CORE */), head.U16(20 /* EM_PPC */), head.U32(1), head.U32(0), head.U32(52), head.U32(0), head.U32(0);
    head.U16(52), head.U16(32), head.U16(uint16_t(phnum)), head.U16(40), head.U16(0), head.U16(0);
    uint32_t offset = 52 + 32 * phnum;
    head.U32(4 /* PT_NOTE */), head.U32(offset), head.U32(0), head.U32(0), head.U32(uint32_t(notes.b.size())), head.U32(0);
    head.U32(0), head.U32(4);
    offset += uint32_t(notes.b.size());
    for (const Segment& s : segments)
    {
        head.U32(1 /* PT_LOAD */), head.U32(offset), head.U32(s.addr), head.U32(0), head.U32(s.size), head.U32(s.size);
        head.U32(7 /* RWX */), head.U32(1);
        offset += s.size;  // (a dump of more than 4 GB cannot happen: the regions add up to less)
    }

    ZSTD_CCtx* z = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(z, ZSTD_c_compressionLevel, 3);
    std::vector<char> buffer(ZSTD_CStreamOutSize());
    uint64_t raw = 0, compressed = 0;
    bool ok = true;
    auto put = [&](const void* p, size_t n, bool last) {
        ZSTD_inBuffer in{ p, n, 0 };
        for (;;)
        {
            ZSTD_outBuffer out{ buffer.data(), buffer.size(), 0 };
            const size_t left = ZSTD_compressStream2(z, &out, &in, last ? ZSTD_e_end : ZSTD_e_continue);
            if (ZSTD_isError(left))
            {
                ok = false;
                return;
            }
            f.write(buffer.data(), std::streamsize(out.pos)), compressed += out.pos;
            if (last ? left == 0 : in.pos == in.size)
                break;
        }
        raw += n;
    };
    put(head.b.data(), head.b.size(), false);
    put(notes.b.data(), notes.b.size(), false);
    for (const Segment& s : segments)
        put(guest::Ptr(s.addr), s.size, false);
    put(nullptr, 0, true);
    ZSTD_freeCCtx(z);
    f.close();
    ok &= !f.fail();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    dtlog::Important("[crash-dump] %s %s: %zu segments, %llu MB of memory, %llu MB written in %.1f s\n",
        ok ? "wrote" : "failed writing", gPath.c_str(), segments.size(), (unsigned long long)(raw >> 20),
        (unsigned long long)(compressed >> 20), seconds);
}
} // namespace crash_dump
