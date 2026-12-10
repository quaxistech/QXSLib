#include <qxs/health.hpp>
#include "ops_test_support.hpp"
#include <atomic>

using namespace std::chrono_literals;
using namespace qxs::health;
using test::check;
using test::ok;
using test::take;

int main()
{
    return test::run([]{
        auto h = take(Registry::create(3), "health registry");
        auto db = take(h->add({"postgres", Scope::readiness, true, 50ms}), "database dependency");
        auto worker = take(h->add({"worker", Scope::both, true, {}}), "worker dependency");
        auto provider = take(h->add({"provider", Scope::readiness, false, {}}), "optional provider");
        check(!h->add({"postgres"}) && !h->add({"other"}), "capacity or duplicate");
        auto s = take(h->snapshot(), "startup"); check(s.live && !s.ready, "startup liveness");
        ok(h->report(worker, Status::healthy), "worker live");
        ok(h->set_phase(Phase::running), "running");
        s = take(h->snapshot(), "unknown database"); check(s.live && !s.ready && s.degraded, "unknown required DB");
        ok(h->report(db, Status::healthy), "database ready");
        s = take(h->snapshot(), "optional missing"); check(s.live && s.ready && s.degraded, "optional does not block");
        ok(h->report(provider, Status::healthy), "provider healthy");
        ok(h->report(db, Status::degraded, 17), "db degraded");
        s = take(h->snapshot(), "degraded"); check(s.ready && s.degraded && s.dependencies[db].diagnostic == 17, "degraded still serving");
        std::this_thread::sleep_for(70ms);
        s = take(h->snapshot(), "stale"); check(s.live && !s.ready && s.dependencies[db].stale, "TTL expiration");
        ok(h->report(db, Status::healthy), "DB recovered");
        ok(h->report(worker, Status::unhealthy), "worker fatal");
        s = take(h->snapshot(), "unhealthy worker"); check(!s.live && !s.ready, "required liveness");
        ok(h->report(worker, Status::healthy), "worker recovered");
        std::atomic<bool> failed{false};
        std::jthread report([&]{for (int i = 0; i < 1000; ++i) if (!h->report(db, Status::healthy)) failed = true;});
        for (int i = 0; i < 1000; ++i) if (!h->snapshot()) failed = true;
        report.join(); check(!failed, "concurrent scrape/report");
        check(!h->add({"late"}), "registration closed");
        ok(h->set_phase(Phase::stopping), "stopping");
        s = take(h->snapshot(), "drain"); check(s.live && !s.ready, "readiness withdrawn");
        ok(h->set_phase(Phase::stopped), "stopped");
        s = take(h->snapshot(), "terminal"); check(!s.live && !s.ready, "stopped");
        check(!h->set_phase(Phase::running) && !h->report(db, Status::healthy), "terminal phase immutable");
    });
}
