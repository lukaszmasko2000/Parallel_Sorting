#pragma once

#include "c_sorts.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <thread>

#if defined(__linux__)
    #include <unistd.h>
#elif defined(_WIN32)
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
    #include <vector>
#endif

enum class SortAlgo {
    SeqQuick,
    SeqCounting,
    ParQuick,
    ParMerge,
    ParRadix,
    ParBucket
};

struct DispatchPlan {
    SortAlgo         algo;
    int              threads;
    std::string_view algo_name;
    std::string_view reason;
};

struct HardwareProfile {
    std::size_t l2_bytes          = 512 * 1024;
    std::size_t l3_bytes          = 12 * 1024 * 1024;
    int         max_threads_cache = 4;
    int         max_threads_ram   = 4;
};

inline HardwareProfile detect_hardware_profile() {
    HardwareProfile hw{};
    int logical = static_cast<int>(std::max(1u, std::thread::hardware_concurrency()));

#if defined(__linux__)
    long l2 = sysconf(_SC_LEVEL2_CACHE_SIZE);
    long l3 = sysconf(_SC_LEVEL3_CACHE_SIZE);
    if (l2 > 0) hw.l2_bytes = static_cast<std::size_t>(l2);
    if (l3 > 0) hw.l3_bytes = static_cast<std::size_t>(l3);
#elif defined(_WIN32)
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationCache, nullptr, &len);
    if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && len > 0) {
        std::vector<uint8_t> buf(len);
        auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data());
        if (GetLogicalProcessorInformationEx(RelationCache, info, &len)) {
            std::size_t max_l2 = 0, max_l3 = 0;
            DWORD offset = 0;
            while (offset < len) {
                auto* curr = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data() + offset);
                if (curr->Relationship == RelationCache) {
                    if (curr->Cache.Level == 2) max_l2 = std::max<std::size_t>(max_l2, curr->Cache.CacheSize);
                    if (curr->Cache.Level == 3) max_l3 = std::max<std::size_t>(max_l3, curr->Cache.CacheSize);
                }
                offset += curr->Size;
            }
            if (max_l2 > 0) hw.l2_bytes = max_l2;
            if (max_l3 > 0) hw.l3_bytes = max_l3;
        }
    }
#endif

    // Tutaj docelowo wstawiasz swoje wykalibrowane progi E(p) >= 70%
    hw.max_threads_cache = logical;
    hw.max_threads_ram   = std::max(1, logical / 2);
    return hw;
}

inline const HardwareProfile& get_hardware_profile() {
    static const HardwareProfile profile = detect_hardware_profile();
    return profile;
}

struct SampleStats {
    double ordered_ratio   = 0.0;
    double duplicate_ratio = 0.0;
    double skew_ratio      = 0.0;
};

inline SampleStats probe_float_input(std::span<const float> data) {
    constexpr std::size_t kSamples = 64;
    SampleStats stats{};

    const std::size_t step = data.size() / kSamples;
    float samples[kSamples];

    const float* src = data.data();
    float* dst = samples;
    float* dst_end = samples + kSamples; 

    std::size_t ordered_pairs = 0;
    float prev = *src;
    float min_v = prev;
    float max_v = prev;

    while (dst < dst_end) {
        float v = *src;
        *dst++ = v;
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
        if (v >= prev) ++ordered_pairs;
        prev = v;
        src += step;
    }

    stats.ordered_ratio = static_cast<double>(ordered_pairs) / kSamples;
    std::sort(samples, dst_end);

    std::size_t dups = 0;
    double sum = samples[0];
    for (std::size_t i = 1; i < kSamples; ++i) {
        if (samples[i] == samples[i - 1]) ++dups;
        sum += samples[i];
    }
    stats.duplicate_ratio = static_cast<double>(dups) / (kSamples - 1);

    const double range = static_cast<double>(max_v) - static_cast<double>(min_v);
    if (range > 0.0) {
        const double mean   = sum / kSamples;
        const double median = static_cast<double>(samples[kSamples / 2]);
        stats.skew_ratio    = std::abs(mean - median) / range;
    }

    return stats;
}

