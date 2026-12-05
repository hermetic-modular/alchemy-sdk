/**
 * @file tests/host/hostlink_tests.cpp
 * @brief Host-side unit + integration tests for the HostLink protocol,
 *        the Presets host-access API, and the descriptor builder.
 *
 * Also the golden-vector generator for cross-language interop:
 *
 *   hostlink_tests --emit-golden <path.json>
 *
 * The emitted vectors (CRC, COBS, whole frames, a full write-slot
 * exchange, a real descriptor) are consumed by the website's TypeScript
 * test suite, pinning both implementations to identical bytes.
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include "alchemy/host_link/cobs.h"
#include "alchemy/host_link/crc32.h"
#include "alchemy/host_link/describe.h"
#include "alchemy/host_link/descriptor.h"
#include "alchemy/host_link/frame.h"
#include "alchemy/host_link/json_check.h"
#include "alchemy/host_link/host_link.h"
#include "alchemy/host_link/fast_values.h"
#include "alchemy/host_link/diagnostics.h"
#include "alchemy/host_link/wire.h"
#include "alchemy/hw/alchemy_lab.h"
#include "alchemy/surface/page.h"
#include "alchemy/surface/pager.h"
#include "alchemy/surface/param_lock.h"
#include "alchemy/surface/button_bank.h"
#include "alchemy/surface/jack.h"
#include "alchemy/surface/manual.h"
#include "alchemy/surface/preset_name.h"
#include "alchemy/surface/presets.h"
#include "alchemy/surface/settings.h"
#include "alchemy/midi/mono_settings.h"
#include "alchemy/surface/virtual_button.h"
#include "alchemy/surface/virtual_knob.h"

#include "button_tests.h"
#include "selector_tests.h"
#include "fs_tests.h"
#include "pager_nav_tests.h"
#include "param_lock_tests.h"
#include "control_loop_tests.h"

using namespace alchemy;
using namespace alchemy::hostlink;

/* ── Tiny test harness ─────────────────────────────────────────────── */

static int g_checks   = 0;
static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        g_checks++;                                                        \
        if (!(cond)) {                                                     \
            g_failures++;                                                  \
            std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);    \
        }                                                                  \
    } while (0)

#define CHECK_EQ(a, b)                                                     \
    do {                                                                   \
        g_checks++;                                                        \
        const auto va = (a);                                               \
        const auto vb = (b);                                               \
        if (!(va == vb)) {                                                 \
            g_failures++;                                                  \
            std::printf("FAIL %s:%d  %s == %s  (%llu != %llu)\n",          \
                        __FILE__, __LINE__, #a, #b,                        \
                        (unsigned long long)va, (unsigned long long)vb);   \
        }                                                                  \
    } while (0)

/* ── Fakes ─────────────────────────────────────────────────────────── */

/** In-memory transport: tests inject host→device bytes into rx and read
 *  device→host bytes out of tx. */
struct LoopTransport : IHostTransport
{
    std::deque<uint8_t>  rx;
    std::vector<uint8_t> tx;
    uint32_t generation = 0;

    uint32_t ReadGeneration() const override { return generation; }

    size_t Read(uint8_t* dst, size_t max) override
    {
        size_t n = 0;
        while (!rx.empty() && n < max)
        {
            dst[n++] = rx.front();
            rx.pop_front();
        }
        return n;
    }
    size_t Write(const uint8_t* src, size_t n) override
    {
        tx.insert(tx.end(), src, src + n);
        return n;
    }
    size_t WriteSpace() const override { return 1u << 16; }

    void Inject(const uint8_t* p, size_t n) { rx.insert(rx.end(), p, p + n); }
};

/** RAM-backed flash: 16 slots × 2 sides × 5 × 4 KiB, erased to 0xFF. */
struct RamFlash
{
    static constexpr size_t kSize =
        size_t(16) * 2u * kPresetSectorsPerSide * kPresetSectorSize;

    std::vector<uint8_t> mem;

    RamFlash() : mem(kSize, 0xFF) {}

    uintptr_t Base() const { return reinterpret_cast<uintptr_t>(mem.data()); }

    bool InBounds(uintptr_t a, size_t len) const
    {
        return a >= Base() && a + len <= Base() + kSize;
    }

    static bool Erase(void* ctx, uintptr_t start, uintptr_t end)
    {
        auto* self = static_cast<RamFlash*>(ctx);
        if (!self->InBounds(start, end - start)) return false;
        std::memset(reinterpret_cast<void*>(start), 0xFF, end - start);
        return true;
    }
    static bool Write(void* ctx, uintptr_t addr, const uint8_t* buf, uint32_t len)
    {
        auto* self = static_cast<RamFlash*>(ctx);
        if (!self->InBounds(addr, len)) return false;
        std::memcpy(reinterpret_cast<void*>(addr), buf, len);
        return true;
    }
    static void Invalidate(void*, uintptr_t, uint32_t) {}

    FlashOps Ops() { return {&RamFlash::Erase, &RamFlash::Write,
                             &RamFlash::Invalidate, this}; }
};

/** Minimal managed component: N floats. */
template <uint8_t N>
struct TestComp : Serializable
{
    float    vals[N] = {};
    mutable unsigned captures = 0;
    uint32_t hash;

    explicit TestComp(uint32_t h) : hash(h) {}

    size_t SerializedSize() const override { return N * sizeof(float); }
    void   Serialize(uint8_t* out) const override
    {
        ++captures;
        std::memcpy(out, vals, sizeof(vals));
    }
    bool Deserialize(const uint8_t* in) override
    {
        std::memcpy(vals, in, sizeof(vals));
        return true;
    }
    uint32_t SchemaHash() const override { return hash; }
};

/* ── Device fixture ────────────────────────────────────────────────── */

static daisy::QSPIHandle g_dummy_qspi;   /* stubbed on host */

struct Fixture
{
    RamFlash      flash;
    LoopTransport t;
    Presets       presets{g_dummy_qspi};
    TestComp<4>   comp_a{0x11111111u};
    TestComp<4>   comp_b{0x22222222u};
    std::vector<uint8_t> staging  = std::vector<uint8_t>(kPresetBlobCapacity);
    std::vector<uint8_t> snapshot = std::vector<uint8_t>(kPresetBlobCapacity);
    HostLink      link;
    uint16_t      next_seq = 1u;
    uint32_t      now_ms   = 1000u;

    Fixture()
        : link(t, presets,
               HostLink::Info{"testmod", "Test Module", "1.2.3", "abc1234",
                              "1.0.0-beta", /*board=*/1u, /*boot_slot=*/0u},
               staging.data(), snapshot.data(), staging.size())
    {
        presets.Manage(comp_a);
        presets.Manage(comp_b);
        presets.Init(flash.Ops(), flash.Base());

        comp_a.vals[0] = 0.25f; comp_a.vals[1] = 0.5f;
        comp_a.vals[2] = 0.75f; comp_a.vals[3] = 1.0f;
        comp_b.vals[0] = 0.0f;  comp_b.vals[1] = 0.125f;
        comp_b.vals[2] = 0.375f; comp_b.vals[3] = 0.625f;
    }
};

struct Resp
{
    bool                 got = false;
    bool                 ok  = false;
    uint8_t              type = 0;
    uint16_t             seq  = 0;
    std::vector<uint8_t> body;
};

/** Encode + inject a request, run Poll, parse the (single) response. */
static Resp Transact(Fixture& fx, Cmd cmd,
                     const std::vector<uint8_t>& body,
                     std::vector<uint8_t>* wire_req = nullptr,
                     std::vector<uint8_t>* wire_resp = nullptr)
{
    uint8_t dec[kMaxDecoded], wire[kMaxWire];
    FrameWriter w(dec);
    w.Begin(static_cast<uint8_t>(cmd), fx.next_seq++);
    w.Bytes(body.data(), body.size());
    const size_t n = w.Encode(wire);
    if (wire_req) wire_req->assign(wire, wire + n);
    fx.t.Inject(wire, n);

    fx.t.tx.clear();
    fx.link.Poll(fx.now_ms);

    if (wire_resp) wire_resp->assign(fx.t.tx.begin(), fx.t.tx.end());

    Resp r;
    FrameParser p;
    for (uint8_t b : fx.t.tx)
    {
        ParsedFrame f;
        if (p.Push(b, f))
        {
            r.got  = true;
            r.ok   = f.ok;
            r.type = f.type;
            r.seq  = f.seq;
            r.body.assign(f.body, f.body + f.len);
        }
    }
    return r;
}

static std::vector<uint8_t> U32Body(uint32_t a)
{
    std::vector<uint8_t> b(4);
    WrU32(b.data(), a);
    return b;
}

/* ── Wire primitive tests ──────────────────────────────────────────── */

static void TestCrc32()
{
    const char* s = "123456789";
    CHECK_EQ(Crc32(reinterpret_cast<const uint8_t*>(s), 9), 0xCBF43926u);
    CHECK_EQ(Crc32(nullptr, 0), 0u);

    /* Incremental == one-shot. */
    const uint8_t data[7] = {1, 2, 3, 4, 5, 250, 0};
    const uint32_t whole = Crc32(data, 7);
    uint32_t inc = Crc32(data, 3);
    inc = Crc32(data + 3, 4, inc);
    CHECK_EQ(whole, inc);
}

static void CobsRoundtrip(const std::vector<uint8_t>& in)
{
    std::vector<uint8_t> enc(CobsMaxEncoded(in.size()) + 1);
    const size_t en = CobsEncode(in.data(), in.size(), enc.data());
    for (size_t i = 0; i < en; i++) CHECK(enc[i] != 0u);

    std::vector<uint8_t> dec(en + 1);
    const size_t dn = CobsDecode(enc.data(), en, dec.data());
    CHECK_EQ(dn, in.size());
    CHECK(std::memcmp(dec.data(), in.data(), in.size()) == 0);
}

static void TestCobs()
{
    /* Known encodings. */
    {
        const uint8_t in[1] = {0x00};
        uint8_t out[8];
        const size_t n = CobsEncode(in, 1, out);
        CHECK_EQ(n, 2u);
        CHECK(out[0] == 0x01 && out[1] == 0x01);
    }
    {
        const uint8_t in[4] = {0x11, 0x22, 0x00, 0x33};
        uint8_t out[8];
        const size_t n = CobsEncode(in, 4, out);
        CHECK_EQ(n, 5u);
        CHECK(out[0] == 0x03 && out[1] == 0x11 && out[2] == 0x22
              && out[3] == 0x02 && out[4] == 0x33);
    }

    CobsRoundtrip({});
    CobsRoundtrip({0x01});
    CobsRoundtrip({0x00, 0x00, 0x00});
    std::vector<uint8_t> long_run;
    for (int i = 0; i < 600; i++) long_run.push_back(uint8_t(1 + (i % 255)));
    CobsRoundtrip(long_run);
    std::vector<uint8_t> exact254;
    for (int i = 0; i < 254; i++) exact254.push_back(0x42);
    CobsRoundtrip(exact254);

    /* Malformed: embedded zero, truncated group. */
    {
        uint8_t bad[3] = {0x03, 0x00, 0x11};
        uint8_t out[8];
        CHECK_EQ(CobsDecode(bad, 3, out), 0u);
        uint8_t trunc[2] = {0x05, 0x11};
        CHECK_EQ(CobsDecode(trunc, 2, out), 0u);
    }
}

static void TestFrameRoundtrip()
{
    uint8_t dec[kMaxDecoded], wire[kMaxWire];
    FrameWriter w(dec);
    w.Begin(0x11, 0xBEEF);
    w.U8(7);
    w.U16(0x1234);
    w.U32(0xDEADBEEF);
    w.Str("echoa");
    const size_t n = w.Encode(wire);
    CHECK(n > 0);

    FrameParser p;
    ParsedFrame f{};
    bool got = false;
    for (size_t i = 0; i < n; i++)
        if (p.Push(wire[i], f)) got = true;
    CHECK(got);
    CHECK(f.ok);
    CHECK_EQ(f.type, 0x11u);
    CHECK_EQ(f.seq, 0xBEEFu);
    CHECK_EQ(f.len, 1u + 2u + 4u + 1u + 5u);
    CHECK_EQ(f.body[0], 7u);
    CHECK_EQ(RdU16(f.body + 1), 0x1234u);
    CHECK_EQ(RdU32(f.body + 3), 0xDEADBEEFu);
    CHECK_EQ(f.body[7], 5u);
    CHECK(std::memcmp(f.body + 8, "echoa", 5) == 0);

    /* Corruption → ok=false (still delivered so device can NACK). */
    wire[3] ^= 0x40u;
    FrameParser p2;
    got = false;
    for (size_t i = 0; i < n; i++)
        if (p2.Push(wire[i], f)) got = true;
    CHECK(got);
    CHECK(!f.ok);

    /* Resync: garbage (with delimiter), then a valid frame. */
    FrameWriter w2(dec);
    w2.Begin(0x01, 1);
    const size_t n2 = w2.Encode(wire);
    FrameParser p3;
    const uint8_t junk[] = {0x99, 0x98, 0x00};
    got = false;
    for (uint8_t b : junk) p3.Push(b, f);
    for (size_t i = 0; i < n2; i++)
        if (p3.Push(wire[i], f)) got = true;
    CHECK(got && f.ok && f.type == 0x01);
}

/* ── Protocol integration tests ────────────────────────────────────── */

static void TestHello(Fixture& fx)
{
    const Resp r = Transact(fx, Cmd::Hello, {});
    CHECK(r.got && r.ok);
    CHECK_EQ(r.type, uint8_t(0x81));
    CHECK_EQ(r.body[0], uint8_t(Status::Ok));
    CHECK_EQ(r.body[1], kProtoVersion);
    CHECK_EQ(r.body[2], 1u);                       /* board v1 */
    CHECK_EQ(r.body[3], Presets::kNumSlots);
    CHECK_EQ(r.body[4], 0u);                       /* boot slot */
    /* uid = 12 zero bytes at 5..16 */
    CHECK_EQ(RdU32(r.body.data() + 17), fx.presets.LiveSchemaHash());
    CHECK_EQ(RdU32(r.body.data() + 21), uint32_t(kPresetBlobCapacity));
    /* descriptor_len/crc zero (not set in this fixture) */
    CHECK_EQ(RdU32(r.body.data() + 25), 0u);
    CHECK_EQ(RdU16(r.body.data() + 33), kMaxBody);
    CHECK_EQ(RdU16(r.body.data() + 35), uint16_t(32));  /* live size */
    /* strings */
    const uint8_t* p = r.body.data() + 37;
    CHECK_EQ(*p, 7u);
    CHECK(std::memcmp(p + 1, "testmod", 7) == 0);
}

