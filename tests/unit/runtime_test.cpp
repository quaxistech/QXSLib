#include <qxs/runtime.hpp>
#include "ops_test_support.hpp"
#include <atomic>

using namespace std::chrono_literals;
using namespace qxs::runtime;
using qxs::health::Phase;
using test::check;
using test::ok;
using test::take;

namespace
{
    void normal()
    {
        std::vector<int> order;
        std::atomic<bool> task_finished{false};
        auto r = take(Runtime::create(), "runtime");
        auto id = take(r->health().add({"db", qxs::health::Scope::readiness, true, {}}), "health dependency");
        for (int i = 1; i <= 2; ++i)
        {
            ok(r->add({"hook" + std::to_string(i),
                [&, i](Control) -> qxs::Result<void>{order.push_back(i); return {};},
                [&, i](Control) -> qxs::Result<void>{
                    check(!take(r->health().snapshot(), "quiesce health").ready, "readiness off before quiesce");
                    order.push_back(10 + i); return {};
                },
                [&, i](Control) -> qxs::Result<void>{
                    check(task_finished, "pool joined before cleanup"); order.push_back(20 + i); return {};
                }}), "register hook");
        }
        ok(r->start(), "start");
        ok(r->health().report(id, qxs::health::Status::healthy), "db ready");
        check(take(r->health().snapshot(), "running").ready, "readiness");
        auto ticket = take(r->pool().submit([&](Control) -> qxs::Result<void>{
            std::this_thread::sleep_for(20ms); task_finished = true; return {};
        }), "drain task");
        std::jthread stopper([&]{r->request_stop();}); stopper.join();
        check(r->token().stop_requested(), "runtime stop token");
        ok(r->shutdown(qxs::concurrency::StopMode::drain, {Control::Clock::now() + 2s, {}}), "drain shutdown");
        check(order == std::vector<int>({1,2,12,11,22,21}), "hook order");
        check(ticket.future().get().started && !ticket.future().get().error, "drained");
        check(take(r->health().snapshot(), "stopped").phase == Phase::stopped, "terminal health");
        ok(r->shutdown(), "idempotent shutdown"); check(!r->start(), "no restart");
    }
    void rollback()
    {
        std::vector<int> order;
        auto r = take(Runtime::create(), "rollback runtime");
        for (int i = 1; i <= 3; ++i)
            ok(r->add({"hook" + std::to_string(i),
                [&, i](Control) -> qxs::Result<void>{
                    order.push_back(i);
                    if (i == 2) return std::unexpected(std::make_error_code(std::errc::permission_denied));
                    return {};
                },
                [&, i](Control c) -> qxs::Result<void>{check(!c.stop.stop_requested(), "rollback control not canceled"); order.push_back(10 + i); return {};},
                [&, i](Control) -> qxs::Result<void>{order.push_back(20 + i); if (i == 2) throw 1; return {};}}), "rollback hook");
        auto start = r->start(); check(!start && start.error() == std::errc::permission_denied, "primary error preserved");
        check(order == std::vector<int>({1,2,12,11,22,21}), "partial startup reversed, third never started");
        check(r->errors().size() == 2 && r->errors()[0].step == Step::startup && r->errors()[1].step == Step::cleanup, "all errors recorded");
        check(take(r->health().snapshot(), "failed").phase == Phase::failed, "failed phase");
    }
    void drain_timeout()
    {
        std::atomic<bool> entered{false};
        auto r = take(Runtime::create(), "timeout runtime"); ok(r->start(), "start");
        auto ticket = take(r->pool().submit([&](Control c){
            entered = true;
            while (qxs::ops::check(c)) std::this_thread::sleep_for(1ms);
            return qxs::ops::check(c);
        }, {Control::Clock::now() + 5s, {}}), "active");
        test::until([&]{return entered.load();}, "task entered");
        auto result = r->shutdown(qxs::concurrency::StopMode::drain, {Control::Clock::now() + 20ms, {}});
        check(!result && result.error() == std::errc::timed_out && ticket.future().get().error == std::errc::operation_canceled, "drain escalates cancel");
    }
}
int main() { return test::run([]{normal(); rollback(); drain_timeout();}); }