inline DispatchPlan select_plan(std::span<const float> data, const HardwareProfile& hw) {
    const std::size_t n     = data.size();
    const std::size_t bytes = n * sizeof(float);

    // 1. Mikro-tablice i dane mieszczące się w Cache L2 -> brak narzutu wątków
    if (n <= 64) {
        return {SortAlgo::SeqQuick, 1, "sequential_quick_sort", "Mikro-tablica (<= 64 elem.)"};
    }
    if (bytes <= hw.l2_bytes) {
        const auto st = probe_float_input(data);
        if (st.ordered_ratio > 0.92) {
            return {SortAlgo::SeqQuick, 1, "sequential_quick_sort", "Cache L2 + dane niemal posortowane"};
        }
        return {SortAlgo::SeqCounting, 1, "sequential_counting_sort", "Cache L2 -> 1T liniowy (bez barier)"};
    }

    // 2. Większe zbiory -> badamy rozkład wejścia
    const auto st = probe_float_input(data);
    if (st.ordered_ratio > 0.96) {
        return {SortAlgo::SeqQuick, 1, "sequential_quick_sort", "Dane niemal posortowane (>96%)"};
    }

    const double l3_fill = static_cast<double>(bytes) / static_cast<double>(hw.l3_bytes);
    const int cap        = (bytes <= hw.l3_bytes) ? hw.max_threads_cache : hw.max_threads_ram;
    const int threads    = std::clamp(static_cast<int>(std::ceil(l3_fill * cap)), 2, std::max(2, cap));

    // 3. Granica Cache L3 -> kontrola śladu pamięciowego (1xN vs 3xN)
    if (bytes <= hw.l3_bytes) {
        if (bytes * 3 > hw.l3_bytes) {
            return {SortAlgo::ParQuick, threads, "parallel_quick_sort", "Granica L3: in-place (1xN) miesci sie w cache"};
        }
        return {SortAlgo::ParRadix, threads, "parallel_radix_sort", "Wnetrze L3: liniowy Radix LSD"};
    }

    // 4. Strefa RAM-bound -> dobór pod rozkład i przepustowość pamięci
    if (st.skew_ratio < 0.20 && st.duplicate_ratio < 0.25) {
        return {SortAlgo::ParBucket, threads, "parallel_bucket_sort", "RAM + rozklad rownomierny (niska skosnosc)"};
    }
    if (st.duplicate_ratio > 0.50) {
        return {SortAlgo::ParRadix, threads, "parallel_radix_sort", "RAM + duzo duplikatow (Radix odporny na rozklad)"};
    }
    return {SortAlgo::ParRadix, threads, "parallel_radix_sort", "RAM + dane skosne (unikamy kumulacji w kubelkach)"};
}

inline DispatchPlan auto_sort(std::span<float> data, int* err_out = nullptr) {
    if (data.size() < 2) {
        if (err_out) *err_out = 0;
        return {SortAlgo::SeqQuick, 1, "noop", "Tablica < 2 elementow"};
    }

    const auto& hw  = get_hardware_profile();
    const auto plan = select_plan(data, hw);
    int rc = 0;

    switch (plan.algo) {
        case SortAlgo::SeqQuick:
            sequential_quick_sort(data.data(), data.size());
            break;
        case SortAlgo::SeqCounting:
            rc = sequential_counting_sort(data.data(), data.size());
            break;
        case SortAlgo::ParQuick:
            parallel_quick_sort(data.data(), data.size(), plan.threads);
            break;
        case SortAlgo::ParMerge:
            rc = parallel_merge_sort(data.data(), data.size(), plan.threads);
            break;
        case SortAlgo::ParRadix:
            rc = parallel_radix_sort(data.data(), data.size(), plan.threads);
            break;
        case SortAlgo::ParBucket:
            rc = parallel_bucket_sort(data.data(), data.size(), plan.threads);
            break;
    }

    if (err_out) *err_out = rc;
    return plan;
}

extern "C" inline int auto_sort_f32(float* array, size_t count) {
    if (array == nullptr || count < 2) return 0;
    int rc = 0;
    auto_sort(std::span<float>(array, count), &rc);
    return rc;
}