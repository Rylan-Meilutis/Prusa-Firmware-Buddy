/// @file
#pragma once

#include <inplace_vector.hpp>

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <type_traits>

namespace phase_stepping {

/// Maximum number of peaks to keep per harmonic.
/// Keeping fewer peaks reduces memory use and the O(N*M) anchor search of the harmonic matching.
inline constexpr size_t max_peaks_per_harmonic = 4;

struct SignalPeak {
    size_t idx;
    float prominence;
};

/// Finds local peaks in the signal given by a pair of random-access iterators to float.
/// Returns at most max_peaks_per_harmonic peaks sorted by prominence (descending).
/// Prominence is relative to the highest sample of the signal.
/// Returns no peaks for fewer than 3 samples, and only the highest sample if no peak reaches min_prominence.
/// Uses a two-pass approach to avoid O(N) auxiliary arrays for the minimums left and right of a peak.
template <typename It>
stdext::inplace_vector<SignalPeak, max_peaks_per_harmonic> find_peaks(It begin, It end, float min_prominence) {
    static_assert(std::is_same_v<typename std::iterator_traits<It>::value_type, float>);
    static_assert(std::is_same_v<typename std::iterator_traits<It>::iterator_category, std::random_access_iterator_tag>);

    const size_t signal_size = std::distance(begin, end);
    auto signal_val = [begin](size_t i) { return *(begin + i); };

    if (signal_size < 3) {
        return {};
    }

    // The lower of the left and right minima is the global minimum for
    // every peak. Keep the same reverse traversal (including tie order)
    // without allocating a second buffer on the firmware heap.
    const auto [minimum, maximum] = std::minmax_element(begin, end);
    const float signal_max = *maximum;
    stdext::inplace_vector<SignalPeak, max_peaks_per_harmonic> peaks;
    for (size_t i = signal_size - 2; i > 0; --i) {
        if (!(signal_val(i) > signal_val(i - 1) && signal_val(i) > signal_val(i + 1))) {
            continue;
        }
        const float abs_prominence = signal_val(i) - *minimum;
        float prominence = abs_prominence / signal_max;

        if (prominence < min_prominence) {
            continue;
        }

        if (peaks.size() == max_peaks_per_harmonic) {
            if (prominence <= peaks.back().prominence) {
                continue;
            }
            peaks.pop_back();
        }

        // Insert into bounded container, maintaining descending prominence order
        auto ins_pos = std::upper_bound(peaks.begin(), peaks.end(), prominence,
            [](float p, const SignalPeak &peak) { return p > peak.prominence; });
        peaks.insert(ins_pos, SignalPeak { i, prominence });
    }

    if (peaks.empty()) {
        // No prominent peak found; return the highest value as fallback
        size_t max_idx = std::distance(begin, std::max_element(begin, end));
        return { SignalPeak { max_idx, 1.f } };
    }

    return peaks;
}

} // namespace phase_stepping