static void TestDescriptorChunks(Fixture& fx)
{
    static const char kDesc[] =
        "{\"dv\":1,\"module\":{\"id\":\"testmod\"},\"padding\":"
        "\"0123456789012345678901234567890123456789\"}";
    const uint32_t dlen = uint32_t(sizeof(kDesc) - 1);
    fx.link.SetDescriptor(kDesc, dlen);

    /* HELLO advertises it. */
    Resp h = Transact(fx, Cmd::Hello, {});
    CHECK_EQ(RdU32(h.body.data() + 25), dlen);
    const uint32_t adv_crc = RdU32(h.body.data() + 29);
    CHECK_EQ(adv_crc, Crc32(reinterpret_cast<const uint8_t*>(kDesc), dlen));

    /* Fetch in 40-byte chunks and reassemble. */
    std::string got;
    uint32_t off = 0;
    while (true)
    {
        std::vector<uint8_t> body(6);
        WrU32(body.data(), off);
        WrU16(body.data() + 4, 40u);
        const Resp r = Transact(fx, Cmd::GetDescriptor, body);
        CHECK(r.ok && r.body[0] == uint8_t(Status::Ok));
        CHECK_EQ(RdU32(r.body.data() + 1), off);
        const uint16_t n = RdU16(r.body.data() + 5);
        if (n == 0) break;
        got.append(reinterpret_cast<const char*>(r.body.data() + 7), n);
        off += n;
    }
    CHECK_EQ(got.size(), size_t(dlen));
    CHECK(got == kDesc);

    fx.link.SetDescriptor(nullptr, 0);
}

static void TestDescriptorReplacement()
{
    Fixture fx;
    const std::string old_desc(3000, 'a');
    const std::string new_desc(3000, 'b'); // same length, different CRC
    fx.link.SetDescriptor(old_desc.data(), old_desc.size());
    auto read = [&](uint32_t off) {
        std::vector<uint8_t> req(6);
        WrU32(req.data(), off);
        WrU16(req.data() + 4, 1000u);
        return Transact(fx, Cmd::GetDescriptor, req);
    };
    // Initial/static descriptors preserve arbitrary offset reads.
    CHECK_EQ(read(1000).body[0], uint8_t(Status::Ok));
    const Resp first = read(0);
    CHECK_EQ(first.body[0], uint8_t(Status::Ok));
    CHECK_EQ(RdU16(first.body.data() + 5), 1000u);
    CHECK(std::memcmp(first.body.data() + 7, old_desc.data(), 1000) == 0);

    fx.link.SetDescriptor(new_desc.data(), new_desc.size());
    // HELLO reveals the new version but must not revive an old read.
    const Resp hello = Transact(fx, Cmd::Hello, {});
    CHECK_EQ(RdU32(hello.body.data() + 25), new_desc.size());
    CHECK_EQ(RdU32(hello.body.data() + 29),
             Crc32(reinterpret_cast<const uint8_t*>(new_desc.data()), new_desc.size()));
    CHECK_EQ(read(1000).body[0], uint8_t(Status::BadState));
    CHECK_EQ(read(2000).body[0], uint8_t(Status::BadState));

    std::string got;
    for (uint32_t off = 0; off < new_desc.size(); off += 1000u)
    {
        const Resp r = read(off);
        CHECK_EQ(r.body[0], uint8_t(Status::Ok));
        if (r.body.size() < 7u) break;
        got.append(reinterpret_cast<const char*>(r.body.data() + 7),
                   RdU16(r.body.data() + 5));
    }
    CHECK(got == new_desc);
    // A repeated chunk is safe until another publication.
    CHECK_EQ(read(1000).body[0], uint8_t(Status::Ok));

    const std::string shorter(100, 'c');
    fx.link.SetDescriptor(shorter.data(), shorter.size());
    CHECK_EQ(read(2000).body[0], uint8_t(Status::BadState));
    CHECK_EQ(RdU16(read(0).body.data() + 5), shorter.size());
    fx.link.SetDescriptor(nullptr, 0);
    CHECK_EQ(read(100).body[0], uint8_t(Status::BadState));
    CHECK_EQ(RdU16(read(0).body.data() + 5), 0u);
}

static std::vector<uint8_t> LiveBytes(Fixture& fx)
{
    std::vector<uint8_t> out(fx.presets.LiveSize());
    fx.presets.SerializeLive(out.data(), out.size());
    return out;
}

static void TestGetLive(Fixture& fx)
{
    std::vector<uint8_t> body(6);
    WrU32(body.data(), 0u);
    WrU16(body.data() + 4, 500u);
    const Resp r = Transact(fx, Cmd::GetLive, body);
    CHECK(r.ok && r.body[0] == uint8_t(Status::Ok));
    CHECK_EQ(r.body[1], kTargetLive);
    CHECK_EQ(RdU32(r.body.data() + 2), 0u);
    const uint16_t n     = RdU16(r.body.data() + 6);
    const uint16_t total = RdU16(r.body.data() + 8);
    CHECK_EQ(total, uint16_t(32));
    CHECK_EQ(n, total);
    CHECK_EQ(RdU32(r.body.data() + 10), fx.presets.LiveSchemaHash());

    const auto live = LiveBytes(fx);
    CHECK(std::memcmp(r.body.data() + 14, live.data(), live.size()) == 0);
}

static void TestFastMirror()
{
    Fixture fx;
    CHECK(Transact(fx, Cmd::GetFast, {}).body[0] == uint8_t(Status::Unsupported));
    Pager pager(2, 3);
    fx.presets.Manage(pager);
    float physical[3] = {};
    FastProjection slice{4, 4, &fx.comp_b.vals[1],
        [](void* ctx, uint8_t* dst, uint16_t size) { std::memcpy(dst, ctx, size); },
        [](void* ctx, uint16_t off, const uint8_t* src, uint16_t size) {
            if (off || size != 4) return false;
            std::memcpy(ctx, src, size);
            return true;
        }};
    FastValues fast;
    CHECK(fast.Add(pager));
    CHECK(fast.Add(fx.comp_b, slice));
    CHECK(fast.Prepare(fx.presets, physical, 3));
    fx.link.SetFastValues(fast);

    // Begin a slow snapshot, then record new data on the panel.
    auto initial = LiveBytes(fx);
    std::vector<uint8_t> slow(6);
    WrU16(slow.data()+4, 4);
    CHECK(Transact(fx, Cmd::GetLive, slow).body[0] == 0);
    fx.comp_a.vals[2] = 0.875f;
    const auto a = fx.comp_a.captures, b = fx.comp_b.captures;
    auto fastRead = Transact(fx, Cmd::GetFast, {}).body;
    CHECK_EQ(fastRead.size(), size_t(5 + 5 + 4 + 5 + 24));
    CHECK_EQ(RdU32(fastRead.data()+1), fx.presets.LiveSchemaHash());
    CHECK_EQ(RdU16(fastRead.data()+5), 20u);
    CHECK_EQ(fastRead[9], 1u);
    CHECK(std::memcmp(fastRead.data()+10, initial.data()+20, 4) == 0);
    CHECK_EQ(RdU16(fastRead.data()+14), 32u);
    CHECK(std::memcmp(fastRead.data()+19, initial.data()+32, 24) == 0);

    std::vector<uint8_t> edit(10);
    WrU32(edit.data(), fx.presets.LiveSchemaHash());
    const float mix = 0.73f;
    std::memcpy(edit.data()+6, &mix, 4);
    WrU16(edit.data()+4, 48); // pager page 1, pot 1
    CHECK(Transact(fx, Cmd::SetFast, edit).body[0] == 0);
    CHECK(pager.Stored(1,1) == mix);
    WrU16(edit.data()+4, 20);
    CHECK(Transact(fx, Cmd::SetFast, edit).body[0] == 0);
    CHECK(fx.comp_b.vals[1] == mix);
    WrU16(edit.data()+4, 49);
    CHECK(Transact(fx, Cmd::SetFast, edit).body[0] == uint8_t(Status::BadArgs));
    WrU16(edit.data()+4, 8);
    CHECK(Transact(fx, Cmd::SetFast, edit).body[0] == uint8_t(Status::BadArgs));
    WrU32(edit.data(), 0);
    CHECK(Transact(fx, Cmd::SetFast, edit).body[0] == uint8_t(Status::SchemaMismatch));
    std::vector<uint8_t> begin(9);
    begin[0] = kTargetLive;
    WrU32(begin.data()+1, fx.presets.LiveSize());
    WrU32(begin.data()+5, fx.presets.LiveSchemaHash());
    CHECK(Transact(fx, Cmd::BlobBegin, begin).body[0] == 0);
    CHECK(Transact(fx, Cmd::SetFast, edit).body[0] == uint8_t(Status::Busy));
    fx.now_ms += 6000; // expire the transaction before continuing
    CHECK(fx.comp_a.vals[2] == 0.875f);
    CHECK_EQ(fx.comp_a.captures, a);
    CHECK_EQ(fx.comp_b.captures, b); // slice never invokes whole-owner Serialize

    WrU32(slow.data(), 4);
    WrU16(slow.data()+4, 128);
    auto tail = Transact(fx, Cmd::GetLive, slow).body;
    CHECK(std::memcmp(tail.data()+14, initial.data()+4, initial.size()-4) == 0);

    FastValues readOnly;
    CHECK(readOnly.Add(fx.comp_a));
    CHECK(readOnly.Prepare(fx.presets, nullptr, 0));
    fx.link.SetFastValues(readOnly);
    CHECK(Transact(fx, Cmd::GetFast, {}).body[9] == 0);
    WrU32(edit.data(), fx.presets.LiveSchemaHash());
    CHECK(Transact(fx, Cmd::SetFast, edit).body[0] == uint8_t(Status::Unsupported));

    FastValues overlap;
    CHECK(overlap.Add(fx.comp_b) && overlap.Add(fx.comp_b, slice));
    CHECK(!overlap.Prepare(fx.presets, physical, 3));
    slice.offset = 15;
    FastValues outOfBounds;
    CHECK(outOfBounds.Add(fx.comp_b, slice));
    CHECK(!outOfBounds.Prepare(fx.presets, nullptr, 0));
    TestComp<1> unmanaged(42);
    FastValues missing;
    CHECK(missing.Add(unmanaged) && !missing.Prepare(fx.presets, nullptr, 0));
    struct Big : TestComp<1> {
        Big() : TestComp<1>(123) {}
        size_t SerializedSize() const override { return kMaxBody; }
    } big;
    fx.presets.Manage(big);
    FastValues oversized;
    CHECK(oversized.Add(big) && !oversized.Prepare(fx.presets, nullptr, 0));
    CHECK(Transact(fx, Cmd::GetFast, {}).body[0] == uint8_t(Status::SchemaMismatch));
}

/** Full BLOB_BEGIN/DATA/COMMIT to @p target with @p payload. */
static Status BlobWrite(Fixture& fx, uint8_t target,
                        const std::vector<uint8_t>& payload,
                        uint32_t schema, size_t chunk = 400)
{
    std::vector<uint8_t> begin(9);
    begin[0] = target;
    WrU32(begin.data() + 1, uint32_t(payload.size()));
    WrU32(begin.data() + 5, schema);
    Resp r = Transact(fx, Cmd::BlobBegin, begin);
    if (!r.ok || r.body[0] != uint8_t(Status::Ok))
        return Status(r.body.empty() ? 255 : r.body[0]);

    size_t off = 0;
    while (off < payload.size())
    {
        const size_t n = std::min(chunk, payload.size() - off);
        std::vector<uint8_t> data(4 + n);
        WrU32(data.data(), uint32_t(off));
        std::memcpy(data.data() + 4, payload.data() + off, n);
        r = Transact(fx, Cmd::BlobData, data);
        if (!r.ok || r.body[0] != uint8_t(Status::Ok))
            return Status(r.body.empty() ? 255 : r.body[0]);
        off += n;
    }

    r = Transact(fx, Cmd::BlobCommit,
                 U32Body(Crc32(payload.data(), payload.size())));
    return Status(r.body.empty() ? 255 : r.body[0]);
}

static void TestReceiveSession()
{
    Fixture fx;
    TestGetLive(fx);
    const auto blob = LiveBytes(fx);
    std::vector<uint8_t> begin(9);
    begin[0] = kTargetLive;
    WrU32(begin.data() + 1, uint32_t(blob.size()));
    WrU32(begin.data() + 5, fx.presets.LiveSchemaHash());
    CHECK_EQ(Transact(fx, Cmd::BlobBegin, begin).body[0], uint8_t(Status::Ok));

    ++fx.t.generation;
    CHECK_EQ(Transact(fx, Cmd::BlobData, U32Body(0)).body[0], uint8_t(Status::BadState));
    std::vector<uint8_t> read(6);
    WrU32(read.data(), 4);
    WrU16(read.data() + 4, 4);
    CHECK_EQ(Transact(fx, Cmd::GetLive, read).body[0], uint8_t(Status::BadState));
    CHECK_EQ(uint8_t(BlobWrite(fx, kTargetLive, blob, fx.presets.LiveSchemaHash())),
             uint8_t(Status::Ok));
    TestGetLive(fx);
}

static void TestSetLive(Fixture& fx)
{
    auto blob = LiveBytes(fx);
    /* Flip comp_a.vals[0] to 0.9f in the byte stream. */
    const float nv = 0.9f;
    std::memcpy(blob.data(), &nv, 4);

    CHECK_EQ(uint8_t(BlobWrite(fx, kTargetLive, blob,
                               fx.presets.LiveSchemaHash())),
             uint8_t(Status::Ok));
    CHECK(fx.comp_a.vals[0] == 0.9f);
}

static void TestSlotWriteReadList(Fixture& fx)
{
    const auto blob = LiveBytes(fx);

    CHECK_EQ(uint8_t(BlobWrite(fx, 3u, blob, fx.presets.LiveSchemaHash())),
             uint8_t(Status::Ok));

    /* LIST: slot 3 valid + schema match. */
    Resp r = Transact(fx, Cmd::ListSlots, {});
    CHECK(r.ok && r.body[0] == uint8_t(Status::Ok));
    CHECK_EQ(r.body[1], Presets::kNumSlots);
    const uint8_t* rec3 = r.body.data() + 2 + 3 * 11;
    CHECK_EQ(rec3[0], 0x03u);
    CHECK_EQ(RdU16(rec3 + 5), uint16_t(blob.size()));
    CHECK_EQ(RdU32(rec3 + 7), fx.presets.LiveSchemaHash());
    /* slot 0 untouched */
    CHECK_EQ(r.body[2], 0x00u);

    /* READ_SLOT round-trips the exact bytes. */
    std::vector<uint8_t> body(7);
    body[0] = 3u;
    WrU32(body.data() + 1, 0u);
    WrU16(body.data() + 5, 500u);
    r = Transact(fx, Cmd::ReadSlot, body);
    CHECK(r.ok && r.body[0] == uint8_t(Status::Ok));
    CHECK_EQ(r.body[1], 3u);
    CHECK_EQ(RdU16(r.body.data() + 6), uint16_t(blob.size()));   /* n     */
    CHECK_EQ(RdU16(r.body.data() + 8), uint16_t(blob.size()));   /* total */
    CHECK(std::memcmp(r.body.data() + 14, blob.data(), blob.size()) == 0);

    /* LOAD_FROM_SLOT applies it. */
    fx.comp_a.vals[0] = -1.0f;
    r = Transact(fx, Cmd::LoadFromSlot, {3u});
    CHECK(r.ok && r.body[0] == uint8_t(Status::Ok));
    CHECK(fx.comp_a.vals[0] != -1.0f);

    /* SAVE_TO_SLOT captures current state. */
    fx.comp_b.vals[3] = 0.111f;
    r = Transact(fx, Cmd::SaveToSlot, {5u});
    CHECK(r.ok && r.body[0] == uint8_t(Status::Ok));
    CHECK(fx.presets.HasValid(5));
    const Presets::SlotInfo i5 = fx.presets.InfoFor(5);
    CHECK(i5.valid && i5.schema_match);

    /* ERASE_SLOT invalidates. */
    r = Transact(fx, Cmd::EraseSlot, {3u});
    CHECK(r.ok && r.body[0] == uint8_t(Status::Ok));
    CHECK(!fx.presets.HasValid(3));
    CHECK(fx.presets.HasValid(5));
}

