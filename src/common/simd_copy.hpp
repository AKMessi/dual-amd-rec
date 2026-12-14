#pragma once

#include <intrin.h>
#include <immintrin.h>

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace dualamd {

inline bool CpuSupportsAvx2() {
    static const bool supported = []() -> bool {
        int info[4]{};
        __cpuid(info, 0);
        if (info[0] < 7) {
            return false;
        }
        __cpuid(info, 1);
        const bool hasOsxsave = (info[2] & (1 << 27)) != 0;
        const bool hasAvx = (info[2] & (1 << 28)) != 0;
        if (!hasOsxsave || !hasAvx) {
            return false;
        }
        const unsigned long long xcr0 = _xgetbv(0);
        if ((xcr0 & 0x6ULL) != 0x6ULL) {
            return false;
        }
        int ext[4]{};
        __cpuidex(ext, 7, 0);
        return (ext[1] & (1 << 5)) != 0; // AVX2 bit
    }();
    return supported;
}

// Fast GPU-staging readback copy (RX 6400 D3D11_CPU_ACCESS_READ -> 64B-aligned host buffer).
// Uses AVX2 VMOVNTDQA streaming loads from write-combining/GTT memory. When nonTemporalDst is true
// (used for >=1440p planes that exceed a 4 MB APU L3 cache), pairs VMOVNTDQA with VMOVNTDQ streaming
// stores so 5.5-12.4 MB frames never evict active game data from the CPU L3 cache.
inline void CopyFromGpuStagingRow(uint8_t* dst, const uint8_t* src, size_t bytes, bool nonTemporalDst = false) {
    if (!CpuSupportsAvx2() || bytes < 128) {
        std::memcpy(dst, src, bytes);
        return;
    }

    size_t i = 0;
    while (i < bytes && ((reinterpret_cast<uintptr_t>(src + i) & 31u) != 0)) {
        dst[i] = src[i];
        ++i;
    }

    const bool dstAligned = ((reinterpret_cast<uintptr_t>(dst + i) & 31u) == 0);
    if (dstAligned && nonTemporalDst) {
        for (; i + 128 <= bytes; i += 128) {
            __m256i v0 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 0));
            __m256i v1 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 32));
            __m256i v2 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 64));
            __m256i v3 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 96));
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 0), v0);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 32), v1);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 64), v2);
            _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 96), v3);
        }
        for (; i + 32 <= bytes; i += 32) {
            _mm256_stream_si256(
                reinterpret_cast<__m256i*>(dst + i),
                _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i)));
        }
    } else if (dstAligned) {
        for (; i + 128 <= bytes; i += 128) {
            __m256i v0 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 0));
            __m256i v1 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 32));
            __m256i v2 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 64));
            __m256i v3 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 96));
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + i + 0), v0);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + i + 32), v1);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + i + 64), v2);
            _mm256_store_si256(reinterpret_cast<__m256i*>(dst + i + 96), v3);
        }
        for (; i + 32 <= bytes; i += 32) {
            _mm256_store_si256(
                reinterpret_cast<__m256i*>(dst + i),
                _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i)));
        }
    } else {
        for (; i + 128 <= bytes; i += 128) {
            __m256i v0 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 0));
            __m256i v1 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 32));
            __m256i v2 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 64));
            __m256i v3 = _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i + 96));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 0), v0);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 32), v1);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 64), v2);
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i + 96), v3);
        }
        for (; i + 32 <= bytes; i += 32) {
            _mm256_storeu_si256(
                reinterpret_cast<__m256i*>(dst + i),
                _mm256_stream_load_si256(reinterpret_cast<const __m256i*>(src + i)));
        }
    }

    if (i < bytes) {
        std::memcpy(dst + i, src + i, bytes - i);
    }
}

// Fast non-temporal GPU upload copy (host buffer -> Vega 8 D3D11_CPU_ACCESS_WRITE staging).
// Uses AVX2 VMOVNTDQ streaming stores to write directly to write-combining memory without
// polluting the Ryzen 3 3200G's 4 MB L3 cache (protects active game 1% low frametimes).
inline void CopyToGpuStagingRow(uint8_t* dst, const uint8_t* src, size_t bytes) {
    if (!CpuSupportsAvx2() || bytes < 128) {
        std::memcpy(dst, src, bytes);
        return;
    }

    size_t i = 0;
    while (i < bytes && ((reinterpret_cast<uintptr_t>(dst + i) & 31u) != 0)) {
        dst[i] = src[i];
        ++i;
    }

    for (; i + 128 <= bytes; i += 128) {
        __m256i v0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i + 0));
        __m256i v1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i + 32));
        __m256i v2 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i + 64));
        __m256i v3 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i + 96));
        _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 0), v0);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 32), v1);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 64), v2);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(dst + i + 96), v3);
    }
    for (; i + 32 <= bytes; i += 32) {
        _mm256_stream_si256(
            reinterpret_cast<__m256i*>(dst + i),
            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i)));
    }
    if (i < bytes) {
        std::memcpy(dst + i, src + i, bytes - i);
    }
}

inline void FlushNonTemporalStores() {
    if (CpuSupportsAvx2()) {
        _mm_sfence();
    }
}

inline void CopyPlaneFromGpuStaging(
    uint8_t* dst,
    size_t dstPitch,
    const uint8_t* src,
    size_t srcPitch,
    size_t rowBytes,
    uint32_t rows) {
    const size_t totalBytes = rowBytes * static_cast<size_t>(rows);
    // Planes >= 2.5 MB (1440p/4K Y or 4K UV) exceed typical APU L3 working sets; stream directly to RAM.
    const bool useNtDst = (totalBytes >= (2560u * 1024u));
    if (dstPitch == rowBytes && srcPitch == rowBytes) {
        CopyFromGpuStagingRow(dst, src, totalBytes, useNtDst);
        if (useNtDst) {
            FlushNonTemporalStores();
        }
        return;
    }
    if (!CpuSupportsAvx2() || rowBytes < 128) {
        for (uint32_t r = 0; r < rows; ++r) {
            std::memcpy(dst + static_cast<size_t>(r) * dstPitch,
                        src + static_cast<size_t>(r) * srcPitch,
                        rowBytes);
        }
        return;
    }
    for (uint32_t r = 0; r < rows; ++r) {
        CopyFromGpuStagingRow(
            dst + static_cast<size_t>(r) * dstPitch,
            src + static_cast<size_t>(r) * srcPitch,
            rowBytes,
            useNtDst);
    }
    if (useNtDst) {
        FlushNonTemporalStores();
    }
}

inline void CopyPlaneToGpuStaging(
    uint8_t* dst,
    size_t dstPitch,
    const uint8_t* src,
    size_t srcPitch,
    size_t rowBytes,
    uint32_t rows) {
    if (dstPitch == rowBytes && srcPitch == rowBytes) {
        CopyToGpuStagingRow(dst, src, rowBytes * static_cast<size_t>(rows));
        return;
    }
    if (!CpuSupportsAvx2() || rowBytes < 128) {
        for (uint32_t r = 0; r < rows; ++r) {
            std::memcpy(dst + static_cast<size_t>(r) * dstPitch,
                        src + static_cast<size_t>(r) * srcPitch,
                        rowBytes);
        }
        return;
    }
    for (uint32_t r = 0; r < rows; ++r) {
        CopyToGpuStagingRow(
            dst + static_cast<size_t>(r) * dstPitch,
            src + static_cast<size_t>(r) * srcPitch,
            rowBytes);
    }
}

} // namespace dualamd
