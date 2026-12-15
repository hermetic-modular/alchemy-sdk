/**
 * @file v2_factory_cal.cpp
 * @brief Calibrate CV inputs and outputs using the control ADC scan and save the results to QSPI.
 *
 * Uses the shared V2RunScanCalibration manufacturing checks, with all CV jacks
 * unpatched. Invalid references, I/O errors, noisy/stuck paths, bad fits,
 * switch/isolation faults and verification errors fail before persistence.
 * Normal tolerance and limited endpoint compression are allowed.
 *
 * Bare-metal ADC notes (same rationale as the bench firmware):
 *   - One-shot polled conversions, 16-bit, 810.5-cycle sampling.
 *   - PCSEL and SMPRx are written directly: the HAL channel-config path
 *     requires LL-encoded channel macros and silently corrupts PCSEL when
 *     given raw integers (and the reverse mistake — an LL macro masked
 *     with `& 0x1F` — silently selects channel 0; both bit us during
 *     bring-up).
 *   - VREFINT's channel number is decoded from ADC_CHANNEL_VREFINT rather
 *     than hardcoded, via ADC_CHANNEL_ID_NUMBER_MASK.
 */

// The shared engine lives in this original translation unit so existing
// firmware source lists retain B1+B2 calibration without adding new .cpp files.
#include "alchemy/hw/v2_calibration_runner.h"
#include <algorithm>
#include <cstring>

