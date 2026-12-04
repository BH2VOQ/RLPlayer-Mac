// SPDX-License-Identifier: GPL-3.0-or-later
// Build-time reference measurements of the production resampler coefficients.
#include "dsp/resampler.h"
#include "dsp/fft.h"

#include <fstream>
#include <iomanip>
#include <iostream>
#include <locale>
#include <utility>

namespace {
using namespace rta::dsp;
constexpr size_t gridSize = 32768;

void measure(std::ostream& out, const FilterPreset& preset) {
    ResamplerConfig config;
    config.inRate = preset.forNx ? 96000 : 44100;
    config.outRate = config.inRate * (preset.twoStage ? 8 : 4);
    config.channels = 1;
    apply_preset(config, preset);
    PolyphaseResampler resampler(config);
    std::vector<double> impulse;
    resampler.prototype_into(impulse);
    const auto peakIt = std::max_element(impulse.begin(), impulse.end(),
        [](double a, double b) { return std::abs(a) < std::abs(b); });
    const size_t peak = size_t(peakIt - impulse.begin());
    const double amplitude = std::abs(*peakIt);
    std::vector<cplx> spectrum(gridSize), moment(gridSize);
    size_t first = peak, last = peak;
    for (size_t n = 0; n < impulse.size(); ++n) {
        // Folding retains every coefficient's contribution at exact DFT grid points.
        spectrum[n % gridSize] += impulse[n];
        moment[n % gridSize] += double(n) * impulse[n];
        if (std::abs(impulse[n]) >= amplitude * .001) {
            first = std::min(first, n);
            last = std::max(last, n);
        }
    }
    fft(spectrum);
    fft(moment);
    const double dc = std::abs(spectrum.front());
    if (!(dc > 0) || !std::isfinite(dc))
        throw std::runtime_error("Invalid DC gain in " + std::string(preset.name));
    auto db = [&](size_t bin) {
        return 20 * std::log10(std::max(std::abs(spectrum[bin]) / dc, 1e-16));
    };
    const double hzPerBin = double(config.outRate) / gridSize;
    const double nyquist = config.inRate * .5;
    const double passHz = nyquist * (preset.apodizing ? preset.apodF1 : 1 - preset.transition);
    const size_t passBin = size_t(passHz / hzPerBin);
    const size_t stopBin = size_t(std::ceil(nyquist / hzPerBin));
    double passMin = 0, passMax = 0, stopPeak = -320;
    for (size_t i = 0; i <= passBin; ++i) {
        passMin = std::min(passMin, db(i));
        passMax = std::max(passMax, db(i));
    }
    for (size_t i = stopBin; i <= gridSize / 2; ++i) stopPeak = std::max(stopPeak, db(i));

    out << "{\"ok\":true,\"name\":\"" << preset.name << "\",\"inRate\":" << config.inRate
        << ",\"outRate\":" << config.outRate << ",\"taps\":" << resampler.coefficient_count()
        << ",\"stages\":" << (resampler.two_stage() ? 2 : 1)
        << ",\"passHz\":" << passHz << ",\"stopHz\":" << nyquist
        << ",\"passRippleDb\":" << passMax - passMin << ",\"stopPeakDb\":" << stopPeak
        << ",\"gridHz\":" << hzPerBin
        << ",\"preMs\":" << 1000. * (peak - first) / config.outRate
        << ",\"postMs\":" << 1000. * (last - peak) / config.outRate;
    auto series = [&](const char* key, size_t count, const auto& point) {
        out << ",\"" << key << "\":[";
        for (size_t i = 0; i < count; ++i) {
            const auto [x, y] = point(i);
            if (!std::isfinite(x) || !std::isfinite(y))
                throw std::runtime_error(std::string("Non-finite ") + key + " for " + preset.name);
            if (i) out << ',';
            out << '[' << x << ',' << y << ']';
        }
        out << ']';
    };
    series("response", 257, [&](size_t i) {
        const size_t bin = i * (gridSize / 512);
        return std::pair{hzPerBin * bin, db(bin)};
    });
    series("passband", 129, [&](size_t i) {
        const size_t bin = i * passBin / 128;
        return std::pair{hzPerBin * bin, db(bin)};
    });
    series("delay", 129, [&](size_t i) {
        const size_t bin = i * passBin / 128;
        return std::pair{hzPerBin * bin, 1000. * (moment[bin] / spectrum[bin]).real() / config.outRate};
    });
    const size_t impulseStart = peak > 128 ? peak - 128 : 0;
    const size_t impulseEnd = std::min(impulse.size(), peak + 129);
    series("impulse", impulseEnd - impulseStart, [&](size_t i) {
        const size_t n = impulseStart + i;
        return std::pair{1000. * (double(n) - double(peak)) / config.outRate, impulse[n] / amplitude};
    });
    out << '}';
}
}

int main(int argc, char** argv) {
    if (argc != 2) {
        std::cerr << "usage: filter_detail_reference OUTPUT_HEADER\n";
        return 2;
    }
    std::ofstream out(argv[1]);
    out.imbue(std::locale::classic());
    out << std::setprecision(9)
        << "#pragma once\n#include <string_view>\n"
           "struct FilterDetailReference { std::string_view name, json; };\n"
           "inline constexpr FilterDetailReference kFilterDetails[] = {\n";
    try {
        for (const auto& preset : filter_presets()) {
            out << "{\"" << preset.name << "\", R\"json(";
            measure(out, preset);
            out << ")json\"},\n";
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    out << "};\n";
    out.close();
    return out ? 0 : 1;
}
