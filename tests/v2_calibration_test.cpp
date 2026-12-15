#include "alchemy/hw/v2_calibration_runner.h"
#include <cassert>
#include <cstdio>
#include <limits>
#include <initializer_list>

using namespace alchemy;

constexpr V2CalUid device{{1, 2, 3}};

struct Rig : V2ScanCalIo {
    enum Fault { None, Dead, Reversed, Noisy, Bias, Clip, Nonlinear, SwitchClosed,
                 SwitchOpen, Bridge, BadReference, IoError, Cancel, VerifyDrift,
                 BufferHeadroom, Curved, PoorPrediction, Stuck, ZeroDrift } fault = None;
    bool paired = false;
    bool connected[6] = {};
    uint16_t codes[6] = {2048,2048,2048,2048,2048,2048};
    uint32_t writes = 0;
    bool swept = false;
    bool Reference(float& v) override { v = fault == BadReference ? 0 : 3.27f; return true; }
    bool AllOff() override { for (bool& c : connected) c = false; return true; }
    bool Write(uint8_t j, uint16_t c) override {
        // Both sweep schedules finish the first fit at full scale.
        if (j == 0 && codes[j] == 4095) swept = true;
        ++writes; codes[j] = c; return fault != IoError;
    }
    bool Connect(uint8_t j) override { connected[j] = true; return true; }
    bool Wait(uint32_t) override { return fault != Cancel; }
    bool Cancelled() const override { return fault == Cancel; }
    bool Capture(uint8_t j, uint32_t n, V2CalSamples& s) override {
        double v = 0;
        for (uint8_t source = 0; source < 6; ++source) {
            const bool on = connected[source] || (fault == SwitchClosed && source == 0);
            if (!on || (fault == SwitchOpen && source == 0)) continue;
            if (source == j || (paired && source == 5-j) || (fault == Bridge && j == 1 && source == 0)) {
                v = 5.03 - codes[source] * 0.00245;
                if (fault == BufferHeadroom && source >= 4)
                    v = std::fmax(-4.47, std::fmin(4.90, v));
                if (source == 0) {
                    if (fault == Curved || (fault == PoorPrediction && codes[source] % 32 == 0))
                        v += 0.005 * std::sin(codes[source] / 103.);
                    if (fault == Dead) v = 0;
                    if (fault == Reversed) v = -v;
                    if (fault == Clip) v = std::fmax(-2.0, std::fmin(2.0, v));
                    if (fault == Nonlinear) v += 0.4 * std::sin(codes[source] / 250.0);
                    if (fault == VerifyDrift && swept) v += 0.3;
                }
            }
        }
        if (fault == ZeroDrift && j == 2 && n == 128 && writes) v += 0.01;
        s = {};
        for (uint32_t i = 0; i < n; ++i) {
            const double bias = fault == Bias && j == 0 ? 2.3 : 1.66;
            double raw = (bias - v * 0.165) / 3.27 * 65535;
            if (fault != Stuck)
                raw += (i % 2 ? 1 : -1) * (fault == Noisy && j == 0 ? 500 : 2);
            s.Add(static_cast<uint16_t>(std::fmax(0.0, std::fmin(65535.0, raw))));
        }
        return true;
    }

    bool CaptureAll(uint32_t settle, uint32_t n, V2CalSamples (&samples)[6]) override {
        if (!Wait(settle)) return false;
        for (uint8_t j = 0; j < 6; ++j)
            if (!Capture(j, n, samples[j])) return false;
        return true;
    }
};