static void TestErrorPaths(Fixture& fx)
{
    const auto blob = LiveBytes(fx);

    /* Schema mismatch at BEGIN. */
    CHECK_EQ(uint8_t(BlobWrite(fx, 2u, blob, 0xBAD5EEDu)),
             uint8_t(Status::SchemaMismatch));

    /* Wrong total (schema right, size wrong). */
    auto short_blob = blob;
    short_blob.pop_back();
    CHECK_EQ(uint8_t(BlobWrite(fx, 2u, short_blob,
                               fx.presets.LiveSchemaHash())),
             uint8_t(Status::SchemaMismatch));

    /* Bad slot. */
    std::vector<uint8_t> begin(9);
    begin[0] = 42u;
    WrU32(begin.data() + 1, uint32_t(blob.size()));
    WrU32(begin.data() + 5, fx.presets.LiveSchemaHash());
    Resp r = Transact(fx, Cmd::BlobBegin, begin);
    CHECK_EQ(r.body[0], uint8_t(Status::BadSlot));

    /* DATA with no transaction. */
    std::vector<uint8_t> data(8, 0);
    r = Transact(fx, Cmd::BlobData, data);
    CHECK_EQ(r.body[0], uint8_t(Status::BadState));

    /* Out-of-order DATA aborts. */
    begin[0] = 2u;
    r = Transact(fx, Cmd::BlobBegin, begin);
    CHECK_EQ(r.body[0], uint8_t(Status::Ok));
    std::vector<uint8_t> ooo(4 + 4);
    WrU32(ooo.data(), 99u);
    r = Transact(fx, Cmd::BlobData, ooo);
    CHECK_EQ(r.body[0], uint8_t(Status::BadArgs));
    r = Transact(fx, Cmd::BlobCommit, U32Body(0u));
    CHECK_EQ(r.body[0], uint8_t(Status::BadState));

    /* Bad payload CRC at COMMIT. */
    r = Transact(fx, Cmd::BlobBegin, begin);
    CHECK_EQ(r.body[0], uint8_t(Status::Ok));
    std::vector<uint8_t> all(4 + blob.size());
    WrU32(all.data(), 0u);
    std::memcpy(all.data() + 4, blob.data(), blob.size());
    r = Transact(fx, Cmd::BlobData, all);
    CHECK_EQ(r.body[0], uint8_t(Status::Ok));
    r = Transact(fx, Cmd::BlobCommit, U32Body(0x12345678u));
    CHECK_EQ(r.body[0], uint8_t(Status::BadCrc));
    CHECK(!fx.presets.HasValid(2));

    /* Transaction timeout. */
    r = Transact(fx, Cmd::BlobBegin, begin);
    CHECK_EQ(r.body[0], uint8_t(Status::Ok));
    fx.now_ms += 6000u;
    r = Transact(fx, Cmd::BlobData, all);
    CHECK_EQ(r.body[0], uint8_t(Status::BadState));

    /* Unknown command. */
    r = Transact(fx, Cmd(0x6E), {});
    CHECK_EQ(r.body[0], uint8_t(Status::Unsupported));

    /* Load from empty slot. */
    r = Transact(fx, Cmd::LoadFromSlot, {9u});
    CHECK_EQ(r.body[0], uint8_t(Status::BadSlot));

    /* Well-formed COBS chunk with a wrong CRC → ERR frame (FrameError).
     * Hand-built so the corruption is guaranteed decodable. */
    const uint8_t bad_dec[10] = {kProtoVersion, uint8_t(Cmd::Hello),
                                 0x34, 0x12,      /* seq 0x1234   */
                                 0x00, 0x00,      /* len 0        */
                                 0xDE, 0xAD, 0xBE, 0xEF};  /* bogus CRC */
    uint8_t bad_wire[kMaxWire];
    size_t  bn = CobsEncode(bad_dec, sizeof bad_dec, bad_wire);
    bad_wire[bn++] = 0x00u;
    fx.t.Inject(bad_wire, bn);
    fx.t.tx.clear();
    fx.link.Poll(fx.now_ms);
    FrameParser p;
    ParsedFrame f{};
    bool got = false;
    for (uint8_t b : fx.t.tx)
        if (p.Push(b, f)) got = true;
    CHECK(got && f.ok);
    CHECK_EQ(f.type, kErrType);
    CHECK_EQ(f.seq, 0x1234u);
    CHECK_EQ(f.body[0], uint8_t(Status::FrameError));
}

static uint8_t  g_reboot_mode  = 0xEE;
static int      g_reboot_calls = 0;
static void RebootSpy(uint8_t mode, void*) { g_reboot_mode = mode; g_reboot_calls++; }

static void TestReboot(Fixture& fx)
{
    fx.link.SetRebootHandler(&RebootSpy, nullptr);
    const Resp r = Transact(fx, Cmd::Reboot, {kRebootBootloader});
    CHECK(r.ok && r.body[0] == uint8_t(Status::Ok));
    CHECK_EQ(g_reboot_calls, 0);          /* deferred */
    fx.link.Poll(fx.now_ms + 50u);
    CHECK_EQ(g_reboot_calls, 0);          /* not yet  */
    fx.link.Poll(fx.now_ms + 150u);
    CHECK_EQ(g_reboot_calls, 1);
    CHECK_EQ(g_reboot_mode, kRebootBootloader);
}

static void TestTornWrite()
{
    Fixture fx;
    const auto blob1 = LiveBytes(fx);
    CHECK(fx.presets.WriteSlotRaw(0, fx.presets.LiveSchemaHash(),
                                  blob1.data(), uint16_t(blob1.size())));

    fx.comp_a.vals[0] = 0.42f;
    const auto blob2 = LiveBytes(fx);
    CHECK(fx.presets.WriteSlotRaw(0, fx.presets.LiveSchemaHash(),
                                  blob2.data(), uint16_t(blob2.size())));

    /* Newest side wins. */
    CHECK(fx.presets.Load(0));
    CHECK(fx.comp_a.vals[0] == 0.42f);

    /* Corrupt the newest side's payload (side 1 = second write target:
     * first write took the invalid side 0, second took side 1). */
    const size_t side_size = size_t(kPresetSectorsPerSide) * kPresetSectorSize;
    uint8_t* side1 = fx.flash.mem.data() + side_size;   /* slot 0, side 1 */
    side1[20 + 8] ^= 0xFF;                              /* payload byte   */

    /* Rescan (fresh boot): CRC kills side 1, side 0 (blob1) survives. */
    fx.presets.Init(fx.flash.Ops(), fx.flash.Base());
    CHECK(fx.presets.HasValid(0));
    CHECK(fx.presets.Load(0));
    CHECK(fx.comp_a.vals[0] == 0.25f);
}

/* ── Descriptor builder against real surfaces ──────────────────────── */

/* Button roster for the fixture: every §5.5 shape a host must render —
 * one hardware button doing different jobs on two pages, an anchored
 * control, a global toggle, host-only state, and momentary entries. */
static const char* const kLinkZones[3]  = {"Stereo", "Mono", "Mid-Side"};
static const char* const kRouteZones[3] = {"Pre", "Post", "Off"};
static const char* const kFiltZones[3]  = {"LP", "BP", "HP"};
static const char* const kBypassZones[2] = {"Active", "Bypassed"};
static const char* const kQualityZones[2] = {"Standard", "High"};

/* Bare literal 0 is ctor-ambiguous by design; boards use kButtonB1. */
constexpr uint8_t kBtnB1 = 0, kBtnB2 = 1, kBtnB3 = 2, kBtnB4 = 3;

struct SurfaceFixture
{
    RamFlash    flash;
    AlchemyLab  hw;                      /* stub-backed on host */
    Pager       pager{hw.buttons[0], 3, 6};
    Settings    settings{hw, &pager};
    PresetName  name;
    Presets     presets{g_dummy_qspi};
    TestComp<2> motion{0x33333333u};     /* stands in for ParamLock */
    ButtonBank  buttons;

    SelectorHandle mode;
    KnobHandle     knob;
    BrightnessHandle bright;
    BipolarHandle  bip;

    /* B2 is Stereo Link on page 0 and Dist Routing on page 1; B3 fires
     * a trigger on page 0 and cycles the filter on page 1. */
    VirtualButton link  = VirtualButton(kBtnB2, "Stereo Link")
                              .Ident("b.link").Selector(kLinkZones);
    VirtualButton route = VirtualButton(kBtnB2, "Dist Routing")
                              .Ident("b.route").Selector(kRouteZones)
                              .Anchor("p0.1");
    VirtualButton filt  = VirtualButton(kBtnB3, "Filter Mode")
                              .Ident("b.filt").Selector(kFiltZones)
                              .Default(1).Anchor("p1.0");
    VirtualButton bypass = VirtualButton(kBtnB4, "Bypass")
                               .Ident("b.bypass").Selector(kBypassZones);
    VirtualButton quality = VirtualButton("b.quality", "Render Quality")
                                .Selector(kQualityZones);
    VirtualButton trig  = VirtualButton(kBtnB3, "Trigger")
                              .Ident("b.trig")
                              .Tap(+[](void*) {}, "Fire the envelope");
    VirtualButton pgbtn = VirtualButton(kBtnB1, "Page")
                              .Ident("b.page")
                              .Tap(+[](void*) {}, "Next Page");

    Page btn_page_a{0};
    Page btn_page_b{1};

    SurfaceFixture()
    {
        mode   = settings.Page(0).Pot(0).Selector(4).Default(2);
        knob   = settings.Page(0).Pot(1).Knob().Default(0.5f);
        bright = settings.Page(1).Pot(0).Brightness()
                         .Range(0.05f, 0.35f).Default(0.2f);
        bip    = settings.Page(3).Pot(2).Bipolar().Default(1.0f);

        btn_page_a.Buttons(link, trig);
        btn_page_b.Buttons(route, filt);
        buttons.Pages(btn_page_a, btn_page_b);
        buttons.Global(bypass);
        buttons.Global(quality);
        buttons.Global(pgbtn);

        presets.Manage(pager);
        presets.Manage(motion);
        presets.Manage(settings);
        presets.Manage(buttons);
        presets.Manage(name);            /* last: offsets stay stable */
        presets.Init(flash.Ops(), flash.Base());

        static const float kPhys[8] = {};
        pager.SetStored(0, 0, 0.61f, kPhys);
        name.Set("Tape wash");
    }
};

static const char* const kAltIds[18] = {
    "a0", "a1", "a2", "a3", "a4", "a5",
    "b0", "b1", "b2", "b3", "b4", "b5",
    "e0", "e1", "e2", "e3", "e4", "e5",
};

/* The fixture's buttons component, in roster order — modal entries
 * first, then one dense byte per stateful button (protocol §5.5). */
static bool EmitFixtureButtons(DescriptorBuilder& db, SurfaceFixture& sf)
{
    bool ok = db.BeginButtons("buttons", sf.buttons);
    for (uint8_t i = 0; ok && i < sf.buttons.NumModal(); i++)
        ok &= db.ButtonsModal(*sf.buttons.ModalAt(i), sf.buttons.ModalPage(i));
    for (uint8_t i = 0; ok && i < sf.buttons.NumCells(); i++)
        ok &= db.ButtonsField(*sf.buttons.CellAt(i), i, sf.buttons.CellPage(i));
    return ok && db.EndButtons();
}

static std::string BuildTestDescriptor(SurfaceFixture& sf, bool& ok)
{
    static char buf[8192];
    DescriptorBuilder db(buf, sizeof buf, sf.presets);
    ok = true;
    ok &= db.Begin({"testmod", "Test Module", "1.2.3", "abc1234",
                    "1.0.0-beta", "v1"});
    static const char* names[3] = {"Time", "Space", "Engine"};
    static const char* colors[3] = {"#86efac", "#fca5a5", "#67e8f9"};
    ok &= db.BeginPager("perf", sf.pager, names, colors);
    for (uint8_t pg = 0; pg < 3; pg++)
        for (uint8_t p = 0; p < 6; p++)
        {
            char fid[8], nm[16];
            std::snprintf(fid, sizeof fid, "p%u.%u", pg, p);
            std::snprintf(nm, sizeof nm, "%s %u", names[pg], p + 1);
            ok &= db.PagerField(pg, p, fid, nm,
                                (pg == 0 && p == 0)
                                    ? "{\"kind\":\"expTime\",\"minS\":0.001,"
                                      "\"maxFrom\":\"g.timeMax\",\"maxMap\":[2,4,8,12,16],"
                                      "\"curveFrom\":\"g.timeCurve\"}"
                                    : nullptr);
        }
    ok &= db.PagerAltMap("s.layout", kAltIds, 18);
    ok &= db.EndPager();
    ok &= db.Opaque("motion", sf.motion, "Motion recording");
    /* One nullptr entry — emitted as "" so hosts fall back per-page. */
    static const char* set_names[4] = {"Routing", "Global", nullptr, "Atten"};
    ok &= db.BeginSettings("settings", sf.settings, set_names, nullptr);
    ok &= db.SettingsField(0, 0, "s.mode", "Delay Mode",
                           "{\"kind\":\"enum\",\"labels\":[\"Series\","
                           "\"Parallel\",\"Isolated\",\"Spectral\"]}");
    ok &= db.SettingsField(0, 1, "s.knob", "Crossover", nullptr);
    ok &= db.SettingsField(1, 0, "s.bright", "Brightness", nullptr);
    ok &= db.SettingsField(3, 2, "s.atten", "Atten 3", nullptr);
    ok &= db.EndSettings();
    ok &= EmitFixtureButtons(db, sf);
    ok &= db.Name("name", sf.name);
    const uint32_t len = db.Finish();
    ok &= (len > 0);
    return ok ? std::string(buf, len) : std::string();
}