namespace alchemy {

bool V2RunCalibration(V2CalIo& io, bool paired, V2Calibration& out,
                      V2CalReport& report)
{
    out = {};
    report = {};
    report.jack = 255;
    auto detail = [&](uint8_t metric, double observed, double low, double high, uint8_t measured = 255) {
        report.metric = metric; report.observed = observed;
        report.low = low; report.high = high; report.measured_jack = measured;
    };
    auto fail = [&](V2CalFailure reason) {
        report.failure = io.Cancelled() ? V2CalFailure::Cancelled : reason;
        io.AllOff(); // Never claim cleanup succeeded after an I/O failure.
        out.magic = out.crc32 = 0;
        return false;
    };
    if (!io.AllOff()) return fail(V2CalFailure::Io);
    if (!io.Reference(out.vdda_at_cal) || !V2CalVddaValid(out.vdda_at_cal)) {
        detail(1, out.vdda_at_cal, 3.0, 3.6);
        return fail(V2CalFailure::Reference);
    }
    out.vdda_source = kV2VddaMeasured;
    // The one-shot API keeps its original transfer for existing station firmware.
    const double scale = out.vdda_at_cal / (65535.0 * kV2CvInGainDesign);
    double zeros[6] = {};
    auto samples_valid = [&](uint8_t j, const V2CalSamples& s) {
        auto& r = report.channels[j];
        r.noise_v = std::max(r.noise_v, static_cast<float>(s.StdDev() * scale));
        if (V2CalSamplesValid(s, out.vdda_at_cal)) return true;
        if (s.minimum <= 64 || s.maximum >= 65471)
            detail(5, s.minimum <= 64 ? s.minimum : s.maximum, 65, 65470, j);
        else if ((s.maximum - s.minimum)*scale > kV2CalMaxPeakToPeakV)
            detail(4, (s.maximum - s.minimum)*scale, 0, kV2CalMaxPeakToPeakV, j);
        else detail(3, s.StdDev()*scale, 0, kV2CalMaxNoiseV, j);
        report.failure = V2CalFailure::Noise;
        return false;
    };
    auto sample = [&](uint8_t j, uint32_t n, double& volts) {
        V2CalSamples s;
        if (!io.Capture(j, n, s)) return false;
        if (!samples_valid(j, s)) return false;
        volts = (zeros[j] - s.mean) * scale;
        return true;
    };
    if (!io.Wait(20)) return fail(V2CalFailure::Io);
    for (uint8_t j = 0; j < 6; ++j) {
        report.jack = j;
        report.channels[j].stage = 1;
        io.Progress(j, 0);
        V2CalSamples s;
        if (!io.Capture(j, 128, s)) return fail(V2CalFailure::Io);
        report.channels[j].zero_raw = static_cast<float>(s.mean);
        if (!samples_valid(j, s)) return fail(V2CalFailure::Noise);
        if (!V2CalZeroValid(s.mean, out.vdda_at_cal)) {
            detail(2, s.mean*out.vdda_at_cal/65535., 1.35, 1.95, j);
            return fail(V2CalFailure::Zero);
        }
        zeros[j] = s.mean;
        report.channels[j].noise_v = static_cast<float>(s.StdDev() * scale);
        out.jack[j].adc_zero_code = static_cast<uint16_t>(s.mean + 0.5);
    }
    for (uint8_t j = 0; j < 6; ++j) {
        report.jack = j;
        auto& r = report.channels[j];
        r.stage = 2;
        // Changing the disconnected DAC must not appear on any input.
        if (!io.AllOff()) return fail(V2CalFailure::Io);
        for (uint16_t code : {uint16_t(512), uint16_t(3583)}) {
            if (!io.Write(j, code) || !io.Wait(5)) return fail(V2CalFailure::Io);
            for (uint8_t other = 0; other < 6; ++other) {
                double v;
                if (!sample(other, 32, v)) return fail(report.failure == V2CalFailure::Noise ? report.failure : V2CalFailure::Io);
                if (std::fabs(v) > kV2CalMaxResidualV) {
                    detail(6, v, -kV2CalMaxResidualV, kV2CalMaxResidualV, other);
                    return fail(V2CalFailure::Isolation);
                }
            }
        }
        // Stage neutral before connecting. Only one DAC may be connected.
        if (!io.Write(j, 2048) || !io.Connect(j)) return fail(V2CalFailure::Io);
        double x[17], y[17];
        r.stage = 3;
        for (uint8_t k = 0; k < 17; ++k) {
            report.step = k;
            io.Progress(j, k + 1);
            const uint16_t code = (k * 4095u + 8u) / 16u;
            if (!io.Write(j, code) || !io.Wait(5)) return fail(V2CalFailure::Io);
            x[k] = code;
            if (!sample(j, 128, y[k])) return fail(report.failure == V2CalFailure::Noise ? report.failure : V2CalFailure::Io);
            r.sweep_v[k] = static_cast<float>(y[k]);
            r.sweep_points = k + 1;
            // Interior must progress by a meaningful amount; allow only
            // endpoint flattening, never a flat/noisy central fit.
            if (k >= 3 && k <= 14 && y[k - 1] - y[k] < 0.20) {
                detail(9, y[k-1]-y[k], 0.20, 12, j);
                return fail(V2CalFailure::Response);
            }
            if (k && y[k] - y[k - 1] > 0.025) {
                detail(10, y[k]-y[k-1], -12, 0.025, j);
                return fail(V2CalFailure::Response);
            }
            if (k == 4 || k == 12) {
                for (uint8_t other = 0; other < 6; ++other) {
                    if (other == j) continue;
                    double v;
                    if (!sample(other, 64, v)) return fail(report.failure == V2CalFailure::Noise ? report.failure : V2CalFailure::Io);
                    const bool mate = paired && other == 5 - j;
                    const double error = std::fabs(v - (mate ? y[k] : 0.0));
                    if (mate) r.cross_error_v = std::max(r.cross_error_v, static_cast<float>(error));
                    if (error > (mate ? kV2CalCrossErrorV : kV2CalMaxResidualV)) {
                        detail(mate ? 7 : 8, error, 0, mate ? kV2CalCrossErrorV : kV2CalMaxResidualV, other);
                        return fail(V2CalFailure::Isolation);
                    }
                }
            }
        }
        r.span_v = static_cast<float>(y[0] - y[16]);
        if (y[0] < kV2CalMinEndpointV || y[0] > kV2CalMaxEndpointV) {
            detail(11, y[0], kV2CalMinEndpointV, kV2CalMaxEndpointV, j);
            return fail(V2CalFailure::Range);
        }
        if (y[16] > -kV2CalMinEndpointV || y[16] < -kV2CalMaxEndpointV) {
            detail(12, y[16], -kV2CalMaxEndpointV, -kV2CalMinEndpointV, j);
            return fail(V2CalFailure::Range);
        }
        r.stage = 4;
        double sx=0, sy=0, sxx=0, sxy=0;
        for (uint8_t k = 2; k <= 14; ++k) {
            sx += x[k]; sy += y[k]; sxx += x[k]*x[k]; sxy += x[k]*y[k];
        }
        const double slope = (13*sxy - sx*sy) / (13*sxx - sx*sx);
        const double offset = (sy - slope*sx) / 13;
        auto& c = out.jack[j];
        c.dac_gain_v_per_code = static_cast<float>(slope);
        c.dac_offset_v = static_cast<float>(offset);
        uint8_t lo=2, hi=14;
        auto residual = [&](uint8_t k) { return std::fabs(y[k] - (offset+slope*x[k])); };
        for (uint8_t k = 2; k <= 14; ++k) {
            r.residual_v = std::max(r.residual_v, static_cast<float>(residual(k)));
            if (residual(k) > kV2CalMaxResidualV) {
                detail(13, residual(k), 0, kV2CalMaxResidualV, j);
                return fail(V2CalFailure::Fit);
            }
        }
        while (lo > 0 && residual(lo-1) <= kV2CalMaxResidualV) --lo;
        while (hi < 16 && residual(hi+1) <= kV2CalMaxResidualV) ++hi;
        c.dac_min_linear_code = static_cast<uint16_t>(x[lo]);
        c.dac_max_linear_code = static_cast<uint16_t>(x[hi]);
        if (!V2CalJackValid(c, out.vdda_at_cal)) {
            detail(14, slope, kV2CvOutGainDesign*kV2VddaDesign/4096.0f*1.2f,
                   kV2CvOutGainDesign*kV2VddaDesign/4096.0f*0.8f, j);
            return fail(V2CalFailure::Fit);
        }
        // Fresh, non-fit points in alternating order exercise settling and
        // inversion of the actual candidate coefficients.
        r.stage = 5;
        for (double target : {3.7, -3.7, 1.3, -1.3, 0.0}) {
            const double code_f = (target - offset) / slope;
            if (!(code_f >= c.dac_min_linear_code && code_f <= c.dac_max_linear_code))
                return fail(V2CalFailure::Range);
            if (!io.Write(j, static_cast<uint16_t>(code_f + 0.5)) || !io.Wait(5))
                return fail(V2CalFailure::Io);
            double v;
            if (!sample(j, 128, v)) return fail(report.failure == V2CalFailure::Noise ? report.failure : V2CalFailure::Io);
            r.verification_v = std::max(r.verification_v, static_cast<float>(std::fabs(v-target)));
            ++r.verification_points;
            if (std::fabs(v-target) > kV2CalMaxResidualV) {
                detail(15, v, target-kV2CalMaxResidualV, target+kV2CalMaxResidualV, j);
                return fail(V2CalFailure::Verification);
            }
        }
        if (!io.AllOff() || !io.Write(j, 2048)) return fail(V2CalFailure::Io);
        r.stage = 6;
    }
    report.jack = 255;
    if (!V2CalRecordPlausible(out)) return fail(V2CalFailure::Fit);
    out.magic = kV2CalMagic;
    out.schema_version = kV2CalSchemaVersion;
    out.crc32 = V2CalComputeCrc(out);
    return true;
}

namespace {

using Curve = V2DacCurve;

constexpr unsigned DacSetting(unsigned k)
{
    return Curve::first + k * Curve::step;
}

// Both grids are symmetric about mid-scale. Centering there makes the
// intercept the mean and excludes compression at the ends of the DAC range.
double FitGrid(const float* y, unsigned stride, V2JackCal& cal)
{
    const unsigned n = (Curve::count - 1) / stride + 1;
    double sum = 0, xy = 0, xx = 0;
    for (unsigned k = 0; k < Curve::count; k += stride) {
        const double dx = double(DacSetting(k)) - 2048;
        sum += y[k];
        xy += dx * y[k];
        xx += dx * dx;
    }
    cal.dac_gain_v_per_code = xy / xx;
    cal.dac_offset_v = sum / n - 2048 * xy / xx;
    double loss = 0;
    for (unsigned k = 0; k < Curve::count; k += stride) {
        const double error = cal.dac_offset_v + DacSetting(k) * cal.dac_gain_v_per_code - y[k];
        loss += error * error;
    }
    return std::sqrt(loss / n);
}

} // namespace

bool V2RunScanCalibration(V2ScanCalIo& io, bool paired, V2Calibration& out,
                          V2CalReport& report, V2DacCorrection& correction, V2CalUid device)
{
    out = {};
    report = {};
    correction = {};
    auto fail = [&](V2CalFailure reason, uint8_t metric = 0, float value = 0,
                    float low = 0, float high = 0, uint8_t measured = 255) {
        report.failure = io.Cancelled() ? V2CalFailure::Cancelled : reason;
        report.metric = metric;
        report.observed = value;
        report.low = low;
        report.high = high;
        report.measured_jack = measured == 255 ? report.jack : measured;
        io.AllOff();
        out.magic = out.crc32 = 0;
        correction = {};
        return false;
    };
    if (!io.AllOff()) return fail(V2CalFailure::Io);
    if (!io.Reference(out.vdda_at_cal) || !V2CalVddaValid(out.vdda_at_cal))
        return fail(V2CalFailure::Reference, 1, out.vdda_at_cal, 3.f, 3.6f);
    out.vdda_source = kV2VddaMeasured;
    const float scale = out.vdda_at_cal / (65536.f * kV2CvInGainDesign);
    V2CalSamples samples[kV2CalNumJacks];
    auto capture = [&](unsigned settle, unsigned count) {
        if (io.Cancelled() || !io.CaptureAll(settle, count, samples) || io.Cancelled())
            return fail(V2CalFailure::Io);
        for (uint8_t j = 0; j < kV2CalNumJacks; ++j) {
            const auto& s = samples[j];
            auto& r = report.channels[j];
            const float noise = s.StdDev() * scale;
            r.noise_v = std::max(r.noise_v, noise);
            if (s.count != count) return fail(V2CalFailure::Io);
            if (V2CalSamplesValid(s, out.vdda_at_cal, count)) continue;
            if (s.minimum <= 64 || s.maximum >= 65471)
                return fail(V2CalFailure::Noise, 5, s.minimum <= 64 ? s.minimum : s.maximum, 65, 65470, j);
            const float span = (s.maximum - s.minimum) * scale;
            if (span > kV2CalMaxPeakToPeakV)
                return fail(V2CalFailure::Noise, 4, span, 0, kV2CalMaxPeakToPeakV, j);
            return fail(V2CalFailure::Noise, 3, noise, 0, kV2CalMaxNoiseV, j);
        }
        return true;
    };
    auto volts = [&](uint8_t j) {
        return static_cast<float>((out.jack[j].adc_zero_code - samples[j].mean) * scale);
    };

    if (!capture(20, 128)) return false;
    for (uint8_t j = 0; j < kV2CalNumJacks; ++j) {
        report.jack = j;
        report.channels[j].stage = 1;
        report.channels[j].zero_raw = samples[j].mean;
        const auto& s = samples[j];
        if (s.minimum == s.maximum) return fail(V2CalFailure::Noise, 3);
        if (!V2CalZeroValid(s.mean, out.vdda_at_cal))
            return fail(V2CalFailure::Zero, 2, s.mean * out.vdda_at_cal / 65536., 1.35f, 1.95f);
        out.jack[j].adc_zero_code = static_cast<uint16_t>(s.mean + 0.5);
    }

    // Test all switches while disconnected, before driving any full-scale voltage.
    constexpr float isolation = 0.050f;
    for (uint8_t j = 0; j < kV2CalNumJacks; ++j) {
        report.jack = j;
        report.channels[j].stage = 2;
        for (uint16_t code : {512, 3583}) {
            if (!io.Write(j, code)) return fail(V2CalFailure::Io);
            if (!capture(5, 32)) return false;
            for (uint8_t i = 0; i < kV2CalNumJacks; ++i)
                if (std::fabs(volts(i)) > isolation)
                    return fail(V2CalFailure::Isolation, 6, volts(i), -isolation, isolation, i);
        }
        if (!io.Write(j, 2048)) return fail(V2CalFailure::Io);
    }

    for (uint8_t j = 0; j < kV2CalNumJacks; ++j) {
        report.jack = j;
        auto& r = report.channels[j];
        auto& cal = out.jack[j];
        r.stage = 3;
        io.Progress(j, 0);
        if (!io.Write(j, 2048) || !io.Connect(j)) return fail(V2CalFailure::Io);
        auto measure = [&](uint16_t code, unsigned settle, unsigned count, float& v) {
            if (!io.Write(j, code)) return fail(V2CalFailure::Io);
            if (!capture(settle, count)) return false;
            v = volts(j);
            for (uint8_t i = 0; i < kV2CalNumJacks; ++i) {
                if (i == j) continue;
                const bool mate = paired && i == 5 - j;
                const float error = std::fabs(volts(i) - (mate ? v : 0.f));
                const float limit = mate ? 0.040f : isolation;
                if (mate) r.cross_error_v = std::max(r.cross_error_v, error);
                if (error > limit)
                    return fail(V2CalFailure::Isolation, mate ? 7 : 8, error, 0, limit, i);
            }
            return true;
        };

        // Preserve the station's 17-point report, with 13 interior readings
        // drawn from the coarse grid. Only take midpoints on nonlinear outputs.
        auto& sweep = r.sweep_v;
        float y[Curve::count]{};
        report.step = 0;
        if (!measure(0, 5, 8, sweep[0])) return false;
        report.step = 1;
        if (!measure(256, 3, 6, sweep[1])) return false;
        auto checkStep = [&](unsigned k, unsigned stride) {
            const float drop = y[k - stride] - y[k];
            const float low = .0010f * stride * Curve::step;
            const float high = .0037f * stride * Curve::step;
            return (drop >= low && drop <= high) || fail(V2CalFailure::Response, 9, drop, low, high);
        };
        for (unsigned k = 0; k < Curve::count; k += 2) {
            report.step = 2 + k / 8;
            if (!measure(DacSetting(k), 2, 3, y[k])) return false;
            if (k && !checkStep(k, 2)) return false;
            if (k % 8 == 0) sweep[report.step] = y[k];
        }
        constexpr double threshold = 0.00135; // RMS deviation from a straight line, in volts
        const bool dense = FitGrid(y, 2, cal) > threshold;
        if (dense) {
            for (int k = Curve::count - 2; k >= 1; k -= 2) {
                report.step = 2 + k / 8;
                if (!measure(DacSetting(k), 2, 3, y[k])) return false;
                if (!checkStep(k, 1) || !checkStep(k + 1, 1)) return false;
            }
        }
        report.step = 15;
        if (!measure(3839, dense ? 5 : 3, 6, sweep[15])) return false;
        report.step = 16;
        if (!measure(4095, 3, 8, sweep[16])) return false;
        r.sweep_points = 17;
        r.span_v = sweep[0] - sweep[16];
        for (unsigned k = 1; k < 17; ++k)
            if (sweep[k] - sweep[k - 1] > .025f)
                return fail(V2CalFailure::Response, 10, sweep[k] - sweep[k - 1], -12, .025f);
        if (sweep[0] < kV2CalMinEndpointV || sweep[0] > kV2CalMaxEndpointV)
            return fail(V2CalFailure::Range, 11, sweep[0], kV2CalMinEndpointV, kV2CalMaxEndpointV);
        if (sweep[16] > -kV2CalMinEndpointV || sweep[16] < -kV2CalMaxEndpointV)
            return fail(V2CalFailure::Range, 12, sweep[16], -kV2CalMaxEndpointV, -kV2CalMinEndpointV);

        r.stage = 4;
        // Refit all 97 measurements only when the midpoints were taken.
        bool use_curve = false;
        if (dense) use_curve = FitGrid(y, 1, cal) > threshold;
        auto line = [&](unsigned code) { return cal.dac_offset_v + code * cal.dac_gain_v_per_code; };
        auto fits = [&](unsigned code, float v) { return std::fabs(line(code) - v) <= kV2CalMaxResidualV; };
        cal.dac_min_linear_code = fits(256, sweep[1]) ? (fits(0, sweep[0]) ? 0 : 256) : 512;
        cal.dac_max_linear_code = fits(3839, sweep[15]) ? (fits(4095, sweep[16]) ? 4095 : 3839) : 3584;
        if (!V2CalJackValid(cal, out.vdda_at_cal)) {
            constexpr float nominal = kV2CvOutGainDesign * kV2VddaDesign / 4096.f;
            return fail(V2CalFailure::Fit, 14, cal.dac_gain_v_per_code, nominal * 1.2f, nominal * .8f);
        }
        auto& curve = correction.curves[j];
        for (unsigned k = 0; k < Curve::count; k += dense ? 1 : 2) {
            const float predicted = line(DacSetting(k));
            const float error = predicted - y[k];
            r.residual_v = std::max(r.residual_v, std::fabs(error));
            if (r.residual_v > kV2CalMaxResidualV)
                return fail(V2CalFailure::Fit, 13, r.residual_v, 0, kV2CalMaxResidualV);
            if (!use_curve || !k || k == Curve::count - 1) continue;
            // Full correction through +/-3 V, fading to linear by +/-3.25 V.
            const float weight = std::clamp((3.25f - std::fabs(predicted)) * 4.f, 0.f, 1.f);
            const long word = std::lround(16.f * weight * error / cal.dac_gain_v_per_code);
            if (word < -127 || word > 127) use_curve = false;
            else curve.adjustment[k] = static_cast<int8_t>(word);
        }

        // Hold out 12 settings halfway between knots. Compare both inverse
        // conversions with identical rounding against the actual DAC code.
        r.stage = 5;
        float loss[2]{}, peak[2]{};
        for (unsigned k = 0; k < 12; ++k) {
            const int code = Curve::first + 256 * k + 128 + Curve::step / 2;
            float v;
            if (!measure(code, 3, 6, v)) return false;
            for (int mode = 0; mode < 2; ++mode) {
                const auto* row = mode && use_curve ? &curve : nullptr;
                const int delta = int(V2DacCode(v, cal, row)) - code;
                const float error = std::fabs(delta * cal.dac_gain_v_per_code);
                if (error > .040f) return fail(V2CalFailure::Verification, 15, error, 0, .040f);
                peak[mode] = std::max(peak[mode], error);
                loss[mode] += error * error;
            }
        }
        // Require 10% lower RMS and no more than half a code of extra peak error.
        if (use_curve && loss[1] < .9f * .9f * loss[0] && peak[1] <= peak[0] + .0012f)
            correction.enabled |= 1u << j;
        else
            curve = {};

        for (float target : {3.7f, -3.7f, 1.3f, -1.3f, 0.f}) {
            const auto code = V2DacCode(target, cal, correction.Curve(j));
            if (code < cal.dac_min_linear_code || code > cal.dac_max_linear_code)
                return fail(V2CalFailure::Range);
            float v;
            if (!measure(code, 4, 8, v)) return false;
            r.verification_v = std::max(r.verification_v, std::fabs(v - target));
            ++r.verification_points;
            if (std::fabs(v - target) > .030f)
                return fail(V2CalFailure::Verification, 15, v, target - .030f, target + .030f);
        }
        if (!io.AllOff() || !io.Write(j, 2048)) return fail(V2CalFailure::Io);
        r.stage = 6;
        io.Progress(j, 17);
    }

    if (!io.AllOff()) return fail(V2CalFailure::Io);
    if (!capture(20, 128)) return false;
    for (uint8_t j = 0; j < kV2CalNumJacks; ++j) {
        report.jack = j;
        if (samples[j].minimum == samples[j].maximum) return fail(V2CalFailure::Noise, 3);
        if (std::fabs(volts(j)) > .002f)
            return fail(V2CalFailure::Verification, 16, volts(j), -.002f, .002f);
    }
    report.jack = 255;
    if (!V2CalRecordPlausible(out)) return fail(V2CalFailure::Fit);
    out.magic = kV2CalMagic;
    out.schema_version = kV2CalSchemaVersion;
    out.crc32 = V2CalComputeCrc(out);
    correction.Seal(out, device);
    return true;
}

} // namespace alchemy

