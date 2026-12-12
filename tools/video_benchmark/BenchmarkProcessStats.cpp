#include "BenchmarkProcessStats.h"

#if defined(_WIN32)
#include <windows.h>
#include <psapi.h>
#else
#include <sys/resource.h>
#include <sys/utsname.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <fstream>
#include <limits>
#include <unistd.h>
#endif
#endif

namespace media_benchmark {

#if defined(_WIN32)
namespace {

double cpuMilliseconds(const FILETIME& time)
{
    const auto ticks = (static_cast<std::uint64_t>(time.dwHighDateTime) << 32)
        | time.dwLowDateTime;
    return static_cast<double>(ticks) / 10'000.0; // FILETIME counts 100 ns units.
}

bool readMemoryCounters(PROCESS_MEMORY_COUNTERS& counters)
{
    counters.cb = sizeof(counters);
    return GetProcessMemoryInfo(GetCurrentProcess(), &counters, counters.cb) != 0;
}

} // namespace

std::optional<ProcessStats> processStats()
{
    FILETIME creation {}, exit {}, kernel {}, user {};
    PROCESS_MEMORY_COUNTERS counters {};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)
        || !readMemoryCounters(counters)) {
        return std::nullopt;
    }
    return ProcessStats {
        cpuMilliseconds(user),
        cpuMilliseconds(kernel),
        counters.PeakWorkingSetSize,
    };
}

std::optional<std::uint64_t> currentRssBytes()
{
    PROCESS_MEMORY_COUNTERS counters {};
    if (!readMemoryCounters(counters) || counters.WorkingSetSize == 0)
        return std::nullopt;
    return counters.WorkingSetSize;
}

std::string systemName()
{
    SYSTEM_INFO info {};
    GetNativeSystemInfo(&info);
    switch (info.wProcessorArchitecture) {
    case PROCESSOR_ARCHITECTURE_AMD64: return "Windows x86_64";
    case PROCESSOR_ARCHITECTURE_ARM64: return "Windows arm64";
    case PROCESSOR_ARCHITECTURE_INTEL: return "Windows x86";
    default: return "Windows";
    }
}
#else
std::optional<ProcessStats> processStats()
{
    rusage usage {};
    if (getrusage(RUSAGE_SELF, &usage) != 0)
        return std::nullopt;
    const auto cpuMilliseconds = [](const timeval& time) {
        return static_cast<double>(time.tv_sec) * 1000.0 + time.tv_usec / 1000.0;
    };
    auto peakBytes = static_cast<std::uint64_t>(usage.ru_maxrss);
#if !defined(__APPLE__)
    peakBytes *= 1024; // Linux reports KiB, macOS reports bytes.
#endif
    return ProcessStats {
        cpuMilliseconds(usage.ru_utime),
        cpuMilliseconds(usage.ru_stime),
        peakBytes,
    };
}

std::optional<std::uint64_t> currentRssBytes()
{
#if defined(__APPLE__)
    mach_task_basic_info_data_t info {};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS
        || info.resident_size == 0) {
        return std::nullopt;
    }
    return static_cast<std::uint64_t>(info.resident_size);
#elif defined(__linux__)
    // statm reports virtual size and the current resident set in pages.
    std::ifstream statm("/proc/self/statm");
    std::uint64_t virtualPages = 0;
    std::uint64_t residentPages = 0;
    const long pageSize = sysconf(_SC_PAGESIZE);
    if (!(statm >> virtualPages >> residentPages) || residentPages == 0 || pageSize <= 0
        || residentPages > std::numeric_limits<std::uint64_t>::max() / pageSize) {
        return std::nullopt;
    }
    return residentPages * pageSize;
#else
    return std::nullopt;
#endif
}

std::string systemName()
{
    utsname info {};
    if (uname(&info) != 0)
        return "unknown";
    return std::string(info.sysname) + " " + info.release + " " + info.machine;
}
#endif

} // namespace media_benchmark