static void TestDescriptorBuilder()
{
    SurfaceFixture sf;
    bool ok = false;
    const std::string json = BuildTestDescriptor(sf, ok);
    CHECK(ok);
    CHECK(!json.empty());

    /* Spot checks: structural + drift-sensitive values. */
    CHECK(json.find("\"dv\":1") != std::string::npos);
    CHECK(json.find("\"id\":\"testmod\"") != std::string::npos);
    /* Pager: 3×6×4 bytes. */
    CHECK(json.find("\"kind\":\"pager\",\"hash\":") != std::string::npos);
    CHECK(json.find("\"pages\":3,\"pots\":6") != std::string::npos);
    /* Page tab metadata. */
    CHECK(json.find("\"pageNames\":[\"Time\",\"Space\",\"Engine\"]")
          != std::string::npos);
    CHECK(json.find("\"pageColors\":[\"#86efac\",\"#fca5a5\",\"#67e8f9\"]")
          != std::string::npos);
    CHECK(json.find("\"pageNames\":[\"Routing\",\"Global\",\"\",\"Atten\"]")
          != std::string::npos);
    /* Captured default. */
    CHECK(json.find("\"def\":0.61") != std::string::npos);
    /* Settings offsets: p0(sel 1B @0, knob 4B @1) p1(bright 4B @5)
     * p3(bipolar 4B @9); component size 13. */
    CHECK(json.find("\"id\":\"s.knob\",\"name\":\"Crossover\",\"off\":1")
          != std::string::npos);
    CHECK(json.find("\"id\":\"s.bright\",\"name\":\"Brightness\",\"off\":5")
          != std::string::npos);
    CHECK(json.find("\"id\":\"s.atten\",\"name\":\"Atten 3\",\"off\":9")
          != std::string::npos);
    CHECK(json.find("\"zones\":4") != std::string::npos);
    CHECK(json.find("\"kind\":\"brightness\",\"lo\":0.05,\"hi\":0.35")
          != std::string::npos);
    CHECK(json.find("\"layoutFrom\":\"s.layout\"") != std::string::npos);

    /* Settings component size must equal its SerializedSize (13). */
    CHECK_EQ(sf.settings.SerializedSize(), size_t(13));
    /* Total size = 72 + 8 + 13 + 5 (buttons) + 24 (name) = 122. */
    CHECK(json.find("\"size\":122") != std::string::npos);
    CHECK(json.find("\"id\":\"name\",\"kind\":\"name\"") != std::string::npos);

    /* Buttons (§5.5): one dense byte per stateful button, modal first.
     * B2 is Stereo Link on page 0 and Dist Routing on page 1; the
     * anchors name pager fields in an earlier component. */
    CHECK(json.find("\"kind\":\"buttons\",\"hash\":") != std::string::npos);
    CHECK(json.find("\"id\":\"b.trig\",\"name\":\"Trigger\",\"index\":2,\"page\":0")
          != std::string::npos);
    CHECK(json.find("\"label\":\"Fire the envelope\"") != std::string::npos);
    CHECK(json.find("\"id\":\"b.link\",\"name\":\"Stereo Link\",\"off\":0,"
                    "\"page\":0,\"type\":\"enum\",\"zones\":3,\"def\":0")
          != std::string::npos);
    CHECK(json.find("\"disp\":{\"kind\":\"enum\",\"labels\":[\"Stereo\","
                    "\"Mono\",\"Mid-Side\"]}")
          != std::string::npos);
    CHECK(json.find("\"anchor\":\"p0.1\"") != std::string::npos);
    CHECK(json.find("\"anchor\":\"p1.0\"") != std::string::npos);
    CHECK(json.find("\"btn\":{\"index\":1,\"action\":\"cycle\",")
          != std::string::npos);
    /* Two zones read as a toggle. */
    CHECK(json.find("\"btn\":{\"index\":3,\"action\":\"toggle\",")
          != std::string::npos);
    /* Host-only state: no btn object, and no page key (global). */
    const auto q = json.find("\"id\":\"b.quality\"");
    CHECK(q != std::string::npos);
    CHECK(json.find("\"btn\":", q) > json.find("}]}", q));

    /* Declaring a field on a non-persisted slot must fail the build. */
    {
        static char buf2[8192];
        DescriptorBuilder db(buf2, sizeof buf2, sf.presets);
        db.Begin({"x", "x", "1", "g", "s", "v1"});
        db.BeginPager("perf", sf.pager);
        db.EndPager();
        db.Opaque("motion", sf.motion, "m");
        db.BeginSettings("settings", sf.settings);
        CHECK(!db.SettingsField(2, 3, "bad", "Bad", nullptr));
        db.EndSettings();
        CHECK_EQ(db.Finish(), 0u);
    }

    /* Describing components out of Manage() order must fail. */
    {
        static char buf3[8192];
        DescriptorBuilder db(buf3, sizeof buf3, sf.presets);
        db.Begin({"x", "x", "1", "g", "s", "v1"});
        CHECK(!db.Opaque("motion", sf.motion, "m"));   /* pager is first */
        CHECK_EQ(db.Finish(), 0u);
    }

    /* A PagerAltMap count that disagrees with pages×pots must fail the
     * build rather than read the id array out of bounds. */
    {
        static char buf4[8192];
        DescriptorBuilder db(buf4, sizeof buf4, sf.presets);
        db.Begin({"x", "x", "1", "g", "s", "v1"});
        db.BeginPager("perf", sf.pager);
        CHECK(!db.PagerAltMap("s.layout", kAltIds, 17));  /* want 18 */
        db.EndPager();
        CHECK_EQ(db.Finish(), 0u);
    }

    /* A settings surface WITHOUT UsePresets must not emit a gestures
     * key at all — the array exists only when gesture pots exist.  The
     * probe is shape-scoped ("gestures":[{"page") because buttons
     * legitimately emit a gestures key of their own per chip. */
    CHECK(json.find("\"gestures\":[{\"page\"") == std::string::npos);
}

/* UsePresets marks two pots as gesture-owned.  They persist no bytes, so
 * they can never be SettingsFields — the descriptor must still surface
 * them (display-only "gestures" entries) so a host can mirror the panel
 * instead of rendering the preset pots as unexplained gaps. */
static void TestSettingsGesturesEmission()
{
    RamFlash   flash;
    AlchemyLab hw;
    Pager      pager{hw.buttons[0], 3, 6};
    Settings   settings{hw, &pager};
    Presets    presets{g_dummy_qspi};

    auto mode = settings.Page(0).Pot(0).Selector(4).Default(1);
    auto gain = settings.Page(0).Pot(5).Knob().Default(0.5f);
    settings.UsePresets(presets);        /* claims page 0, pots 2 + 3 */
    presets.Manage(settings);
    presets.Init(flash.Ops(), flash.Base());

    static char buf[8192];
    DescriptorBuilder db(buf, sizeof buf, presets);
    bool ok = db.Begin({"gestmod", "Gestures", "0.0.1", "gitg", "0.1.0", "v1"});
    ok &= db.BeginSettings("settings", settings);
    ok &= db.SettingsField(0, 0, "s.mode", "Mode", nullptr);
    ok &= db.SettingsField(0, 5, "s.gain", "Gain", nullptr);
    /* Gesture pots are not fields — declaring one must fail the build
     * (checked on a scratch builder so the real one stays clean). */
    {
        static char buf2[8192];
        DescriptorBuilder db2(buf2, sizeof buf2, presets);
        db2.Begin({"x", "x", "1", "g", "s", "v1"});
        db2.BeginSettings("settings", settings);
        CHECK(!db2.SettingsField(0, 2, "bad", "Bad", nullptr));
    }
    ok &= db.EndSettings();
    const uint32_t len = db.Finish();
    CHECK(ok);
    CHECK(len > 0u);
    const std::string json(buf, len);

    /* Both gesture pots, page-major order, SDK-authored names. */
    CHECK(json.find("\"gestures\":["
                    "{\"page\":0,\"pot\":2,\"name\":\"Preset Slot\"},"
                    "{\"page\":0,\"pot\":3,\"name\":\"Save / Load\"}]")
          != std::string::npos);
    /* Emitted on the settings component, before its fields array. */
    CHECK(json.find("\"gestures\":") < json.find("\"fields\":"));

    (void)mode; (void)gain;
}

/* Settings::UseLocks installs two plain persisted Selectors, so they
 * must surface to hosts as ordinary editable enum fields — one byte
 * each, two zones, the SDK's Free/Clocked and Return/Latch labels. */
static void TestSettingsUseLocksDescriptor()
{
    struct StubLock : LockSource
    {
        uint8_t mode = 0u;
        uint8_t exit = 0u;
        float DeltaAtPage(uint8_t, uint8_t) const override { return 0.0f; }
        bool  IsRecordingAtPage(uint8_t, uint8_t) const override { return false; }
        bool  IsActiveAtPage(uint8_t, uint8_t) const override { return false; }
        void  Update(const float*, uint32_t) override {}
        void    SetSyncMode(uint8_t m) override { mode = m; }
        uint8_t SyncMode() const override { return mode; }
        void    SetExitMode(uint8_t m) override { exit = m; }
        uint8_t ExitMode() const override { return exit; }
    };

    RamFlash   flash;
    AlchemyLab hw;
    Settings   settings{hw};
    Presets    presets{g_dummy_qspi};
    StubLock   lock;

    settings.UseBrightness();
    settings.UseLocks(lock).Default(LockSync::Clocked);
    presets.Manage(settings);
    presets.Init(flash.Ops(), flash.Base());

    static char buf[8192];
    DescriptorBuilder db(buf, sizeof buf, presets);
    bool ok = db.Begin({"lockmod", "Locks", "0.0.1", "gitl", "0.1.0", "v1"});
    ok &= db.BeginSettings("settings", settings);
    ok &= db.SettingsField(0, 0, "s.bright", "Brightness", nullptr);
    ok &= db.SettingsField(0, 4, "s.lock_mode", "Lock Mode", nullptr);
    ok &= db.SettingsField(0, 5, "s.lock_exit", "Lock Exit", nullptr);
    ok &= db.EndSettings();
    const uint32_t len = db.Finish();
    CHECK(ok);
    CHECK(len > 0u);
    const std::string json(buf, len);

    /* Enum fields with the stock labels and the pushed defaults. */
    CHECK(json.find("\"id\":\"s.lock_mode\"") != std::string::npos);
    CHECK(json.find("\"labels\":[\"Free\",\"Clocked\"]") != std::string::npos);
    CHECK(json.find("\"id\":\"s.lock_exit\"") != std::string::npos);
    CHECK(json.find("\"labels\":[\"Return\",\"Latch\"]") != std::string::npos);
    CHECK(json.find("\"zones\":2") != std::string::npos);
    CHECK_EQ(lock.mode, 1u);
    CHECK_EQ(lock.exit, static_cast<uint8_t>(LockExit::Return));
}

/* ── Descriptor auto-derivation (describe.h) ───────────────────────── */

static const DescriptorBuilder::ModuleInfo kAutoInfo =
    {"automod", "Auto Module", "1.0.0", "abc1234", "1.0.0-beta", "v2"};

/** Custom Serializable that self-describes two fields. */
template <size_t N>
struct FieldedComp : TestComp<N>
{
    explicit FieldedComp(uint32_t hash) : TestComp<N>(hash) {}

    bool Describe(ComponentWriter& w) const override
    {
        w.Label("Gate Trim");
        bool ok = w.Field("trim.rise", "Rise", 0, FieldType::F32, 0.25f,
                          "{\"kind\":\"exp\",\"lo\":0.001,\"hi\":1,"
                          "\"unit\":\"s\"}");
        ok &= w.Field("trim.mode", "Mode", 4, FieldType::Enum, 1.f,
                      "{\"kind\":\"enum\",\"labels\":[\"Slow\",\"Fast\"]}",
                      /*zones=*/2);
        return ok;
    }
};

static void TestPageColors()
{
    Page empty(0);
    CHECK(empty.TabColor() == nullptr);

    Page page(0);
    page.Color(LedPanel::Rgb{0x00, 0xab, 0xff});
    CHECK(std::strcmp(page.TabColor(), "#00abff") == 0);
    Page copy(page);
    page.Color(LedPanel::Rgb{0x00, 0x00, 0x00});
    CHECK(std::strcmp(page.TabColor(), "#000000") == 0);
    CHECK(std::strcmp(copy.TabColor(), "#00abff") == 0);

    Page assigned(1);
    {
        Page source(0);
        source.Color(LedPanel::Rgb{0x01, 0x23, 0x45});
        assigned = source;
        source.Color(LedPanel::Rgb{0xff, 0xff, 0xff});
        CHECK(std::strcmp(source.TabColor(), "#ffffff") == 0);
    }
    CHECK(std::strcmp(assigned.TabColor(), "#012345") == 0);
    assigned.Color("#AbC");
    CHECK(std::strcmp(assigned.TabColor(), "#AbC") == 0);
    assigned.Color(LedPanel::Rgb{0x67, 0x89, 0xab});
    CHECK(std::strcmp(assigned.TabColor(), "#6789ab") == 0);
    assigned.Color(nullptr);
    CHECK(assigned.TabColor() == nullptr);
}

static void TestAutoDescribe()
{
    SurfaceFixture sf;
    sf.settings.Page(0).Name("Setup");
    sf.settings.Page(1).Name("Lights");

    /* Declared pages: knobs carry names, transforms, and metadata the
     * derivation should pick up.  Page 2 is deliberately undeclared —
     * its fields must fall back to positional ids and generic names. */
    static const char* kEngines[4] = {"Digi", "BBD", "Tape", "Vinyl"};
    VirtualKnob cutoff = VirtualKnob(0, "Cutoff")
                             .Exp(20.f, 12000.f)
                             .Unit("Hz")
                             .Ident("flt.cutoff");
    VirtualKnob drive  = VirtualKnob(1, "Drive").Linear(0.f, 24.f).Unit("dB");
    VirtualKnob engine = VirtualKnob(2, "Engine").Selector(4).Labels(kEngines, 4);
    VirtualKnob plain  = VirtualKnob(3, "Plain");
    VirtualKnob rawd   = VirtualKnob(0, "Raw")
                             .Disp("{\"kind\":\"percent\",\"scale\":110}");

    Page p0 = Page(0).Name("Time").Color(LedPanel::Rgb{0x86, 0xef, 0xac});
    p0.Knobs(cutoff, drive, engine, plain);
    Page p1 = Page(1).Name("Space");
    p1.Knobs(rawd);

    const Page*   page_refs[2] = {&p0, &p1};
    const PageSet pages{page_refs, 2};

    static char buf[16384];
    const uint32_t len = RenderDescriptor(buf, sizeof buf, kAutoInfo,
                                          sf.presets, &pages, nullptr, 0);
    CHECK(len > 0u);
    const std::string json(buf, len);

    /* Page tabs from Page declarations (sparse: page 2 unnamed → ""). */
    CHECK(json.find("\"pageNames\":[\"Time\",\"Space\",\"\"]") != std::string::npos);
    CHECK(json.find("\"pageColors\":[\"#86efac\",\"\",\"\"]") != std::string::npos);

    /* Knob-derived fields: Ident override, derived exp/linear/snap disp. */
    CHECK(json.find("\"id\":\"flt.cutoff\",\"name\":\"Cutoff\"") != std::string::npos);
    CHECK(json.find("{\"kind\":\"exp\",\"lo\":20,\"hi\":12000,\"unit\":\"Hz\"}")
          != std::string::npos);
    CHECK(json.find("{\"kind\":\"linear\",\"lo\":0,\"hi\":24,\"unit\":\"dB\"}")
          != std::string::npos);
    CHECK(json.find("{\"kind\":\"snap\",\"labels\":[\"Digi\",\"BBD\",\"Tape\","
                    "\"Vinyl\"],\"bins\":4}")
          != std::string::npos);
    /* Positional id for the un-Ident()ed knob; raw .Disp() passthrough. */
    CHECK(json.find("\"id\":\"p0.1\",\"name\":\"Drive\"") != std::string::npos);
    CHECK(json.find("\"id\":\"p1.0\",\"name\":\"Raw\"") != std::string::npos);
    CHECK(json.find("{\"kind\":\"percent\",\"scale\":110}") != std::string::npos);
    /* Undeclared position → generic name, percent readout. */
    CHECK(json.find("\"id\":\"p2.0\",\"name\":\"P3 K1\"") != std::string::npos);

    /* Un-described component → opaque fallback with a generic label. */
    CHECK(json.find("\"kind\":\"opaque\"") != std::string::npos);
    CHECK(json.find("\"name\":\"Data 1\"") != std::string::npos);

    /* Settings: page names from the builder, kind-derived field names
     * (each kind unique in the fixture → plain names), positional ids. */
    CHECK(json.find("\"pageNames\":[\"Setup\",\"Lights\",\"\",\"\"]")
          != std::string::npos);
    CHECK(json.find("\"id\":\"s0.0\",\"name\":\"Mode\"") != std::string::npos);
    CHECK(json.find("\"id\":\"s0.1\",\"name\":\"Knob\"") != std::string::npos);
    CHECK(json.find("\"id\":\"s1.0\",\"name\":\"Brightness\"") != std::string::npos);
    CHECK(json.find("\"id\":\"s3.2\",\"name\":\"Amount\"") != std::string::npos);

    /* Name component described last (fixture manages it last). */
    CHECK(json.find("\"id\":\"name\",\"kind\":\"name\"") != std::string::npos);

    /* Whole thing parses as the same layout the manual builder pins:
     * schema hash + total size are properties of the fixture, and the
     * auto path must agree with them. */
    CHECK(json.find("\"schemaHash\":") != std::string::npos);

    /* Without a PageSet the pager still describes — positional only. */
    {
        static char buf2[16384];
        const uint32_t len2 = RenderDescriptor(buf2, sizeof buf2, kAutoInfo,
                                               sf.presets, nullptr, nullptr, 0);
        CHECK(len2 > 0u);
        const std::string j2(buf2, len2);
        /* No pager tab metadata (the settings component keeps its own). */
        CHECK(j2.find("\"pageNames\":[\"Time") == std::string::npos);
        CHECK(j2.find("\"id\":\"p0.0\",\"name\":\"P1 K1\"") != std::string::npos);
    }
}

