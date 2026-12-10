#include <qxs/metrics.hpp>
#include "ops_test_support.hpp"
#include <atomic>
#include <limits>
#include <thread>

using namespace qxs::metrics;
using test::check;
using test::ok;
using test::take;

int main()
{
    return test::run([]{
        auto registry = take(Registry::create({5, 8192}), "registry");
        auto counter = take(registry->add({"qxs_requests_total", "Requests\\count\nall", Kind::counter, {{"route", "a\"b\\c\n"}}, {}}), "counter");
        auto duplicate = take(registry->add({"qxs_requests_total", "Requests\\count\nall", Kind::counter, {{"route", "a\"b\\c\n"}}, {}}), "same series");
        auto second = take(registry->add({"qxs_requests_total", "Requests\\count\nall", Kind::counter, {{"route", "other"}}, {}}), "same family");
        check(!registry->add({"qxs_requests_total", "different", Kind::counter, {{"route", "third"}}, {}}), "family conflict");
        check(!registry->add({"qxs_requests_total", "Requests\\count\nall", Kind::counter, {{"other", "third"}}, {}}), "label schema conflict");
        auto gauge = take(registry->add({"qxs_depth", "Depth", Kind::gauge, {}, {}}), "gauge");
        auto histogram = take(registry->add({"qxs_latency_microseconds", "Latency", Kind::histogram, {{"method", "GET"}}, {10, 100, 1000}}), "histogram");
        check(!registry->add({"qxs_latency_microseconds_count", "collision", Kind::gauge, {}, {}}), "histogram name collision");
        check(!registry->add({"invalid-name", "invalid", Kind::gauge, {}, {}}), "invalid name");
        check(!registry->add({"bad", "invalid", Kind::histogram, {{"le", "1"}}, {1}}), "reserved le");
        check(!registry->add({"bad", "invalid", Kind::histogram, {}, {2, 1}}), "unsorted buckets");
        check(!registry->add({"bad", "invalid", Kind::gauge, {{"x", "1"}, {"x", "2"}}, {}}), "duplicate label");
        ok(duplicate.increment(7), "same series increment");
        ok(second.increment(2), "second series");
        std::atomic<bool> failed{false};
        std::vector<std::jthread> threads;
        for (int i = 0; i < 4; ++i)
            threads.emplace_back([&]{for (int n = 0; n < 1000; ++n) if (!counter.increment() || !histogram.observe(50)) failed = true;});
        threads.clear(); check(!failed, "concurrent increments");
        ok(histogram.observe(10), "boundary bucket"); ok(histogram.observe(1001), "infinite bucket");
        ok(gauge.set(-4), "negative gauge"); ok(gauge.add(9), "gauge add");
        check(!gauge.increment() && !counter.set(1), "wrong metric type");
        auto text = take(registry->prometheus(), "exposition");
        check(text.find("# HELP qxs_requests_total Requests\\\\count\\nall\n") != std::string::npos, "escaped help");
        check(text.find("qxs_requests_total{route=\"a\\\"b\\\\c\\n\"} 4007\n") != std::string::npos, "escaped label and counter");
        check(text.find("qxs_depth 5\n") != std::string::npos, "gauge exposition");
        check(text.find("qxs_latency_microseconds_bucket{method=\"GET\",le=\"10\"} 1\n") != std::string::npos, "first bucket");
        check(text.find("qxs_latency_microseconds_bucket{method=\"GET\",le=\"100\"} 4001\n") != std::string::npos, "cumulative bucket");
        check(text.find("qxs_latency_microseconds_bucket{method=\"GET\",le=\"+Inf\"} 4002\n") != std::string::npos, "infinite bucket");
        check(text.find("qxs_latency_microseconds_sum{method=\"GET\"} 201011\n") != std::string::npos, "histogram sum");
        auto big = take(registry->add({"big_total", "Big", Kind::counter, {}, {}}), "last series");
        check(!registry->add({"another_total", "Another", Kind::counter, {}, {}}), "cardinality cap");
        ok(big.increment(UINT64_MAX), "counter max"); check(!big.increment(), "counter overflow");
        ok(gauge.set(INT64_MAX), "gauge max"); check(!gauge.add(1), "gauge positive overflow");
        ok(gauge.set(INT64_MIN), "gauge min"); check(!gauge.add(-1), "gauge negative overflow");
        check(!histogram.observe(UINT64_MAX), "histogram sum overflow");
        auto small = take(Registry::create({1, 4}), "small exposition");
        (void)take(small->add({"a_total", "A", Kind::counter, {}, {}}), "small counter");
        check(!small->prometheus(), "no partial exposition");
        auto snap = take(registry->snapshot(), "snapshot");
        check(snap.size() == 5 && snap[0].counter == 4007 && snap[2].gauge == INT64_MIN && snap[3].count == 4002, "snapshot coherent");
        registry.reset(); ok(counter.increment(), "handle keeps state alive");
    });
}
