// Round-trip time statistics for netbench_client.
#pragma once

#include <algorithm>
#include <cstddef>
#include <numeric>
#include <vector>

namespace netbench
{

/// Times are in milliseconds, and zero when there are no samples.
struct Statistics
{
    std::size_t count = 0; ///< completed round trips
    std::size_t lost = 0;
    double min = 0;
    double median = 0;
    double mean = 0;
    double p95 = 0;
    double max = 0;

    double loss_percent() const
    {
        const std::size_t total = count + lost;
        return total == 0 ? 0.0 : 100.0 * static_cast<double>(lost) / static_cast<double>(total);
    }
};

/// Summarises the times of the completed round trips. The median of an even number of samples is the mean of
/// the middle two; p95 is the smallest sample that at least 95 % of the samples do not exceed.
inline Statistics summarize(std::vector<double> samples, std::size_t lost)
{
    Statistics result;
    result.count = samples.size();
    result.lost = lost;
    if (samples.empty())
        return result;

    std::sort(samples.begin(), samples.end());
    const std::size_t n = samples.size();
    result.min = samples.front();
    result.max = samples.back();
    result.median = (samples[(n - 1) / 2] + samples[n / 2]) / 2;
    result.mean = std::accumulate(samples.begin(), samples.end(), 0.0) / static_cast<double>(n);
    result.p95 = samples[(95 * n + 99) / 100 - 1];
    return result;
}

} // namespace netbench