/* A failed build degrades to a minimal error descriptor (identity +
 * reason) instead of returning 0 — probe the shape, never the text. */
static bool IsErrorDescriptor(const char* buf, uint32_t len)
{
    if (len == 0u) return false;
    const std::string j(buf, len);
    return j.find("\"error\":") != std::string::npos
        && j.find("\"components\":[]") != std::string::npos;
}

static void TestSelectorDisplayHints()
{
    SurfaceFixture sf;
    const auto hash = sf.presets.LiveSchemaHash();
    std::vector<uint8_t> before(sf.presets.LiveSize());
    CHECK(sf.presets.SerializeLive(before.data(), before.size()) == before.size());

    static const char* labels[] = {"A", "B", "C", "D", "E", "F", "G", "H"};
    static const char* legacy = "{\"kind\":\"snap\",\"labels\":[\"Low\",\"High\"]}";
    VirtualKnob labelled = VirtualKnob(0, "Labelled").Selector(8).Labels(labels, 8);
    VirtualKnob numeric = VirtualKnob(1, "Numeric").Selector(8);
    VirtualKnob custom = VirtualKnob(2, "Custom").Selector(8).Disp(legacy);
    VirtualKnob single = VirtualKnob(3, "Single").Selector(0);
    Page page(0);
    page.Knobs(labelled, numeric, custom, single);
    const Page* refs[] = {&page};
    const PageSet pages{refs, 1};

    char buf[16384];
    const auto len = RenderDescriptor(buf, sizeof buf, kAutoInfo,
                                     sf.presets, &pages, nullptr, 0);
    CHECK(len > 0 && ValidJsonValue(buf, len));
    const std::string json(buf, len);
    CHECK(json.find("\"disp\":{\"kind\":\"snap\",\"labels\":[\"A\",\"B\",\"C\",\"D\","
                    "\"E\",\"F\",\"G\",\"H\"],\"bins\":8}") != std::string::npos);
    CHECK(json.find("\"disp\":{\"kind\":\"linear\",\"lo\":0,\"hi\":7,\"bins\":8}")
          != std::string::npos);
    CHECK(json.find("\"disp\":{\"kind\":\"linear\",\"lo\":0,\"hi\":0,\"bins\":1}")
          != std::string::npos);
    CHECK(json.find(std::string("\"disp\":") + legacy) != std::string::npos);
    for (uint8_t pot = 0; pot < 4u; ++pot)
    {
        const auto start = json.find("\"id\":\"p0." + std::to_string(pot) + "\"");
        CHECK(start != std::string::npos);
        if (start == std::string::npos) continue;
        const auto field = json.substr(start, json.find("\"disp\":", start) - start);
        CHECK(field.find("\"type\":\"f32\"") != std::string::npos);
        CHECK(field.find("\"off\":" + std::to_string(pot * 4u) + ",") != std::string::npos);
    }
    CHECK(sf.presets.LiveSchemaHash() == hash);
    CHECK(sf.presets.LiveSize() == before.size());
    std::vector<uint8_t> after(before.size());
    CHECK(sf.presets.SerializeLive(after.data(), after.size()) == after.size());
    CHECK(after == before);

    // Labels that fitted before must not disappear just because bins was added.
    static const char* long_labels[] = {
        "Long selectorzone 00", "Long selectorzone 01", "Long selectorzone 02",
        "Long selectorzone 03", "Long selectorzone 04", "Long selectorzone 05",
        "Long selectorzone 06"};
    labelled.Selector(7).Labels(long_labels, 7);
    const auto long_len = RenderDescriptor(buf, sizeof buf, kAutoInfo,
                                          sf.presets, &pages, nullptr, 0);
    CHECK(long_len > 0 && ValidJsonValue(buf, long_len));
    const std::string long_json(buf, long_len);
    CHECK(long_json.find("Long selectorzone 06\"],\"bins\":7}") != std::string::npos);
}

static void TestAutoDescribeGenericAndOverrides()
{
    RamFlash flash;
    Presets  presets{g_dummy_qspi};

    FieldedComp<8> trim{0x51515151u};
    TestComp<4>    blob{0x62626262u};

    presets.Manage(trim);
    presets.Manage(blob);
    presets.Init(flash.Ops(), flash.Base());

    /* Self-describing custom component + opaque fallback. */
    {
        static char buf[8192];
        const uint32_t len = RenderDescriptor(buf, sizeof buf, kAutoInfo,
                                              presets, nullptr, nullptr, 0);
        CHECK(len > 0u);
        const std::string json(buf, len);
        CHECK(json.find("\"kind\":\"fields\"") != std::string::npos);
        CHECK(json.find("\"name\":\"Gate Trim\"") != std::string::npos);
        CHECK(json.find("\"id\":\"trim.rise\",\"name\":\"Rise\",\"off\":0")
              != std::string::npos);
        CHECK(json.find("\"id\":\"trim.mode\",\"name\":\"Mode\",\"off\":4,"
                        "\"type\":\"enum\",\"zones\":2,\"def\":1")
              != std::string::npos);
        /* Generic fields carry no page/pot keys. */
        CHECK(json.find("\"off\":0,\"type\":\"f32\"") != std::string::npos);
        CHECK(json.find("\"kind\":\"opaque\"") != std::string::npos);
        CHECK(json.find("\"name\":\"Data 1\"") != std::string::npos);
    }

    /* An override beats the component's own Describe(). */
    {
        const DescribeOverride ovr[1] = {{
            &trim,
            [](ComponentWriter& w, void*) -> bool
            {
                w.Kind("opaque").Label("Motion loops");
                return true;
            },
            nullptr,
        }};
        static char buf[8192];
        const uint32_t len = RenderDescriptor(buf, sizeof buf, kAutoInfo,
                                              presets, nullptr, ovr, 1);
        CHECK(len > 0u);
        const std::string json(buf, len);
        CHECK(json.find("\"name\":\"Motion loops\"") != std::string::npos);
        CHECK(json.find("trim.rise") == std::string::npos);
    }

    /* A describer that writes out of bounds fails the whole build —
     * "no descriptor" beats a wrong one. */
    {
        const DescribeOverride ovr[1] = {{
            &blob,
            [](ComponentWriter& w, void*) -> bool
            {
                /* blob is 16 bytes (TestComp<4> = 4 floats). */
                return w.Field("x", "X", 16, FieldType::F32, 0.f);
            },
            nullptr,
        }};
        static char buf[8192];
        CHECK(IsErrorDescriptor(buf, RenderDescriptor(buf, sizeof buf,
                                                      kAutoInfo, presets,
                                                      nullptr, ovr, 1)));
    }

    /* Metadata after the first field is a misuse, not a silent no-op. */
    {
        const DescribeOverride ovr[1] = {{
            &trim,
            [](ComponentWriter& w, void*) -> bool
            {
                bool ok = w.Field("a", "A", 0, FieldType::F32, 0.f);
                w.Grid(2, 6);   /* too late — must latch failure */
                return ok && w.Ok();
            },
            nullptr,
        }};
        static char buf[8192];
        CHECK(IsErrorDescriptor(buf, RenderDescriptor(buf, sizeof buf,
                                                      kAutoInfo, presets,
                                                      nullptr, ovr, 1)));
    }
}

/* ── Manual layer: help / SeeAlso / jacks / manual block ──────────── */

static void TestManualEmission()
{
    SurfaceFixture sf;
    sf.settings.Page(0).Name("Setup").Help("Setup page help.");

    static const char* kModeLabels[4] = {"A", "B", "C", "D"};
    sf.mode.Ident("set.mode").Name("Mode Select").Labels(kModeLabels)
           .Help("Selects the mode.");

    static Jack in_l = Jack("IN_L", "In L", JackSig::AudioIn);
    static Jack in_r = Jack("IN_R", "In R", JackSig::AudioIn).Normalled(in_l);
    static Jack clk  = Jack("J8", "CLK", JackSig::Trig)
                           .Short("CLK")
                           .Help("External clock input.");
    static const Jack* kJacks[3] = {&in_l, &in_r, &clk};

    VirtualKnob cutoff = VirtualKnob(0, "Cutoff")
                             .Exp(20.f, 12000.f)
                             .Ident("flt.cutoff")
                             .Help("Filter cutoff. **Sweep** it.")
                             .SeeAlso(in_r, "presets");
    /* Pot 2: the fixture's route button anchors positional "p0.1", so
     * pots 0/1 must keep their positional ids. */
    VirtualKnob drive = VirtualKnob(2, "Drive").Ident("drv");
    drive.SeeAlso(cutoff, sf.mode, clk);

    Page p0 = Page(0).Name("Time").Help("Page zero help.");
    p0.Knobs(cutoff, drive);
    const Page*   refs[1] = {&p0};
    const PageSet pages{refs, 1};

    /* Root-array button: free-form gesture key, per-gesture help. */
    static VirtualButton root_btn =
        VirtualButton("bx", "Extra")
            .Action("Long Press", "Panic + reinit")
            .Help("The rescue button.")
            .GestureHelp("Long Press", "Held for a second.");
    root_btn.SeeAlso(clk);
    static const VirtualButton* kRootBtns[1] = {&root_btn};

    /* Bank button: structured tap slot keys as "tap". */
    sf.trig.Help("Fires the voice.").GestureHelp("tap", "Fires once.");

    static const Manual kManual = Manual()
                                      .Tagline("Test tagline")
                                      .Preamble("**Preamble.**")
                                      .Section("flow", "Signal Flow", "Body text.");

    static char buf[32768];
    const uint32_t len = RenderDescriptor(buf, sizeof buf, kAutoInfo,
                                          sf.presets, &pages, nullptr, 0,
                                          kRootBtns, 1, nullptr, 0,
                                          kJacks, 3, &kManual);
    CHECK(len > 0u);
    const std::string json(buf, len);

    /* Wiring only: every manual emission path produced its key.  No
     * content, ordering, or adjacency pins — text is free to change. */
    static const char* kKeys[] = {
        "\"tagline\":", "\"pageHelp\":", "\"help\":", "\"see\":",
        "\"jacks\":",   "\"sig\":",      "\"norm\":", "\"short\":",
        "\"manual\":",  "\"preamble\":", "\"sections\":", "\"presets\":",
    };
    for (const char* k : kKeys)
        CHECK(json.find(k) != std::string::npos);
    CHECK(json.find("\"error\":") == std::string::npos);
}

static void TestManualValidation()
{
    /* SeeAlso → knob without Ident() fails the build. */
    {
        SurfaceFixture sf;
        VirtualKnob a = VirtualKnob(0, "A").Ident("a");
        VirtualKnob b = VirtualKnob(1, "B"); /* no ident */
        a.SeeAlso(b);
        Page p0{0};
        p0.Knobs(a, b);
        const Page*   refs[1] = {&p0};
        const PageSet pages{refs, 1};
        static char buf[16384];
        CHECK(IsErrorDescriptor(buf, RenderDescriptor(buf, sizeof buf,
                                                      kAutoInfo, sf.presets,
                                                      &pages, nullptr, 0)));
    }
    /* Dangling raw see id fails at Finish(). */
    {
        SurfaceFixture sf;
        VirtualKnob a = VirtualKnob(0, "A").Ident("a").SeeAlso("no.such");
        Page p0{0};
        p0.Knobs(a);
        const Page*   refs[1] = {&p0};
        const PageSet pages{refs, 1};
        static char buf[16384];
        CHECK(IsErrorDescriptor(buf, RenderDescriptor(buf, sizeof buf,
                                                      kAutoInfo, sf.presets,
                                                      &pages, nullptr, 0)));
    }
    /* GestureHelp key matching no declared gesture fails. */
    {
        SurfaceFixture sf;
        static VirtualButton bad_btn =
            VirtualButton("bx", "X")
                .Action("Tap", "Fire")
                .GestureHelp("Tp", "typo'd key");
        static const VirtualButton* kBad[1] = {&bad_btn};
        static char buf[16384];
        CHECK(IsErrorDescriptor(buf, RenderDescriptor(buf, sizeof buf,
                                                      kAutoInfo, sf.presets,
                                                      nullptr, nullptr, 0,
                                                      kBad, 1)));
    }
}

static void TestManualCapacity()
{
    RamFlash flash;
    Presets presets{g_dummy_qspi};
    Pager pager(1, 1);
    presets.Manage(pager);
    presets.Init(flash.Ops(), flash.Base());

    Manual manual;
    char ids[17][12];
    char buf[8192];
    for (uint8_t i = 0; i < 17u; ++i)
    {
        std::snprintf(ids[i], sizeof ids[i], "section-%u", i);
        manual.Section(ids[i], "Title", "Body");
        const uint32_t len = RenderDescriptor(buf, sizeof buf, kAutoInfo,
            presets, nullptr, nullptr, 0, nullptr, 0, nullptr, 0,
            nullptr, 0, &manual);
        if (i < 16u)
        {
            CHECK(!manual.Overflowed());
            CHECK_EQ(manual.NumSections(), i + 1u);
            CHECK(len > 0u && ValidJsonValue(buf, len));
            CHECK(!IsErrorDescriptor(buf, len));
            const std::string json(buf, len);
            for (uint8_t j = 0; j <= i; ++j)
                CHECK(json.find(std::string("\"id\":\"") + ids[j] + "\"")
                      != std::string::npos);
        }
        else
        {
            CHECK(manual.Overflowed());
            CHECK_EQ(manual.NumSections(), 16u);
            CHECK(IsErrorDescriptor(buf, len));
            CHECK(std::string(buf, len).find("manual: too many sections")
                  != std::string::npos);
        }

        if (i == 15u)
        {
            // Section capacity does not relax the descriptor's byte limit.
            char small[512];
            const uint32_t n = RenderDescriptor(small, sizeof small, kAutoInfo,
                presets, nullptr, nullptr, 0, nullptr, 0, nullptr, 0,
                nullptr, 0, &manual);
            CHECK(IsErrorDescriptor(small, n));
            CHECK(std::string(small, n).find("descriptor buffer overflow")
                  != std::string::npos);
        }
    }
}

