#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace media_benchmark {

struct ProcessStats {
    double userCpuMs = 0;
    double systemCpuMs = 0;
    std::uint64_t maxRssBytes = 0;
};

// CPU times are cumulative for the process. Peak RSS is never a delta.
[[nodiscard]] std::optional<ProcessStats> processStats();
[[nodiscard]] std::optional<std::uint64_t> currentRssBytes();
[[nodiscard]] std::string systemName();

} // namespace media_benchmark