static void TestScanCalibration()
{
    V2Calibration base{};
    V2DacCorrection correction{};
    V2CalReport report{};
    for (bool paired : {false, true}) {
        Rig rig;
        rig.paired = paired;
        rig.fault = Rig::Curved;
        assert(V2RunScanCalibration(rig, paired, base, report, correction, device));
        assert(correction.ValidFor(base, device));
        assert(correction.enabled == 1);
        assert(!correction.Curve(1) && !correction.Curve(6));
        for (const auto& r : report.channels)
            assert(r.stage == 6 && r.sweep_points == 17 && r.verification_points == 5);
        for (bool on : rig.connected) assert(!on);
    }
    const auto& fit = base.jack[0];
    const auto* row = correction.Curve(0);
    assert(row);
    double linear = 0, corrected = 0;
    int previous = 4095;
    for (int i = -6000; i <= 6000; ++i) {
        const float target = i * 0.001f;
        const int code = V2DacCode(target, fit, row);
        const int plain = V2DacCode(target, fit, nullptr);
        const float nominal = (target - fit.dac_offset_v) / fit.dac_gain_v_per_code;
        assert(plain == int(std::fmax(0.f, std::fmin(4095.f, nominal)) + .5f));
        assert(code <= previous);
        previous = code;
        if (std::abs(i) >= 3400) assert(code == plain);
        if (std::abs(i) <= 3000) {
            auto error = [&](int c) {
                return std::fabs(5.03 - c * .00245 + .005 * std::sin(c / 103.) - target);
            };
            corrected += error(code);
            linear += error(plain);
        }
    }
    assert(corrected < linear * .5);

    // A valid base remains usable when its optional flash page is erased,
    // stale, damaged, from another board or a different format.
    V2DacCorrection empty{};
    assert(!empty.ValidFor(base, device));
    assert(!correction.ValidFor(base, {{1, 2, 4}}));
    auto changed = base;
    ++changed.jack[0].adc_zero_code;
    changed.crc32 = V2CalComputeCrc(changed);
    assert(!correction.ValidFor(changed, device));
    auto damaged = correction;
    damaged.curves[0].adjustment[10] ^= 1;
    assert(!damaged.ValidFor(base, device));
    damaged = correction;
    ++damaged.version;
    damaged.crc32 = V2CalCrc32(&damaged, offsetof(V2DacCorrection, crc32));
    assert(!damaged.ValidFor(base, device));
    damaged = correction;
    damaged.curves[0].adjustment[0] = 1;
    damaged.Seal(base, device);
    assert(!damaged.ValidFor(base, device));

    for (auto fault : {Rig::None, Rig::BufferHeadroom, Rig::PoorPrediction}) {
        Rig rig;
        rig.fault = fault;
        assert(V2RunScanCalibration(rig, false, base, report, correction, device));
        assert(!correction.enabled && correction.ValidFor(base, device));
    }
    for (auto fault : {Rig::Dead, Rig::Reversed, Rig::Noisy, Rig::Bias, Rig::Clip,
                       Rig::Nonlinear, Rig::SwitchClosed, Rig::SwitchOpen, Rig::Bridge,
                       Rig::BadReference, Rig::IoError, Rig::Cancel, Rig::VerifyDrift,
                       Rig::ZeroDrift, Rig::Stuck, Rig::None}) {
        Rig rig;
        rig.fault = fault;
        const bool missing_cables = fault == Rig::None;
        assert(!V2RunScanCalibration(rig, missing_cables, base, report, correction, device));
        assert(report.failure != V2CalFailure::None);
        if (fault == Rig::Cancel) assert(report.failure == V2CalFailure::Cancelled);
        if (fault == Rig::ZeroDrift) assert(report.metric == 16 && report.jack == 2);
        if (fault == Rig::VerifyDrift) assert(report.failure == V2CalFailure::Verification);
        if (missing_cables) assert(report.failure == V2CalFailure::Isolation);
        assert(!base.magic && !base.crc32 && !correction.magic && !correction.enabled);
        for (bool on : rig.connected) assert(!on);
    }
}

int main() {
    TestScanCalibration();
    { // Buffered DAC endpoint headroom must not reject a linear usable path.
        Rig r; r.fault = Rig::BufferHeadroom; r.paired = true;
        V2Calibration c{}; V2CalReport report;
        assert(V2RunCalibration(r, true, c, report));
        assert(report.channels[4].sweep_v[16] > -4.5f);
        assert(report.channels[4].verification_v < 0.01f);
        assert(report.channels[4].stage == 6);
        assert(report.channels[4].sweep_points == 17);
        assert(report.channels[4].verification_points == 5);
    }
    { // Recalibration replaces old coefficients; it never applies a second fit.
        Rig fresh, already_calibrated;
        V2Calibration a{}, b{}; V2CalReport ra, rb;
        V2CalDesignFallback(b);
        b.jack[0].dac_offset_v = 1234;
        b.jack[0].adc_zero_code = 60000;
        assert(V2RunCalibration(fresh, false, a, ra));
        assert(V2RunCalibration(already_calibrated, false, b, rb));
        assert(a.crc32 == b.crc32);
    }
    for (bool paired : {false, true}) {
        Rig r; r.paired = paired;
        V2Calibration c; V2CalReport report;
        assert(V2RunCalibration(r, paired, c, report));
        assert(V2CalRecordPlausible(c));
        assert(c.crc32 == V2CalComputeCrc(c));
        assert(std::fabs(c.jack[0].dac_gain_v_per_code + 0.00245) < 0.000001);
        assert(report.channels[0].verification_v < 0.01);
        for (bool on : r.connected) assert(!on);
    }
    for (auto fault : {Rig::Dead, Rig::Reversed, Rig::Noisy, Rig::Bias, Rig::Clip,
                       Rig::Nonlinear, Rig::SwitchClosed, Rig::SwitchOpen,
                       Rig::Bridge, Rig::BadReference, Rig::IoError, Rig::Cancel,
                       Rig::VerifyDrift}) {
        Rig r; r.fault = fault;
        V2Calibration c; V2CalReport report;
        assert(!V2RunCalibration(r, false, c, report));
        assert(c.magic == 0 && c.crc32 == 0);
        assert(report.failure != V2CalFailure::None);
        for (bool on : r.connected) assert(!on);
    }
    { // Missing/wrong harness must never pass a paired run.
        Rig r; V2Calibration c; V2CalReport report;
        assert(!V2RunCalibration(r, true, c, report));
        assert(report.failure == V2CalFailure::Isolation);
    }
    V2Calibration c; V2CalDesignFallback(c);
    assert(V2CalRecordPlausible(c));
    for (float bad : {0.0f, 0.002f, -0.00000001f, -1.0f,
                      std::numeric_limits<float>::quiet_NaN(),
                      std::numeric_limits<float>::infinity()}) {
        V2Calibration corrupt = c;
        corrupt.jack[0].dac_gain_v_per_code = bad;
        corrupt.crc32 = V2CalComputeCrc(corrupt); // CRC alone is insufficient.
        assert(!V2CalRecordPlausible(corrupt));
    }
    c.jack[3].dac_min_linear_code = 3500;
    assert(!V2CalRecordPlausible(c));
    std::puts("v2_calibration: nominal/paired, fault injection and record checks passed");
}