static void TestPagerVisibility()
{
    RamFlash flash;
    Presets presets{g_dummy_qspi};
    Pager pager(2, 4);
    const float phys[4] = {};
    for (uint8_t pg = 0; pg < 2u; ++pg)
        for (uint8_t p = 0; p < 4u; ++p)
            pager.SetStored(pg, p, (pg * 4u + p) / 8.0f, phys);
    presets.Manage(pager);
    presets.Init(flash.Ops(), flash.Base());

    VirtualKnob shared(0, "Shared");
    VirtualKnob active = VirtualKnob(1, "Active").SeeAlso("spare");
    VirtualKnob spare = VirtualKnob(2, "Unused").Ident("spare");
    Page p0 = Page(0).Knobs(shared);
    Page p1 = Page(1).Knobs(shared, active, spare);
    Page outside = Page(7).HidePot(1);
    const Page* refs[] = {nullptr, &p1, &outside, &p0};
    const PageSet pages{refs, 4};

    auto render = [&]() {
        char buf[8192];
        const uint32_t len = RenderDescriptor(buf, sizeof buf, kAutoInfo,
                                              presets, &pages, nullptr, 0);
        CHECK(len > 0u && ValidJsonValue(buf, len));
        CHECK(!IsErrorDescriptor(buf, len));
        return std::string(buf, len);
    };
    const std::string before = render();
    CHECK(before.find("\"hidden\"") == std::string::npos);
    const auto hash = presets.LiveSchemaHash();
    uint8_t saved[32], after[32];
    CHECK_EQ(presets.SerializeLive(saved, sizeof saved), sizeof saved);

    // Shared, explicitly declared, and undeclared positions can all hide.
    p1.HidePot(0).HidePot(2).HidePot(3).HidePot(255);
    CHECK(!p1.PotHidden(255));
    CHECK(!p1.PotHidden(1));
    p1.HidePot(7);
    CHECK(p1.PotHidden(7));
    p1.HidePot(7, false);
    CHECK(!p1.PotHidden(7));
    std::string hidden = render();
    for (uint8_t pg = 0; pg < 2u; ++pg)
        for (uint8_t p = 0; p < 4u; ++p)
        {
            char position[32];
            std::snprintf(position, sizeof position, "\"page\":%u,\"pot\":%u,", pg, p);
            const size_t start = hidden.find(position);
            CHECK(start != std::string::npos);
            if (start == std::string::npos) continue;
            const size_t end = hidden.find("{\"id\":", start);
            const bool is_hidden = hidden.substr(start, end - start)
                                       .find("\"hidden\":true") != std::string::npos;
            CHECK(is_hidden == (pg == 1u && p != 1u));
        }
    // Removing just the new hints recovers the full original descriptor:
    // same ids, offsets, defaults, types, references, and schema hash.
    const std::string hint = ",\"hidden\":true";
    for (size_t pos; (pos = hidden.find(hint)) != std::string::npos;)
        hidden.erase(pos, hint.size());
    CHECK(hidden == before);
    CHECK_EQ(presets.LiveSchemaHash(), hash);
    CHECK_EQ(presets.LiveSize(), sizeof saved);
    CHECK_EQ(presets.SerializeLive(after, sizeof after), sizeof after);
    CHECK(std::memcmp(saved, after, sizeof saved) == 0);

    // Old preset bytes still restore the hidden slots exactly.
    pager.SetStored(1, 2, 0.1f, phys);
    CHECK(presets.DeserializeLive(saved, sizeof saved));
    CHECK_EQ(presets.SerializeLive(after, sizeof after), sizeof after);
    CHECK(std::memcmp(saved, after, sizeof saved) == 0);
    p1.HidePot(0, false).HidePot(2, false).HidePot(3, false);
    CHECK(render() == before);
}


static void TestManualHashStability()
{
    SurfaceFixture sf;
    static char b1[16384], b2[32768];
    const uint32_t len1 = RenderDescriptor(b1, sizeof b1, kAutoInfo,
                                           sf.presets, nullptr, nullptr, 0);
    CHECK(len1 > 0u);
    const uint32_t hash_before = sf.presets.LiveSchemaHash();

    /* Decorate everything decoratable; state shape untouched. */
    static const char* kL[4] = {"A", "B", "C", "D"};
    sf.mode.Ident("set.mode").Name("Mode").Labels(kL).Help("Mode help.");
    sf.bright.Help("Bright help.");
    sf.bip.Ident("set.bip").Help("Bip help.");
    sf.settings.Page(0).Help("Page help.");
    sf.trig.Help("Trig help.").GestureHelp("tap", "Tap help.");

    static const Manual kManual =
        Manual().Tagline("T").Preamble("P").Section("s", "S", "B");
    const uint32_t len2 = RenderDescriptor(b2, sizeof b2, kAutoInfo,
                                           sf.presets, nullptr, nullptr, 0,
                                           nullptr, 0, nullptr, 0,
                                           nullptr, 0, &kManual);
    CHECK(len2 > len1);
    CHECK_EQ(sf.presets.LiveSchemaHash(), hash_before);

    /* The emitted schemaHash and every component hash are byte-identical:
     * prose lives only in the descriptor, never in any SchemaHash(). */
    const std::string j1(b1, len1), j2(b2, len2);
    const size_t h1 = j1.find("\"schemaHash\":");
    const size_t h2 = j2.find("\"schemaHash\":");
    CHECK(h1 != std::string::npos && h2 != std::string::npos);
    CHECK(j1.substr(h1, j1.find(',', h1) - h1)
          == j2.substr(h2, j2.find(',', h2) - h2));
}

/* Ordering independence: defs decode from a factory image captured
 * before any preset load, so a render taken after a load is
 * byte-identical to one taken at factory state. */
static void TestDescriptorBuildResult()
{
    SurfaceFixture sf;
    char buf[16384];
    bool succeeded = false;
    auto render = [&](char* out, size_t cap, const PageSet* pages = nullptr) {
        return RenderDescriptor(out, cap, kAutoInfo, sf.presets, pages,
            nullptr, 0, nullptr, 0, nullptr, 0, nullptr, 0, nullptr,
            nullptr, 0, &succeeded);
    };
    const uint32_t good = render(buf, sizeof buf);
    CHECK(succeeded && good > 0u);
    CHECK(!IsErrorDescriptor(buf, good));
    VirtualKnob knob = VirtualKnob(0, "Invalid").SeeAlso("missing-id");
    Page page = Page(0).Knobs(knob);
    const Page* refs[] = {&page};
    const PageSet pages{refs, 1};
    const uint32_t bad = render(buf, sizeof buf, &pages);
    CHECK(bad > 0u); // error JSON is still useful at startup
    CHECK(IsErrorDescriptor(buf, bad));
    CHECK(!succeeded); // but must not replace a working runtime descriptor
    CHECK(render(buf, sizeof buf) == good);
    CHECK(succeeded); // retry recovers; failure does not latch in the builder
    char small[512];
    const uint32_t overflow = render(small, sizeof small);
    CHECK(IsErrorDescriptor(small, overflow));
    CHECK(!succeeded);
    char tiny[1];
    CHECK_EQ(render(tiny, sizeof tiny), 0u);
    CHECK(!succeeded);
}

static void TestFactoryDefaultsImage()
{
    SurfaceFixture sf;

    static char b1[16384];
    const uint32_t len1 = RenderDescriptor(b1, sizeof b1, kAutoInfo,
                                           sf.presets, nullptr, nullptr, 0);
    CHECK(len1 > 0u);

    static uint8_t img[kPresetBlobCapacity];
    const size_t n = sf.presets.SerializeLive(img, sizeof img);
    CHECK_EQ(n, sf.presets.LiveSize());

    /* Simulate BootLoad: move live state away from factory. */
    static const float kPhys[8] = {};
    sf.pager.SetStored(0, 0, 0.9f, kPhys);

    static char b2[16384];
    const uint32_t len2 = RenderDescriptor(b2, sizeof b2, kAutoInfo,
                                           sf.presets, nullptr, nullptr, 0,
                                           nullptr, 0, nullptr, 0,
                                           nullptr, 0, nullptr, img, n);
    CHECK_EQ(len2, len1);
    CHECK(std::memcmp(b1, b2, len1) == 0);

    /* Without the image the moved value leaks into def. */
    static char b3[16384];
    const uint32_t len3 = RenderDescriptor(b3, sizeof b3, kAutoInfo,
                                           sf.presets, nullptr, nullptr, 0);
    CHECK(len3 != len1 || std::memcmp(b1, b3, len1) != 0);

    /* Truncated image fails loudly. */
    static char b4[16384];
    CHECK(IsErrorDescriptor(b4, RenderDescriptor(b4, sizeof b4, kAutoInfo,
                                                 sf.presets, nullptr,
                                                 nullptr, 0, nullptr, 0,
                                                 nullptr, 0, nullptr, 0,
                                                 nullptr, img, 2u)));
}

/* ── Buttons + custom-component meta ──────────────────────────────── */

static void TestButtonsEmission()
{
    /* Controls refs must resolve against emitted fields (Finish()
     * validates them), so the fixture self-describes the two targets. */
    struct ModeComp : TestComp<2>
    {
        ModeComp() : TestComp<2>(0x77777777u) {}
        bool Describe(ComponentWriter& w) const override
        {
            bool ok = w.Field("mode.source", "Source", 0, FieldType::Enum,
                              0.f, "{\"kind\":\"enum\"}", 3);
            ok &= w.Field("mode.sub", "Sub", 1, FieldType::Enum, 0.f,
                          "{\"kind\":\"enum\"}", 2);
            return ok;
        }
    };

    RamFlash flash;
    Presets  presets{g_dummy_qspi};
    ModeComp comp;
    presets.Manage(comp);
    presets.Init(flash.Ops(), flash.Base());

    using B = VirtualButton;
    /* One of each role, plus multiple actions and controls on the
     * state button — covers every JSON branch. */
    static constexpr B kButtons[] = {
        B("b1", "Pager")
            .Role(B::Role::Modal)
            .Action("tap", "Next Page")
            .Action("hold+knob", "Record Lock"),
        B("b2", "Source")
            .Role(B::Role::State)
            .Action("tap", "Cycle")
            .Controls("mode.source", B::Action::Cycle)
            .Controls("mode.sub", B::Action::Toggle),
    };

    static const B* kButtonRefs[2] = {&kButtons[0], &kButtons[1]};

    static char buf[8192];
    const uint32_t len = RenderDescriptor(
        buf, sizeof buf,
        {"btnmod", "Buttons", "0.0.1", "gitbtn", "0.1.0", "v1"},
        presets, nullptr, nullptr, 0, kButtonRefs, 2);
    CHECK(len > 0u);
    const std::string json(buf, len);

    /* Top-level array present, in declared order. */
    const auto btn = json.find("\"buttons\":[");
    CHECK(btn != std::string::npos);
    /* Components must precede buttons — buttons is a root-level sibling
     * emitted after "components" closes. */
    CHECK(json.find("\"components\":") < btn);

    /* Modal button: role wire-name, actions array, no controls key. */
    CHECK(json.find("\"id\":\"b1\",\"name\":\"Pager\",\"role\":\"modal\"")
          != std::string::npos);
    CHECK(json.find("\"gesture\":\"tap\",\"label\":\"Next Page\"")
          != std::string::npos);
    CHECK(json.find("\"gesture\":\"hold+knob\",\"label\":\"Record Lock\"")
          != std::string::npos);
    const auto b1 = json.find("\"id\":\"b1\"");
    const auto b2 = json.find("\"id\":\"b2\"");
    CHECK(b1 != std::string::npos && b2 != std::string::npos && b1 < b2);
    /* Modal button must NOT emit a controls key. */
    CHECK(json.find("\"controls\":", b1) > b2);

    /* State button: controls array with cycle/toggle action names. */
    CHECK(json.find("\"role\":\"state\"") != std::string::npos);
    CHECK(json.find("\"field\":\"mode.source\",\"action\":\"cycle\"")
          != std::string::npos);
    CHECK(json.find("\"field\":\"mode.sub\",\"action\":\"toggle\"")
          != std::string::npos);

    /* Passing count == 0 must omit the key entirely. */
    static char buf2[8192];
    const uint32_t len2 = RenderDescriptor(
        buf2, sizeof buf2,
        {"btnmod", "Buttons", "0.0.1", "gitbtn", "0.1.0", "v1"},
        presets, nullptr, nullptr, 0, kButtonRefs, 0);
    CHECK(len2 > 0u);
    CHECK(std::string(buf2, len2).find("\"buttons\"") == std::string::npos);

    /* count > 0 with a null pointer is a misuse — descriptor fails. */
    static char buf3[8192];
    const uint32_t len3 = RenderDescriptor(
        buf3, sizeof buf3,
        {"btnmod", "Buttons", "0.0.1", "gitbtn", "0.1.0", "v1"},
        presets, nullptr, nullptr, 0, nullptr, 2);
    CHECK(IsErrorDescriptor(buf3, len3));
}

static void TestRootButtonGestures()
{
    SurfaceFixture sf;
    using B = VirtualButton;
    static const char* kLabels[] = {"Off", "On"};
    const struct
    {
        B button;
        const char* actions;
    } cases[] = {
        {B("root.tap", "Trigger")
             .Tap(+[](void*) {}, "Fire")
             .GestureHelp("tap", "Fire once."),
         R"("actions":[{"gesture":"tap","label":"Fire","help":"Fire once."}])"},
        {B("root.hold", "Reset")
             .Hold(600, +[](void*) {}, "Reset")
             .GestureHelp("hold", "Restore defaults."),
         R"("actions":[{"gesture":"hold","label":"Reset","help":"Restore defaults."}])"},
        {B("root.mixed", "Mode")
             .Selector(kLabels)
             .Tap(B::Action::Toggle)
             .HoldSet(600, 0)
             .GestureHelp("hold", "Turn off.")
             .Action("hold+knob", "Record")
             .GestureHelp("hold+knob", "Record motion."),
         R"("actions":[{"gesture":"tap","label":"Toggle Off / On"},{"gesture":"hold","label":"Set Off","help":"Turn off."},{"gesture":"hold+knob","label":"Record","help":"Record motion."}])"},
        {B("root.legacy", "Lock")
             .Action("Long Press", "Record")
             .GestureHelp("Long Press", "Record motion."),
         R"("actions":[{"gesture":"Long Press","label":"Record","help":"Record motion."}])"},
        /* Root metadata must not invent the bank's implicit tap. */
        {B("root.bare", "Mode").Selector(kLabels), nullptr},
    };

    for (const auto& c : cases)
    {
        const B* refs[] = {&c.button};
        char buf[16384];
        const uint32_t len = RenderDescriptor(
            buf, sizeof buf, kAutoInfo, sf.presets,
            nullptr, nullptr, 0, refs, 1);
        CHECK(len > 0u);
        CHECK(!IsErrorDescriptor(buf, len));
        const std::string json(buf, len);
        const auto start = json.find("\"buttons\":[");
        CHECK(start != std::string::npos);
        if (start == std::string::npos) continue;
        const auto root = json.substr(start);
        if (c.actions)
            CHECK(root.find(c.actions) != std::string::npos);
        else
            CHECK(root.find("\"actions\":") == std::string::npos);
    }
}

/** Custom Serializable that emits per-kind metadata via ComponentWriter::Meta
 *  — the pattern the ParamLock describer uses. */
template <size_t N>
struct MetaComp : TestComp<N>
{
    explicit MetaComp(uint32_t hash) : TestComp<N>(hash) {}