// Host tests exercise the same engine above without linking ADC/LED/QSPI HAL.
#if !defined(ALCHEMY_CALIBRATION_HOST_TEST)
#include "alchemy/hw/v2_factory_cal.h"

#include <cmath>
#include <cstring>

#include "daisy_seed.h"
#include "stm32h7xx_hal.h"

#include "alchemy/hw/alchemy_lab_v2.h"
#include "alchemy/hw/v2_calibration.h"
#include "alchemy/hw/v2_calibration_runner.h"

namespace alchemy {

namespace {

constexpr uint32_t kVrefintCalAddr = 0x1FF1E860u;
constexpr float kVrefintCalVdda = 3.30f;

/* ── Bare-metal one-shot ADC (ADC1 jacks + ADC3 VREFINT) ─────────────── */

ADC_HandleTypeDef s_hadc1 = {};
ADC_HandleTypeDef s_hadc3 = {};

bool AdcInitOne(ADC_HandleTypeDef& h, ADC_TypeDef* instance)
{
    h.Instance                      = instance;
    h.Init.ClockPrescaler           = ADC_CLOCK_ASYNC_DIV2;
    h.Init.Resolution               = ADC_RESOLUTION_16B;
    h.Init.ScanConvMode             = ADC_SCAN_DISABLE;
    h.Init.EOCSelection             = ADC_EOC_SINGLE_CONV;
    h.Init.LowPowerAutoWait         = DISABLE;
    h.Init.ContinuousConvMode       = DISABLE;
    h.Init.NbrOfConversion          = 1;
    h.Init.DiscontinuousConvMode    = DISABLE;
    h.Init.ExternalTrigConv         = ADC_SOFTWARE_START;
    h.Init.ExternalTrigConvEdge     = ADC_EXTERNALTRIGCONVEDGE_NONE;
    h.Init.ConversionDataManagement = ADC_CONVERSIONDATA_DR;
    h.Init.Overrun                  = ADC_OVR_DATA_OVERWRITTEN;
    h.Init.LeftBitShift             = ADC_LEFTBITSHIFT_NONE;
    h.Init.OversamplingMode         = DISABLE;

    if (HAL_ADC_Init(&h) != HAL_OK) return false;
    return HAL_ADCEx_Calibration_Start(&h, ADC_CALIB_OFFSET_LINEARITY,
                                       ADC_SINGLE_ENDED) == HAL_OK;
}

bool CalAdcInit()
{
    /* Jack ADC pins to analog mode (daisy GPIO handles port clocks). */
    for (uint8_t i = 0; i < kNumCvInputs; ++i)
    {
        daisy::GPIO g;
        g.Init(kCvPins[i], daisy::GPIO::Mode::ANALOG);
    }

    __HAL_RCC_ADC12_CLK_ENABLE();

    if (!AdcInitOne(s_hadc1, ADC1)) return false;

    /* PCSEL + max sampling time, written directly (see file header). */
    uint32_t pcsel = 0;
    for (uint8_t i = 0; i < kNumCvInputs; ++i)
        pcsel |= (1u << kCvAdc1Channels[i]);
    ADC1->PCSEL = pcsel;
    ADC1->SMPR1 = 0x3FFFFFFFu;  /* 810.5 cycles on channels 0-9   */
    ADC1->SMPR2 = 0x3FFFFFFFu;  /* 810.5 cycles on channels 10-19 */

    return V2InitScanReference();
}

bool AdcReadSingle(ADC_HandleTypeDef& h, uint32_t channel, uint16_t& out)
{
    h.Instance->SQR1 = ((channel & 0x1Fu) << ADC_SQR1_SQ1_Pos);
    if (HAL_ADC_Start(&h) != HAL_OK)                  return false;
    if (HAL_ADC_PollForConversion(&h, 10) != HAL_OK) {
        HAL_ADC_Stop(&h);
        return false;
    }
    out = static_cast<uint16_t>(HAL_ADC_GetValue(&h));
    HAL_ADC_Stop(&h);
    return true;
}

bool ReadJackRaw(uint8_t jack, uint16_t& out)
{
    return AdcReadSingle(s_hadc1, kCvAdc1Channels[jack], out);
}

bool ReadVrefintRaw(uint16_t& out)
{
    constexpr uint32_t ch =
        (ADC_CHANNEL_VREFINT & ADC_CHANNEL_ID_NUMBER_MASK)
        >> ADC_CHANNEL_ID_NUMBER_BITOFFSET_POS;
    return AdcReadSingle(s_hadc3, ch, out);
}

/* ── DAC + routing helpers (drive the board's own members) ───────────── */

uint16_t s_mcp_shadow[4] = { 2048u, 2048u, 2048u, 2048u };

bool WriteJackDac(AlchemyLabV2& hw, uint8_t jack, uint16_t code)
{
    code = static_cast<uint16_t>(code & 0x0FFFu);
    const DacRoute& r = kDacRouting[jack];
    const uint8_t src = static_cast<uint8_t>(r.source);
    if (src < 4u)
    {
        s_mcp_shadow[src] = code;
        return hw.dac.WriteAll(s_mcp_shadow[0], s_mcp_shadow[1],
                              s_mcp_shadow[2], s_mcp_shadow[3])
            && hw.dac.PulseLdac(hw.expander, kPca9557IoLdac);
    }
    else
    {
        return hw.stm_dac.WriteValue((src == 4u) ? daisy::DacHandle::Channel::ONE
                                          : daisy::DacHandle::Channel::TWO,
                              code) == daisy::DacHandle::Result::OK;
    }
}

bool Dg411AllOff(AlchemyLabV2& hw)
{
    return hw.expander.WriteOutputs(kPca9557OutputBoot);
}

/* ── QSPI persist (same dance as the bench cal_writer) ───────────────── */

daisy::QSPIHandle::Config QspiConfig(daisy::QSPIHandle::Config::Mode mode)
{
    /* Mirrors DaisySeed::ConfigureQspi — fixed pins on the Seed module. */
    daisy::QSPIHandle::Config q;
    q.device = daisy::QSPIHandle::Config::Device::IS25LP064A;
    q.mode   = mode;
    q.pin_config.io0 = daisy::Pin(daisy::PORTF, 8);
    q.pin_config.io1 = daisy::Pin(daisy::PORTF, 9);
    q.pin_config.io2 = daisy::Pin(daisy::PORTF, 7);
    q.pin_config.io3 = daisy::Pin(daisy::PORTF, 6);
    q.pin_config.clk = daisy::Pin(daisy::PORTF, 10);
    q.pin_config.ncs = daisy::Pin(daisy::PORTG, 6);
    return q;
}

bool PersistToQspi(AlchemyLabV2& hw, const V2Calibration& cal, const V2DacCorrection* correction)
{
    if (cal.magic != kV2CalMagic || cal.schema_version != kV2CalSchemaVersion
        || cal.vdda_source != kV2VddaMeasured || !V2CalRecordPlausible(cal)
        || cal.crc32 != V2CalComputeCrc(cal)) return false;
    if (correction && !correction->ValidFor(cal, V2CalDeviceUid())) return false;
    auto& qspi = hw.seed.qspi;
    const auto indirect = QspiConfig(daisy::QSPIHandle::Config::Mode::INDIRECT_POLLING);
    const auto mapped = QspiConfig(daisy::QSPIHandle::Config::Mode::MEMORY_MAPPED);
    const bool init_ok = qspi.Init(indirect) == daisy::QSPIHandle::Result::OK;
    bool ok = init_ok;
    if (ok) ok = qspi.Erase(kV2CalQspiAddr, kV2CalQspiAddr + kV2CalQspiSectorSize)
                     == daisy::QSPIHandle::Result::OK;
    if (ok) ok = qspi.Write(kV2CalQspiAddr, sizeof(cal),
                           reinterpret_cast<uint8_t*>(const_cast<V2Calibration*>(&cal)))
                     == daisy::QSPIHandle::Result::OK;
    if (ok && correction)
        ok = qspi.Write(kV2DacCorrectionAddr, sizeof(*correction),
                        reinterpret_cast<uint8_t*>(const_cast<V2DacCorrection*>(correction)))
             == daisy::QSPIHandle::Result::OK;
    // Always attempt to restore the mapped mode, including erase/write failure.
    const bool mapped_ok = qspi.Init(mapped) == daisy::QSPIHandle::Result::OK;
    if (!ok || !mapped_ok) return false;
    V2Calibration readback{};
    if (!V2CalLoadFromQspi(readback) || std::memcmp(&cal, &readback, sizeof(cal))) return false;
    if (!correction) return true;
    V2DacCorrection stored{};
    return V2LoadDacCorrection(readback, stored)
        && std::memcmp(correction, &stored, sizeof(stored)) == 0;
}

/* ── Panel feedback ──────────────────────────────────────────────────── */
/*
 * The 102-LED panel narrates the whole procedure. Ring k mirrors jack k
 * (ring 0 ↔ J3 … ring 5 ↔ J8):
 *
 *   boot ack   : B1 + B2 accent pairs white (your hold registered)
 *   VREFINT    : all button pairs amber
 *   DAC sweeps : active jack blue, completed jacks green
 *   persist    : button pairs white (panel holds latched frame — the
 *                WS2812s keep displaying with zero data traffic while
 *                QSPI leaves memory-mapped mode)
 *   success    : whole panel flashes green ×3, holds green till release
 *   failure    : whole panel dim red; the jack that failed (if any)
 *                blinks bright red — walk straight to the bad channel
 *
 * Finish each LED transfer before collecting ADC measurements.
 *
 * Colors are pre-dimmed: full-panel holds stay under ~300 mA.
 */

using Rgb = LedPanel::Rgb;

constexpr Rgb kLedAmber    {120,  60,   0};
constexpr Rgb kLedBlue     { 16,  40, 120};
constexpr Rgb kLedGreen    {  0, 140,  30};
constexpr Rgb kLedGreenHold{  0,  48,  10};
constexpr Rgb kLedRed      {170,  16,  16};
constexpr Rgb kLedRedDim   { 40,   6,   6};
constexpr Rgb kLedWhite    { 70,  70,  70};

/* Which jack was being swept when a failure occurred (0xFF = none). */
uint8_t s_fail_jack = 0xFFu;

void LedsShow(AlchemyLabV2& hw)
{
    while (hw.leds.Busy())
        daisy::System::Delay(1);
    hw.leds.Show();
}

void RingSolid(AlchemyLabV2& hw, uint8_t ring, const Rgb& c)
{
    for (uint8_t off = 0; off < kLedsPerRing; ++off)
        hw.leds.SetRingByOffset(ring, off, c);
}

void AllRings(AlchemyLabV2& hw, const Rgb& c)
{
    for (uint8_t r = 0; r < kNumLedRings; ++r)
        RingSolid(hw, r, c);
}

void AllButtons(AlchemyLabV2& hw, const Rgb& c)
{
    for (uint8_t b = 0; b < kNumButtons; ++b)
        hw.leds.SetButtonPair(b, c);
}

[[noreturn]] void FailForever(AlchemyLabV2& hw)
{
    /* Whole panel dim red; the failing jack's ring (when known) blinks
     * bright red so the bad channel is identifiable from across the
     * room. The previous QSPI record is only touched after every sweep
     * succeeded, so failure here leaves earlier calibration intact
     * (a torn QSPI write fails CRC on next boot → clean fallback). */
    Dg411AllOff(hw); // Best effort; a failed expander cannot guarantee disconnection.
    bool phase = false;
    while (true)
    {
        hw.leds.Clear();
        AllRings(hw, kLedRedDim);
        AllButtons(hw, kLedRed);
        if (s_fail_jack < kNumLedRings && phase)
            RingSolid(hw, s_fail_jack, kLedRed);
        LedsShow(hw);
        hw.seed.SetLed(phase);
        phase = !phase;
        daisy::System::Delay(160);
    }
}

/* ── The procedure ───────────────────────────────────────────────────── */

class FactoryIo final : public V2ScanCalIo
{
  public:
    explicit FactoryIo(AlchemyLabV2& hw) : hw_(hw) {}
    bool Reference(float& vdda) override
    {
        const uint16_t word = *reinterpret_cast<const volatile uint16_t*>(kVrefintCalAddr);
        if (word == 0 || word == 65535) return false;
        V2CalSamples samples;
        for (uint32_t i = 0; i < 500; ++i) {
            uint16_t raw;
            if (!ReadVrefintRaw(raw) || raw == 0 || raw == 65535) return false;
            samples.Add(raw);
        }
        if (samples.StdDev() > samples.mean * 0.01) return false;
        vdda = kVrefintCalVdda * word / samples.mean;
        return V2CalVddaValid(vdda);
    }
    bool AllOff() override { return Dg411AllOff(hw_); }
    bool Write(uint8_t j, uint16_t code) override { return WriteJackDac(hw_, j, code); }
    bool Connect(uint8_t j) override
    {
        return hw_.expander.SetOutputBit(kDacRouting[j].select_io, kDg411OnLevel);
    }
    bool CaptureAll(uint32_t settle, uint32_t count,
                    V2CalSamples (&samples)[kV2CalNumJacks]) override
    {
        return V2CaptureScan(hw_, settle, count, samples);
    }
    bool Wait(uint32_t ms) override { daisy::System::Delay(ms); return true; }
    void Progress(uint8_t j, uint8_t step) override
    {
        s_fail_jack = j;
        if (!step) {
            RingSolid(hw_, j, kLedBlue);
        } else if (j + 1u < kV2CalNumJacks) {
            RingSolid(hw_, j, kLedGreen);
            return; // Update with the next jack.
        } else {
            // Recheck the zeros with the same LED load as the initial read.
            hw_.leds.Clear();
            AllButtons(hw_, kLedAmber);
        }
        LedsShow(hw_);
        daisy::System::Delay(5); // Quiet LED DMA before ADC acquisition.
    }
  private:
    AlchemyLabV2& hw_;
};

bool RunProcedure(AlchemyLabV2& hw, V2Calibration& out, V2DacCorrection& correction)
{
    FactoryIo io(hw);
    V2CalReport report;
    AllButtons(hw, kLedAmber);
    LedsShow(hw);
    daisy::System::Delay(10);
    const bool ok = V2RunScanCalibration(io, false, out, report, correction);
    s_fail_jack = report.jack;
    return ok;
}

}  // namespace

bool V2InitScanReference()
{
    __HAL_RCC_ADC3_CLK_ENABLE();
    if (!AdcInitOne(s_hadc3, ADC3)) return false;
    /* VREFINT on ADC3: decode the channel from the HAL macro. */
    constexpr uint32_t vrefint_ch =
        (ADC_CHANNEL_VREFINT & ADC_CHANNEL_ID_NUMBER_MASK)
        >> ADC_CHANNEL_ID_NUMBER_BITOFFSET_POS;
    ADC3->PCSEL      |= (1u << vrefint_ch);
    ADC3->SMPR2      |= (0b111u << ((vrefint_ch - 10u) * 3u));
    ADC3_COMMON->CCR |= ADC_CCR_VREFEN;
    daisy::System::Delay(2);
    return true;
}

bool V2CaptureScan(AlchemyLabV2& hw, uint32_t settle_ms, uint32_t count,
                   V2CalSamples (&samples)[kV2CalNumJacks], bool (*service)())
{
    if (count < 3 || count > 128 || settle_ms > 20) return false;
    const volatile uint16_t* raw[kV2CalNumJacks];
    for (uint8_t j = 0; j < kV2CalNumJacks; ++j) {
        raw[j] = hw.seed.adc.GetPtr(kCvAdcOffset + j);
        if (!raw[j]) return false;
        samples[j] = {};
    }
    // Sample the existing, hardware-averaged ADC1 scan on the control tick.
    // DelayUs() between snapshots shifted the measured zero on the bench.
    uint32_t previous = daisy::System::GetNow();
    for (uint32_t i = 0; i < settle_ms + count; ++i) {
        if (service && (i % 8u) == 0 && !service()) return false;
        uint32_t now;
        do { now = daisy::System::GetNow(); } while (now == previous);
        if (now - previous > 4u) return false;
        previous = now;
        if (i < settle_ms) continue;
        for (uint8_t j = 0; j < kV2CalNumJacks; ++j)
            samples[j].Add(*raw[j]);
    }
    return true;
}

bool V2CalibrationAdcInit() { return CalAdcInit(); }
bool V2CalibrationReadJack(uint8_t jack, uint16_t& raw)
{
    return jack < kNumCvInputs && ReadJackRaw(jack, raw);
}
bool V2CalibrationReadReference(uint16_t& raw) { return ReadVrefintRaw(raw); }

bool V2PersistCalibration(AlchemyLabV2& hw, const V2Calibration& cal)
{
    return PersistToQspi(hw, cal, nullptr);
}

bool V2PersistScanCalibration(AlchemyLabV2& hw, const V2Calibration& cal,
                              const V2DacCorrection& correction)
{
    return PersistToQspi(hw, cal, &correction);
}

/* ── Public entry points ─────────────────────────────────────────────── */

bool V2FactoryCalRequested()
{
    daisy::GPIO b1, b2;
    b1.Init(kOnMcuBtnPins[0], daisy::GPIO::Mode::INPUT, daisy::GPIO::Pull::PULLUP);
    b2.Init(kOnMcuBtnPins[1], daisy::GPIO::Mode::INPUT, daisy::GPIO::Pull::PULLUP);
    daisy::System::Delay(2);  /* pull-up settle */
    /* Active LOW. Require both, sampled twice 30 ms apart (debounce). */
    if (b1.Read() || b2.Read()) return false;
    daisy::System::Delay(30);
    return !b1.Read() && !b2.Read();
}

[[noreturn]] void V2RunFactoryCalibrationAndReset(AlchemyLabV2& hw)
{
    /* Panel first, so even bring-up failures get the red display. The
     * white B1+B2 pairs acknowledge the operator's button hold. */
    hw.strip.Init(kLedTotal);
    hw.leds.Init(hw.strip, kAlchemyLabV2Layout);
    hw.leds.SetButtonPair(kButtonB1, kLedWhite);
    hw.leds.SetButtonPair(kButtonB2, kLedWhite);
    LedsShow(hw);

    /* Bring up exactly the peripherals the procedure needs, on the
     * board's own members. Init() hasn't configured them yet (this runs
     * at the top of Init), and we soft-reset on the way out, so there is
     * no double-init hazard. */
    daisy::I2CHandle::Config i2c_cfg;
    i2c_cfg.periph         = daisy::I2CHandle::Config::Peripheral::I2C_1;
    i2c_cfg.speed          = daisy::I2CHandle::Config::Speed::I2C_400KHZ;
    i2c_cfg.mode           = daisy::I2CHandle::Config::Mode::I2C_MASTER;
    i2c_cfg.pin_config.scl = daisy::Pin(daisy::PORTB, 8);
    i2c_cfg.pin_config.sda = daisy::Pin(daisy::PORTB, 9);
    if (hw.i2c.Init(i2c_cfg) != daisy::I2CHandle::Result::OK) FailForever(hw);

    if (!hw.expander.Init(hw.i2c, kPca9557Address))           FailForever(hw);
    if (!hw.dac.Init(hw.i2c, kMcp4728AddrFirst, kMcp4728AddrLast))
        FailForever(hw);
    if (!hw.dac.PulseLdac(hw.expander, kPca9557IoLdac)) FailForever(hw);

    daisy::DacHandle::Config dac_cfg;
    dac_cfg.target_samplerate = 48000u;
    dac_cfg.chn               = daisy::DacHandle::Channel::BOTH;
    dac_cfg.mode              = daisy::DacHandle::Mode::POLLING;
    dac_cfg.bitdepth          = daisy::DacHandle::BitDepth::BITS_12;
    dac_cfg.buff_state        = daisy::DacHandle::BufferState::ENABLED;
    if (hw.stm_dac.Init(dac_cfg) != daisy::DacHandle::Result::OK)
        FailForever(hw);
    if (hw.stm_dac.WriteValue(daisy::DacHandle::Channel::ONE, 2048u) != daisy::DacHandle::Result::OK
        || hw.stm_dac.WriteValue(daisy::DacHandle::Channel::TWO, 2048u) != daisy::DacHandle::Result::OK)
        FailForever(hw);

    detail::StartControlScan(hw);
    if (!V2InitScanReference()) FailForever(hw);

    V2Calibration cal{};
    V2DacCorrection correction{};
    if (!RunProcedure(hw, cal, correction)) FailForever(hw);

    /* Persist. Button pairs go white; the rings hold their latched
     * frame with zero data traffic while QSPI leaves memory-mapped
     * mode for the erase + write. */
    AllButtons(hw, kLedWhite);
    LedsShow(hw);
    daisy::System::Delay(5);
    hw.seed.adc.Stop();
    if (!V2PersistScanCalibration(hw, cal, correction)) FailForever(hw);

    /* Success: triple green flash, then solid green until the operator
     * releases both buttons (so the reboot doesn't re-enter cal). */
    hw.seed.SetLed(true);
    for (uint8_t i = 0; i < 3u; ++i)
    {
        hw.leds.Clear();
        AllRings(hw, kLedGreen);
        AllButtons(hw, kLedGreen);
        LedsShow(hw);
        daisy::System::Delay(180);
        hw.leds.Clear();
        LedsShow(hw);
        daisy::System::Delay(140);
    }
    hw.leds.Clear();
    AllRings(hw, kLedGreenHold);
    AllButtons(hw, kLedGreen);
    LedsShow(hw);

    daisy::GPIO b1, b2;
    b1.Init(kOnMcuBtnPins[0], daisy::GPIO::Mode::INPUT, daisy::GPIO::Pull::PULLUP);
    b2.Init(kOnMcuBtnPins[1], daisy::GPIO::Mode::INPUT, daisy::GPIO::Pull::PULLUP);
    while (!b1.Read() || !b2.Read())
        daisy::System::Delay(10);
    hw.seed.SetLed(false);
    hw.leds.Clear();
    LedsShow(hw);
    daisy::System::Delay(100);

    NVIC_SystemReset();
    while (true) {}  /* unreachable; satisfies [[noreturn]] on all paths */
}

} // namespace alchemy

#endif
