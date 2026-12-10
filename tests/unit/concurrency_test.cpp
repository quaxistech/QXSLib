#include <qxs/concurrency.hpp>
#include "ops_test_support.hpp"
#include <atomic>
#include <latch>
#include <vector>

using namespace std::chrono_literals;
using namespace qxs::concurrency;
using test::check;
using test::take;
using test::ok;

namespace
{
    Completion done(const Ticket& t)
    {
        check(t.future().wait_for(5s) == std::future_status::ready, "completion timeout");
        return t.future().get();
    }
    void pool_test()
    {
        std::atomic<bool> entered{false};
        std::stop_source external;
        auto p = take(Pool::create({1, 2}), "pool");
        auto active = take(p->submit([&](Control c) -> qxs::Result<void>{
            entered = true;
            while (qxs::ops::check(c)) std::this_thread::sleep_for(1ms);
            return qxs::ops::check(c);
        }, {Clock::now() + 5s, external.get_token()}), "active");
        test::until([&]{return entered.load();}, "enter active");
        auto expired = take(p->submit([](Control) -> qxs::Result<void>{ throw std::runtime_error("unexpected start"); },
            {Clock::now() + 20ms, {}}), "pending deadline");
        auto canceled = take(p->submit([](Control) -> qxs::Result<void>{ throw std::runtime_error("unexpected start"); }), "pending cancel");
        check(!p->submit([](Control) -> qxs::Result<void>{ return {}; }), "bounded queue");
        check(canceled.request_stop(), "ticket cancel");
        std::this_thread::sleep_for(30ms);
        check(external.request_stop(), "external cancel");
        const auto a = done(active), b = done(expired), c = done(canceled);
        check(a.started && a.error == std::errc::operation_canceled, "active canceled");
        check(!b.started && b.error == std::errc::timed_out, "absolute deadline");
        check(!c.started && c.error == std::errc::operation_canceled, "pending canceled");
        auto good = take(p->submit([n = std::make_unique<int>(42)](Control) -> qxs::Result<void>{
            if (*n != 42) return std::unexpected(std::make_error_code(std::errc::invalid_argument));
            return {};
        }), "move-only task");
        auto threw = take(p->submit([](Control) -> qxs::Result<void>{ throw 123; }), "throwing task");
        check(done(good).started && !done(good).error, "success");
        check(done(threw).error == std::errc::io_error, "exception boundary");
        p->shutdown(); p->join();
        const auto s = p->statistics();
        check(s.accepted == 5 && s.completed == 5 && s.failed == 4 && s.rejected == 1 && s.running == 0 && !s.accepting, "pool statistics");
        check(!p->submit([](Control) -> qxs::Result<void>{return {}; }), "closed pool");
    }
    void cancel_test()
    {
        std::atomic<int> entered{0};
        auto p = take(Pool::create({2, 64}), "cancel pool");
        std::vector<Ticket> tickets;
        for (int i = 0; i < 32; ++i)
            tickets.push_back(take(p->submit([&](Control c){
                ++entered;
                // stop_callback может reenter statistics() и shutdown().
                std::stop_callback cb(c.stop, [&]() noexcept { (void)p->statistics(); });
                while (qxs::ops::check(c)) std::this_thread::sleep_for(1ms);
                return qxs::ops::check(c);
            }, {Clock::now() + 5s, {}}), "admission"));
        test::until([&]{return entered == 2;}, "both active");
        p->shutdown(StopMode::cancel); p->join();
        for (const auto& t : tickets) check(done(t).error == std::errc::operation_canceled, "cancel all");
        check(entered == 2 && p->statistics().completed == 32, "pending never executed");
    }
    void scheduler_test()
    {
        std::atomic<int> active{0}, runs{0}, overlaps{0}, once{0};
        std::atomic<bool> future_ran{false};
        auto p = take(Pool::create({3, 32}), "scheduler pool");
        auto s = take(Scheduler::create(p, {4, 1ms}), "scheduler");
        auto id = take(s->add({Clock::now(), 5ms, 1s, Cadence::fixed_rate_skip}, [&](Control c) -> qxs::Result<void>{
            if (++active != 1) ++overlaps;
            ++runs;
            for (int i = 0; i < 30 && qxs::ops::check(c); ++i) std::this_thread::sleep_for(1ms);
            --active;
            return qxs::ops::check(c);
        }), "periodic");
        (void)take(s->add({Clock::now(), 0ms, 1s}, [&](Control) -> qxs::Result<void>{++once; return {};}), "one shot");
        test::until([&]{return runs >= 3 && once == 1;}, "scheduler progress");
        ok(s->cancel(id), "cancel periodic");
        ok(p->wait_idle({Clock::now() + 5s, {}}), "periodic stop");
        check(active == 0, "periodic task finished");
        auto before = runs.load(); std::this_thread::sleep_for(40ms);
        check(runs == before && overlaps == 0 && once == 1, "no replay or overlap");
        test::until([&]{return s->statistics().registered == 0;}, "one shot removed");
        check(s->statistics().skipped > 0, "fixed rate skipped ticks");
        auto future = take(s->add({Clock::now() + 2s, 0ms, 1s}, [&](Control) -> qxs::Result<void>{future_ran = true; return {};}), "future");
        ok(s->cancel(future), "cancel before due");
        s->shutdown(); s->join(); p->shutdown(); p->join();
        check(!future_ran && !s->statistics().accepting, "scheduler shutdown");
    }
}
int main() { return test::run([]{pool_test(); cancel_test(); scheduler_test();}); }