    bool Describe(ComponentWriter& w) const override
    {
        w.Kind("param_locks").Label("Param Locks");
        bool ok = w.Meta("slots", "12");
        ok &= w.Meta("slotSize", "1031");
        ok &= w.Meta("layout",
                     "{\"activeOff\":0,\"lengthOff\":1,"
                     "\"baseOff\":3,\"bufOff\":7}");
        return ok;
    }
};

static void TestComponentMeta()
{
    RamFlash    flash;
    Presets     presets{g_dummy_qspi};
    MetaComp<4> locks{0x8888ABCDu};
    presets.Manage(locks);
    presets.Init(flash.Ops(), flash.Base());

    static char buf[8192];
    const uint32_t len = RenderDescriptor(
        buf, sizeof buf,
        {"metamod", "Meta", "0.0.1", "gitmeta", "0.1.0", "v1"},
        presets, nullptr, nullptr, 0);
    CHECK(len > 0u);
    const std::string json(buf, len);

    /* Meta keys land between the header and (absent) fields array. */
    CHECK(json.find("\"kind\":\"param_locks\"") != std::string::npos);
    CHECK(json.find("\"name\":\"Param Locks\"") != std::string::npos);
    CHECK(json.find("\"slots\":12") != std::string::npos);
    CHECK(json.find("\"slotSize\":1031") != std::string::npos);
    CHECK(json.find("\"layout\":{\"activeOff\":0,\"lengthOff\":1,"
                    "\"baseOff\":3,\"bufOff\":7}") != std::string::npos);
    /* No fields key emitted — MetaComp writes none. */
    CHECK(json.find("\"fields\":") == std::string::npos);

    /* An empty raw_json would emit `"key":` with no value — must fail
     * (not silently ship an invalid descriptor). */
    struct EmptyMeta : TestComp<4>
    {
        EmptyMeta() : TestComp<4>(0xAAAAAAAAu) {}
        bool Describe(ComponentWriter& w) const override
        {
            w.Kind("param_locks");
            return w.Meta("slots", "");
        }
    };
    {
        RamFlash flashE;
        Presets  presetsE{g_dummy_qspi};
        EmptyMeta em;
        presetsE.Manage(em);
        presetsE.Init(flashE.Ops(), flashE.Base());
        static char bufE[8192];
        CHECK(IsErrorDescriptor(bufE, RenderDescriptor(bufE, sizeof bufE,
                                                       {"m", "m", "0", "g",
                                                        "s", "v1"},
                                                       presetsE, nullptr,
                                                       nullptr, 0)));
    }

    /* Meta after a field is malformed JSON — must fail the build. */
    struct BadOrder : TestComp<4>
    {
        BadOrder() : TestComp<4>(0x99999999u) {}
        bool Describe(ComponentWriter& w) const override
        {
            w.Kind("param_locks");
            bool ok = w.Field("x", "X", 0, FieldType::F32, 0.f);
            /* Post-Field meta must latch failure, not silently no-op. */
            w.Meta("slots", "12");
            return ok && w.Ok();
        }
    };
    RamFlash flash2;
    Presets  presets2{g_dummy_qspi};
    BadOrder bad;
    presets2.Manage(bad);
    presets2.Init(flash2.Ops(), flash2.Base());
    static char buf2[8192];
    CHECK(IsErrorDescriptor(buf2, RenderDescriptor(buf2, sizeof buf2,
                                                   {"m", "m", "0", "g",
                                                    "s", "v1"},
                                                   presets2, nullptr,
                                                   nullptr, 0)));
}

static void TestJsonCheck()
{
    CHECK(ValidJsonValue("0"));
    CHECK(ValidJsonValue("12"));
    CHECK(ValidJsonValue("-1.5e3"));
    CHECK(ValidJsonValue("1.25"));
    CHECK(ValidJsonValue("\"str\""));
    CHECK(ValidJsonValue("\"a\\\"b\\u00ff\\n\""));
    CHECK(ValidJsonValue("true"));
    CHECK(ValidJsonValue("false"));
    CHECK(ValidJsonValue("null"));
    CHECK(ValidJsonValue("{}"));
    CHECK(ValidJsonValue("[]"));
    CHECK(ValidJsonValue("{\"a\":1,\"b\":[1,2,{\"c\":\"d\"}],\"e\":true}"));
    CHECK(ValidJsonValue(" { \"a\" : [ 1 , 2 ] } "));
    CHECK(ValidJsonValue("[[[[[[[[1]]]]]]]]"));

    CHECK(!ValidJsonValue(nullptr));
    CHECK(!ValidJsonValue(""));
    CHECK(!ValidJsonValue("zu"));
    CHECK(!ValidJsonValue("{\"activeOff\":zu,\"lengthOff\":zu}"));
    CHECK(!ValidJsonValue("01"));
    CHECK(!ValidJsonValue("1."));
    CHECK(!ValidJsonValue("-"));
    CHECK(!ValidJsonValue("+1"));
    CHECK(!ValidJsonValue("1e"));
    CHECK(!ValidJsonValue("\"unterminated"));
    CHECK(!ValidJsonValue("\"bad\\x\""));
    CHECK(!ValidJsonValue("{\"a\":}"));
    CHECK(!ValidJsonValue("{\"a\":1,}"));
    CHECK(!ValidJsonValue("{a:1}"));
    CHECK(!ValidJsonValue("{\"a\":1"));
    CHECK(!ValidJsonValue("[1,]"));
    CHECK(!ValidJsonValue("[1 2]"));
    CHECK(!ValidJsonValue("{}extra"));
    CHECK(!ValidJsonValue("12 34"));
    CHECK(!ValidJsonValue("[[[[[[[[[[[[[[[[[[1]]]]]]]]]]]]]]]]]]"));
}

static void TestDescriptorJsonValidation()
{
    struct ZuMeta : TestComp<4>
    {
        ZuMeta() : TestComp<4>(0xBBBB0001u) {}
        bool Describe(ComponentWriter& w) const override
        {
            w.Kind("param_locks");
            return w.Meta("slotSize", "zu");
        }
    };
    {
        RamFlash flash;
        Presets  presets{g_dummy_qspi};
        ZuMeta   c;
        presets.Manage(c);
        presets.Init(flash.Ops(), flash.Base());
        static char buf[8192];
        CHECK(IsErrorDescriptor(buf, RenderDescriptor(buf, sizeof buf,
                                                      {"m", "m", "0", "g",
                                                       "s", "v1"},
                                                      presets, nullptr,
                                                      nullptr, 0)));
    }

    struct TruncMeta : TestComp<4>
    {
        TruncMeta() : TestComp<4>(0xBBBB0002u) {}
        bool Describe(ComponentWriter& w) const override
        {
            w.Kind("param_locks");
            return w.Meta("layout", "{\"activeOff\":0,");
        }
    };
    {
        RamFlash  flash;
        Presets   presets{g_dummy_qspi};
        TruncMeta c;
        presets.Manage(c);
        presets.Init(flash.Ops(), flash.Base());
        static char buf[8192];
        CHECK(IsErrorDescriptor(buf, RenderDescriptor(buf, sizeof buf,
                                                      {"m", "m", "0", "g",
                                                       "s", "v1"},
                                                      presets, nullptr,
                                                      nullptr, 0)));
    }

    struct TrailMeta : TestComp<4>
    {
        TrailMeta() : TestComp<4>(0xBBBB0003u) {}
        bool Describe(ComponentWriter& w) const override
        {
            w.Kind("param_locks");
            return w.Meta("slots", "12 34");
        }
    };
    {
        RamFlash  flash;
        Presets   presets{g_dummy_qspi};
        TrailMeta c;
        presets.Manage(c);
        presets.Init(flash.Ops(), flash.Base());
        static char buf[8192];
        CHECK(IsErrorDescriptor(buf, RenderDescriptor(buf, sizeof buf,
                                                      {"m", "m", "0", "g",
                                                       "s", "v1"},
                                                      presets, nullptr,
                                                      nullptr, 0)));
    }

    struct UIntMeta : TestComp<4>
    {
        UIntMeta() : TestComp<4>(0xBBBB0004u) {}
        bool Describe(ComponentWriter& w) const override
        {
            w.Kind("param_locks");
            bool ok = w.MetaUInt("slots", 12u);
            ok &= w.MetaUInt("slotSize", 1031u);
            ok &= w.MetaUInt("bufLen", 256u);
            return ok;
        }
    };
    {
        RamFlash flash;
        Presets  presets{g_dummy_qspi};
        UIntMeta c;
        presets.Manage(c);
        presets.Init(flash.Ops(), flash.Base());
        static char buf[8192];
        const uint32_t len = RenderDescriptor(buf, sizeof buf,
                                              {"m", "m", "0", "g", "s", "v1"},
                                              presets, nullptr, nullptr, 0);
        CHECK(len > 0u);
        const std::string json(buf, len);
        CHECK(json.find("\"slots\":12") != std::string::npos);
        CHECK(json.find("\"slotSize\":1031") != std::string::npos);
        CHECK(json.find("\"bufLen\":256") != std::string::npos);
    }

    {
        SurfaceFixture sf;
        static char buf[8192];
        DescriptorBuilder db(buf, sizeof buf, sf.presets);
        bool ok = db.Begin({"x", "x", "1", "g", "s", "v1"});
        ok &= db.BeginPager("perf", sf.pager);
        for (uint8_t pg = 0; pg < 3; pg++)
            for (uint8_t p = 0; p < 6; p++)
                ok &= db.PagerField(pg, p, "f", "F",
                                    (pg == 0 && p == 0) ? "{\"kind\":"
                                                        : nullptr);
        ok &= db.EndPager();
        ok &= db.Opaque("motion", sf.motion, "m");
        ok &= db.BeginSettings("settings", sf.settings);
        ok &= db.EndSettings();
        ok &= EmitFixtureButtons(db, sf);
        ok &= db.Name("name", sf.name);
        CHECK(ok);
        CHECK_EQ(db.Finish(), 0u);
    }
}

static void TestUseNames()
{
    RamFlash    flash;
    TestComp<4> a{0x0A0A0A0Au};
    TestComp<2> b{0x0B0B0B0Bu};

    /* UseNames() before any Manage(): later registrations slot in above
     * the name component. */
    Presets p1{g_dummy_qspi};
    p1.UseNames().Set("Init");
    p1.Manage(a);
    p1.Manage(b);
    p1.Init(flash.Ops(), flash.Base());
    CHECK_EQ(p1.NumManaged(), 3u);
    CHECK(p1.ManagedAt(0) == &a);
    CHECK(p1.ManagedAt(1) == &b);
    CHECK(p1.ManagedAt(2)->DescribeKind() == Serializable::DescKind::Name);

    /* UseNames() after Manage(): same final order, same schema hash. */
    Presets p2{g_dummy_qspi};
    p2.Manage(a);
    p2.Manage(b);
    p2.UseNames();
    CHECK_EQ(p2.NumManaged(), 3u);
    CHECK(p2.ManagedAt(2)->DescribeKind() == Serializable::DescKind::Name);
    CHECK_EQ(p1.LiveSchemaHash(), p2.LiveSchemaHash());
    CHECK_EQ(p1.LiveSize(), p2.LiveSize());
}

/* ── Golden vector emission ────────────────────────────────────────── */

static std::string Hex(const uint8_t* p, size_t n)
{
    static const char* d = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; i++)
    {
        s.push_back(d[p[i] >> 4]);
        s.push_back(d[p[i] & 0xF]);
    }
    return s;
}
static std::string Hex(const std::vector<uint8_t>& v)
{
    return Hex(v.data(), v.size());
}

static int EmitGolden(const char* path)
{
    FILE* f = std::fopen(path, "w");
    if (!f)
    {
        std::printf("cannot open %s\n", path);
        return 1;
    }

    std::fprintf(f, "{\n  \"crc32\": [\n");
    {
        const char*   s1 = "123456789";
        const uint8_t b2[] = {0x00, 0xFF, 0x10, 0x20};
        std::fprintf(f, "    {\"hex\": \"%s\", \"value\": %u},\n",
                     Hex(reinterpret_cast<const uint8_t*>(s1), 9).c_str(),
                     Crc32(reinterpret_cast<const uint8_t*>(s1), 9));
        std::fprintf(f, "    {\"hex\": \"%s\", \"value\": %u},\n",
                     Hex(b2, 4).c_str(), Crc32(b2, 4));
        std::fprintf(f, "    {\"hex\": \"\", \"value\": %u}\n", Crc32(nullptr, 0));
    }
    std::fprintf(f, "  ],\n  \"cobs\": [\n");
    {
        const std::vector<std::vector<uint8_t>> cases = {
            {},
            {0x00},
            {0x11, 0x22, 0x00, 0x33},
            {0x01, 0x02, 0x03},
            std::vector<uint8_t>(254, 0x41),
            std::vector<uint8_t>(300, 0x07),
        };
        for (size_t i = 0; i < cases.size(); i++)
        {
            std::vector<uint8_t> enc(CobsMaxEncoded(cases[i].size()) + 1);
            const size_t n = CobsEncode(cases[i].data(), cases[i].size(),
                                        enc.data());
            enc.resize(n);
            std::fprintf(f, "    {\"dec\": \"%s\", \"enc\": \"%s\"}%s\n",
                         Hex(cases[i]).c_str(), Hex(enc).c_str(),
                         i + 1 < cases.size() ? "," : "");
        }
    }

    /* Full stop-and-wait exchange against a fresh fixture, seq 1.. —
     * the TS client must reproduce the h2d bytes exactly and parse the
     * d2h bytes to the same values. */
    std::fprintf(f, "  ],\n  \"exchange\": [\n");
    {
        Fixture fx;
        std::vector<std::pair<std::string, std::string>> log; /* dir, hex */

        auto record = [&](Cmd cmd, const std::vector<uint8_t>& body)
        {
            std::vector<uint8_t> req, resp;
            Transact(fx, cmd, body, &req, &resp);
            log.push_back({"h2d", Hex(req)});
            log.push_back({"d2h", Hex(resp)});
        };

        record(Cmd::Hello, {});

        const auto blob = LiveBytes(fx);
        std::vector<uint8_t> begin(9);
        begin[0] = 3u;
        WrU32(begin.data() + 1, uint32_t(blob.size()));
        WrU32(begin.data() + 5, fx.presets.LiveSchemaHash());
        record(Cmd::BlobBegin, begin);

        std::vector<uint8_t> data(4 + blob.size());
        WrU32(data.data(), 0u);
        std::memcpy(data.data() + 4, blob.data(), blob.size());
        record(Cmd::BlobData, data);

        record(Cmd::BlobCommit, U32Body(Crc32(blob.data(), blob.size())));
        record(Cmd::ListSlots, {});

        std::vector<uint8_t> rd(7);
        rd[0] = 3u;
        WrU32(rd.data() + 1, 0u);
        WrU16(rd.data() + 5, static_cast<uint16_t>(kMaxBody - 14u));
        record(Cmd::ReadSlot, rd);

        for (size_t i = 0; i < log.size(); i++)
            std::fprintf(f, "    {\"dir\": \"%s\", \"hex\": \"%s\"}%s\n",
                         log[i].first.c_str(), log[i].second.c_str(),
                         i + 1 < log.size() ? "," : "");
    }

    std::fprintf(f, "  ],\n");

    /* Filesystem-block exchange (protocol §8) on the RAM-disk stack. */
    EmitFsGolden(f);

    /* Real descriptor built from real surfaces (hex-encoded JSON). */
    std::fprintf(f, "  \"descriptor\": {\n");
    {
        SurfaceFixture sf;
        bool ok = false;
        const std::string json = BuildTestDescriptor(sf, ok);
        std::fprintf(f, "    \"hex\": \"%s\",\n",
                     Hex(reinterpret_cast<const uint8_t*>(json.data()),
                         json.size()).c_str());
        std::fprintf(f, "    \"crc\": %u,\n",
                     Crc32(reinterpret_cast<const uint8_t*>(json.data()),
                           json.size()));
        std::fprintf(f, "    \"schemaHash\": %u,\n", sf.presets.LiveSchemaHash());
        std::fprintf(f, "    \"size\": %u\n",
                     unsigned(sf.presets.LiveSize()));
    }
    std::fprintf(f, "  }\n}\n");
    std::fclose(f);
    std::printf("golden vectors written to %s\n", path);
    return 0;
}

