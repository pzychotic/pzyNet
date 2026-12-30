#include "netbench/statistics.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

using Catch::Approx;

TEST_CASE("netbench statistics of an odd number of unsorted samples", "[examples][netbench]")
{
    const netbench::Statistics s = netbench::summarize({5.0, 1.0, 9.0}, 0);
    CHECK(s.count == 3);
    CHECK(s.min == Approx(1.0));
    CHECK(s.median == Approx(5.0));
    CHECK(s.mean == Approx(5.0));
    CHECK(s.p95 == Approx(9.0));
    CHECK(s.max == Approx(9.0));
    CHECK(s.loss_percent() == Approx(0.0));
}

TEST_CASE("netbench median of an even number of samples lies between the middle two", "[examples][netbench]")
{
    const netbench::Statistics s = netbench::summarize({10.0, 1.0, 2.0, 4.0}, 0);
    CHECK(s.median == Approx(3.0));
    CHECK(s.mean == Approx(4.25));
}

TEST_CASE("netbench statistics of a single sample", "[examples][netbench]")
{
    const netbench::Statistics s = netbench::summarize({2.5}, 0);
    CHECK(s.min == Approx(2.5));
    CHECK(s.median == Approx(2.5));
    CHECK(s.p95 == Approx(2.5));
    CHECK(s.max == Approx(2.5));
}

TEST_CASE("netbench p95 is the smallest sample that covers 95 percent", "[examples][netbench]")
{
    std::vector<double> samples;
    for (int i = 19; i >= 1; --i)
        samples.push_back(i);
    CHECK(netbench::summarize(samples, 0).p95 == Approx(19.0)); // 18 of 19 are only 94.7 %
    samples.push_back(20.0);
    CHECK(netbench::summarize(samples, 0).p95 == Approx(19.0)); // 19 of 20 are exactly 95 %
    samples.push_back(21.0);
    CHECK(netbench::summarize(samples, 0).p95 == Approx(20.0)); // 20 of 21
}

TEST_CASE("netbench loss counts lost round trips against all of them", "[examples][netbench]")
{
    CHECK(netbench::summarize({1.0, 1.0, 1.0}, 1).loss_percent() == Approx(25.0));

    const netbench::Statistics all_lost = netbench::summarize({}, 10);
    CHECK(all_lost.count == 0);
    CHECK(all_lost.loss_percent() == Approx(100.0));

    CHECK(netbench::summarize({}, 0).loss_percent() == Approx(0.0));
}