/* ── Settings load canonicalization ────────────────────────────────── */

/* Regression: Settings keeps two representations per slot (pot.stored
 * and value/value_idx).  Deserialize used to fill only one half per
 * kind and rely on the active-page Update tick to reconcile — which
 * (a) never ran for Knob/Bipolar until the page was viewed in the
 * menu, so loaded values were inaudible, and (b) ran in the WRONG
 * direction for Selectors (value_idx re-derived from stale pot.stored),
 * so viewing a page in the menu reverted the loaded selection.
 * Deserialize must leave BOTH halves canonical, immediately. */
static void TestSettingsLoadCanonicalization()
{
    SurfaceFixture sf;
    Settings&      st = sf.settings;

    /* Layout (page-major, pot order):
     *   pg0: selector(4 zones) 1B, knob 4B; pg1: brightness 4B;
     *   pg3: bipolar 4B — 13 bytes total. */
    CHECK_EQ(st.SerializedSize(), size_t(13));

    uint8_t blob[13];
    blob[0] = 3u;                              /* selector: zone 3 (default 2) */
    const float knob_v = 0.9f;                 /* knob: 0.9 (default 0.5)      */
    const float bri_t  = 1.0f;                 /* brightness norm 1 → hi=0.35  */
    const float bip_t  = 0.25f;                /* bipolar norm 0.25 → −0.5     */
    std::memcpy(blob + 1, &knob_v, 4u);
    std::memcpy(blob + 5, &bri_t,  4u);
    std::memcpy(blob + 9, &bip_t,  4u);

    CHECK(st.Deserialize(blob));

    /* Loaded values must be visible through the handles IMMEDIATELY —
     * no settings-menu visit, no Update tick required. */
    CHECK_EQ(sf.mode.Value(), uint8_t(3));
    CHECK(sf.knob.Value() == 0.9f);
    CHECK(sf.bip.Value()  == -0.5f);
    {
        const float b = sf.bright.Value();
        CHECK(b > 0.3499f && b < 0.3501f);
    }

    /* Selector pot side must be canonical (zone centre): the active-page
     * tick derives value_idx FROM pot.stored, so a stale pot side is
     * exactly the bug that reverted loaded selections in the menu. */
    CHECK(st.StoredNormAt(0, 0) == 0.875f);    /* (3 + 0.5) / 4 */

    /* Update ticks with the menu INACTIVE (pending re-arm included)
     * must not disturb the loaded state. */
    static const float kPhys[kNumPots] = {};
    for (uint32_t i = 0; i < 3u; i++) st.Update(kPhys, 100u + 16u * i);
    CHECK_EQ(sf.mode.Value(), uint8_t(3));
    CHECK(sf.knob.Value() == 0.9f);
    CHECK(sf.bip.Value()  == -0.5f);

    /* Round-trip idempotence: serialize back → byte-identical blob. */
    uint8_t out[13] = {};
    st.Serialize(out);
    CHECK(std::memcmp(out, blob, sizeof blob) == 0);

    /* Hostile live-push bytes: out-of-range selector index clamps to
     * the last zone; NaN floats land at 0 instead of poisoning the
     * catch/render math. */
    blob[0] = 200u;
    const uint32_t kQnan = 0x7FC00000u;
    std::memcpy(blob + 1, &kQnan, 4u);
    CHECK(st.Deserialize(blob));
    CHECK_EQ(sf.mode.Value(), uint8_t(3));     /* 4 zones → clamp to 3 */
    CHECK(sf.knob.Value() == 0.0f);
    CHECK(st.StoredNormAt(0, 1) == 0.0f);
    const uint8_t zone = 1;
    CHECK(st.SetSerializedField(0, &zone, 1, kPhys));
    CHECK_EQ(sf.mode.Value(), zone);
    CHECK(st.SetSerializedField(1, reinterpret_cast<const uint8_t*>(&knob_v), 4, kPhys));
    CHECK(sf.knob.Value() == knob_v);
    CHECK(!st.SetSerializedField(2, blob, 4, kPhys));
    CHECK(!st.SetSerializedField(0, blob, 1, kPhys)); // invalid zone

}

/* Pager::GoToPage — direct page addressing for "home"-style gestures.
 * The contract mirrors the cyclic advance inside Update(): the destination
 * page's catch is re-armed, so landing on a page can never make a pot jump
 * its parameter. */
static void TestPagerGoToPage()
{
    struct FakeButton : IButton
    {
        bool  pressed = false;
        bool  Pressed() const override { return pressed; }
        bool  RisingEdge() override { return false; }
        bool  FallingEdge() override { return false; }
        float TimeHeldMs() const override { return 0.0f; }
    } button;

    Pager pager(button, 3, 2);

    /* Seed every page CAUGHT: SetStored with the pot already sitting on the
     * value takes InitCatch's proximity path.  Starting caught is what makes
     * the assertions below discriminate — a jump that forgot to re-arm would
     * leave them caught, and each check would catch it. */
    const float on_stored[2] = {0.10f, 0.90f};
    for (uint8_t pg = 0; pg < 3u; pg++)
    {
        pager.SetStored(pg, 0, 0.10f, on_stored);
        pager.SetStored(pg, 1, 0.90f, on_stored);
    }
    CHECK(pager.Caught(0));
    CHECK(pager.Caught(1));

    /* The pots have since been turned well away from every stored value —
     * precisely the situation catch exists to defend against. */
    const float moved[2] = {0.90f, 0.10f};

    /* Non-adjacent jump: the cyclic advance could never reach 2 from 0 in a
     * single step, so this exercises real direct addressing. */
    pager.GoToPage(2, moved);
    CHECK_EQ(pager.Page(), uint8_t{2});
    CHECK(!pager.Caught(0));
    CHECK(!pager.Caught(1));

    /* Jump home — likewise re-arms rather than letting page 0's stale
     * caught state hand the pots straight to the parameters. */
    pager.GoToPage(0, moved);
    CHECK_EQ(pager.Page(), uint8_t{0});
    CHECK(!pager.Caught(0));
    CHECK(!pager.Caught(1));

    /* Out of range is ignored — neither the page nor catch state moves. */
    pager.Update(on_stored, 1);           /* settle page 0 back to caught */
    CHECK(pager.Caught(0));
    pager.GoToPage(3, moved);
    CHECK_EQ(pager.Page(), uint8_t{0});
    CHECK(pager.Caught(0));

    /* Re-issuing the jump on the page already showing still re-arms catch.
     * This is exactly why a caller driven by a held gesture must
     * edge-trigger: firing it every frame of a hold would leave the pots
     * permanently uncaught. */
    pager.GoToPage(0, moved);
    CHECK(!pager.Caught(0));

    /* Button-gesture state is untouched: an advance already latched from a
     * release still applies on the next Update().  Gestures that involve
     * the pager's own button must pair the jump with ConsumeButton(). */
    button.pressed = true;
    pager.PollButtons(2, false);
    button.pressed = false;
    pager.PollButtons(3, false);          /* falling edge → advance latched */
    pager.GoToPage(0, moved);
    CHECK_EQ(pager.Page(), uint8_t{0});
    pager.Update(moved, 4);
    CHECK_EQ(pager.Page(), uint8_t{1});
}

static void TestDiagnosticsIntegration()
{
    Fixture fx;
    Diagnostics debug;
    debug.Info("Early boot");
    CHECK(fx.link.Extend(debug));
    CHECK(!fx.link.Extend(debug)); // duplicate command block is rejected
    auto info = Transact(fx, Cmd::DiagInfo, U32Body(42));
    CHECK(info.ok && info.body.size() == 32);
    CHECK_EQ(RdU32(info.body.data() + 3), 42u);
    auto slots = Transact(fx, Cmd::ListSlots, {});
    CHECK(slots.ok && slots.body[1] == Presets::kNumSlots);
    TestSetLive(fx); // diagnostics never consumes preset staging storage
    TestGetLive(fx);

    LoopTransport transport;
    HostLink bare(transport, HostLink::Info{"diag", "Diagnostics", "1", "test", "test", 2, 0});
    CHECK(bare.Extend(debug));
    auto call = [&](Cmd cmd) {
        uint8_t dec[kMaxDecoded], wire[kMaxWire];
        FrameWriter w(dec); w.Begin(uint8_t(cmd), 99);
        const size_t n = w.Encode(wire);
        transport.Inject(wire, n); transport.tx.clear(); bare.Poll(0);
        FrameParser parser; ParsedFrame f{}; std::vector<uint8_t> body;
        for (auto b : transport.tx) if (parser.Push(b, f)) {
            CHECK(f.ok); body.assign(f.body, f.body + f.len);
        }
        CHECK(!body.empty());
        return body;
    };
    auto hello = call(Cmd::Hello);
    CHECK_EQ(hello[3], 0u); CHECK_EQ(hello[4], 255u);
    CHECK_EQ(RdU32(hello.data() + 17), 0u);
    CHECK_EQ(RdU16(hello.data() + 35), 0u);
    CHECK(call(Cmd::ListSlots) == std::vector<uint8_t>({0, 0}));
    for (auto cmd : {Cmd::ReadSlot, Cmd::BlobBegin, Cmd::BlobData, Cmd::BlobCommit,
                     Cmd::EraseSlot, Cmd::GetLive, Cmd::SaveToSlot, Cmd::LoadFromSlot})
        CHECK_EQ(call(cmd)[0], uint8_t(Status::Unsupported));
}

/* ── Main ──────────────────────────────────────────────────────────── */

static void TestMidiSettingsPages()
{
    alchemy::midi::MonoOptions disabled; disabled.channel=0;
    CHECK_EQ(disabled.Listening().channel_mask,0u);
    CHECK_EQ(disabled.Part().listen.channel_mask,0u);
    alchemy::midi::MonoOptions merge;
    merge.pitch_gate=0; CHECK(!merge.Merge().midi_attacks && merge.Merge().cv_attacks);
    merge.pitch_gate=1; CHECK(merge.Merge().midi_attacks && !merge.Merge().cv_attacks);
    AlchemyLab hw;
    Settings settings(hw);
    settings.Page(0).Pot(0).Knob().Default(.25f);
    const auto legacy_hash=settings.SchemaHash();
    alchemy::midi::MonoSettings midi;
    CHECK(!midi.Attach(settings,kSettingsMaxPages-1));
    CHECK_EQ(settings.NumPages(),1u);
    CHECK(midi.Attach(settings,6));
    CHECK_EQ(settings.NumPages(),8u);
    CHECK_EQ(settings.SerializedSize(),25u);
    Presets descriptor_presets(hw.seed.qspi);
    descriptor_presets.Manage(settings);
    char eight_page_json[8192];
    DescriptorBuilder descriptor(eight_page_json, sizeof(eight_page_json), descriptor_presets);
    CHECK(descriptor.Begin({"eight_pages", "Eight pages", "test", "test", "test", "v2"}));
    CHECK(descriptor.BeginSettings("settings", settings));
    char ids[kSettingsMaxPages][kNumPots][16] = {};
    for (uint8_t page = 0; page < settings.NumPages(); ++page) {
        for (uint8_t pot = 0; pot < kNumPots; ++pot) {
            if (!Settings::PersistedBytesFor(settings.KindAt(page, pot))) continue;
            std::snprintf(ids[page][pot], sizeof(ids[page][pot]), "s.%u.%u", page, pot);
            CHECK(descriptor.SettingsField(page, pot, ids[page][pot], ids[page][pot], nullptr));
        }
    }
    CHECK(descriptor.EndSettings());
    CHECK(descriptor.Finish() > 0);
    CHECK(std::strstr(eight_page_json, "\"page\":7") != nullptr);
    CHECK(settings.SchemaHash()!=legacy_hash);
    CHECK(midi.Read().Valid());
    std::vector<uint8_t> image(settings.SerializedSize());
    settings.Serialize(image.data());
    for (uint8_t channel=0;channel<18;++channel) {
        midi.channel.Default(channel);
        CHECK(midi.Read().Valid());
        const auto mask=midi.Read().Listening().channel_mask;
        CHECK_EQ(mask,channel==0 ? 0u : channel==1 ? 65535u : 1u<<(channel-2));
    }
    CHECK(settings.Deserialize(image.data()));
    CHECK_EQ(midi.channel.Value(),1u);
    CHECK(midi.Read().Part().listen.channel_mask==65535u);
    for (uint8_t slide=0;slide<5;++slide) {
        midi.slide.Default(slide);
        CHECK((alchemy::midi::NotePart<1,16>::Validate(midi.Read().Part())));
    }
    auto invalid=midi.Read(); invalid.channel=255;
    CHECK(!invalid.Valid()); CHECK_EQ(invalid.Part().listen.channel_mask,0u);
    CHECK(invalid.Merge().pitch==alchemy::midi::PitchMerge::Cv);
}

int main(int argc, char** argv)
{
    if (argc == 3 && std::string(argv[1]) == "--emit-golden")
        return EmitGolden(argv[2]);

    TestMidiSettingsPages();
    TestDiagnosticsIntegration();
    TestCrc32();
    TestCobs();
    TestFrameRoundtrip();
    TestDescriptorReplacement();
    TestReceiveSession();

    {
        Fixture fx;
        TestHello(fx);
        TestDescriptorChunks(fx);
        TestGetLive(fx);
        TestFastMirror();
        TestSetLive(fx);
        TestSlotWriteReadList(fx);
        TestErrorPaths(fx);
        TestReboot(fx);
    }
    TestTornWrite();
    TestDescriptorBuilder();
    TestSettingsGesturesEmission();
    TestSettingsUseLocksDescriptor();
    TestPageColors();
    TestAutoDescribe();
    TestSelectorDisplayHints();
    TestAutoDescribeGenericAndOverrides();
    TestManualEmission();
    TestManualValidation();
    TestManualHashStability();
    TestManualCapacity();
    TestPagerVisibility();
    TestFactoryDefaultsImage();
    TestDescriptorBuildResult();
    TestButtonsEmission();
    TestRootButtonGestures();
    TestComponentMeta();
    TestJsonCheck();
    TestDescriptorJsonValidation();
    TestUseNames();
    TestSettingsLoadCanonicalization();
    TestPagerGoToPage();

    RunParamLockTests(g_checks, g_failures);
    RunButtonTests(g_checks, g_failures);
    RunSelectorTests(g_checks, g_failures);
    RunPagerNavTests(g_checks, g_failures);
    RunFsTests(g_checks, g_failures);
    RunControlLoopTests(g_checks, g_failures);

    std::printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
