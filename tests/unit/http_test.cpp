#include "http_dns_fixture.hpp"

#include <qxs/http/client.hpp>
#include <qxs/net/error.hpp>

// CURL нужен только тесту для проверки negotiated HTTP version
// и доступности HTTP/2 в конкретной сборке libcurl.
#include <curl/curl.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <thread>

namespace
{
    using namespace std::chrono_literals;
    namespace http = qxs::http;
    namespace net = qxs::net;

    // Не assert: проверки остаются активными в Release (NDEBUG).
    void check(bool result, std::string_view message)
    {
        if (!result) throw std::runtime_error(std::string(message));
    }

    template<class T>
    T take(qxs::Result<T> result)
    {
        if (!result) throw std::system_error(result.error());
        return std::move(*result);
    }

    http::Request request(const std::string& base, std::string_view path,
                          std::chrono::milliseconds timeout = 5s)
    {
        auto url = take(net::parse_url(base));
        const std::array local{boost::asio::ip::make_address("127.0.0.1"),
                               boost::asio::ip::make_address("::1")};
        return {base + std::string(path), take(net::Deadline::after(timeout)),
                take(net::EndpointPolicy::trusted_origin(url, local))};
    }

    // move_only_function принимает lambda с перемещённым promise.
    // В production нельзя блокировать Multi worker через future.get();
    // здесь ожидание находится строго в тестовом main/producer thread.
    std::future<http::Outcome> submit(http::Client& client, http::Request r,
                                      std::stop_token stop = {})
    {
        std::promise<http::Outcome> promise;
        auto future = promise.get_future();
        auto accepted = client.async_request(std::move(r),
            [p = std::move(promise)](http::Outcome out) mutable { p.set_value(std::move(out)); }, stop);
        if (!accepted) throw std::system_error(accepted.error());
        return future;
    }

    http::Outcome wait(std::future<http::Outcome> f)
    {
        check(f.wait_for(10s) == std::future_status::ready, "callback timeout");
        return f.get();
    }

    http::Response ok(http::Outcome result)
    {
        if (!result) throw std::system_error(result.error().code);
        return std::move(*result);
    }

    void error(http::Outcome result, std::error_code expected)
    {
        if (result) throw std::runtime_error("unexpected success");
        if (result.error().code != expected) throw std::system_error(result.error().code, expected.message());
    }

    http::Outcome perform(http::Client& client, http::Request r)
    {
        return wait(submit(client, std::move(r)));
    }

    bool field(const std::vector<http::Header>& fields, std::string_view name, std::string_view value)
    {
        return std::ranges::any_of(fields, [&](const auto& h) { return h.name == name && h.value == value; });
    }

    void rejected(http::Client& client, http::Request r, std::error_code expected)
    {
        auto result = client.async_request(std::move(r), [](auto) { std::terminate(); });
        check(!result && result.error() == expected, "wrong admission rejection");
    }

    // Барьер на стороне реального сервера: следующий шаг выполняется
    // после подтверждения получения конкретного HTTP-запроса, а не
    // после случайно подобранной задержки в тестовом потоке.
    void wait_seen(http::Client& observer, const std::string& base, std::string_view path)
    {
        const auto until = std::chrono::steady_clock::now() + 3s;
        do
        {
            auto status = ok(perform(observer, request(base, std::string("/seen/") + std::string(path))));
            if (status.body == "1") return;
            std::this_thread::sleep_for(5ms);
        }
        while (std::chrono::steady_clock::now() < until);
        throw std::runtime_error("server barrier timeout");
    }

    void plain(const std::string& base)
    {
        http::Options opts;
        opts.max_response_body = 1024;
        opts.max_response_header_bytes = 1024;
        opts.max_request_body = 1024;
        opts.max_request_header_bytes = 1024;
        opts.max_requests = 8;
        opts.max_active = 4;
        auto client = take(http::Client::create(opts));
        check(ok(perform(*client, request(base, "/"))).body == "ok", "GET");
        auto r = request(base, "/echo");
        r.method = http::Method::head;
        check(ok(perform(*client, std::move(r))).body.empty(), "HEAD");
        for (auto [method, name] : std::array{
            std::pair{http::Method::post, "POST"}, std::pair{http::Method::put, "PUT"},
            std::pair{http::Method::patch, "PATCH"}, std::pair{http::Method::delete_, "DELETE"},
            std::pair{http::Method::options, "OPTIONS"}})
        {
            auto upload = request(base, "/echo");
            upload.method = method;
            upload.body = std::string("a\0b", 3);
            check(ok(perform(*client, std::move(upload))).body == std::string(name) + "\n" + std::string("a\0b", 3), "binary upload");
        }
        auto empty = request(base, "/echo");
        empty.method = http::Method::post;
        empty.body = std::string{};
        check(ok(perform(*client, std::move(empty))).body == "POST\n", "empty POST");
        auto signed_header = request(base, "/headers");
        signed_header.headers = {{"X-Signed", "a=2,b=1"}, {"X-Empty", ""}};
        check(ok(perform(*client, std::move(signed_header))).body == "a=2,b=1|", "exact header values");
        auto target = ok(perform(*client, request(base, "/target?a=%2F&z=2&a=3")));
        check(target.body == "/target?a=%2F&z=2&a=3", "exact request target");
        auto limited = ok(perform(*client, request(base, "/status")));
        check(limited.status == 429 && field(limited.blocks.back().fields, "Retry-After", "7"), "429 is HTTP response");
        auto unavailable = ok(perform(*client, request(base, "/server-error")));
        check(unavailable.status == 503 && unavailable.body == "server error", "5xx body preserved");
        auto cookies = ok(perform(*client, request(base, "/cookies")));
        check(field(cookies.blocks.back().fields, "Set-Cookie", "a=1") &&
              field(cookies.blocks.back().fields, "Set-Cookie", "b=2"), "duplicate response fields");
        auto interim = ok(perform(*client, request(base, "/interim")));
        check(interim.blocks.size() == 2 && interim.blocks.front().status == 103, "informational headers");
        auto trailers = ok(perform(*client, request(base, "/trailers")));
        check(trailers.body == "abc" && field(trailers.blocks.back().trailers, "X-Checksum", "xyz"), "chunked trailers");
        error(perform(*client, request(base, "/large")), http::Errc::response_body_limit);
        error(perform(*client, request(base, "/large-header")), http::Errc::response_header_limit);
        auto gzip = request(base, "/gzip");
        gzip.decompress = true;
        error(perform(*client, std::move(gzip)), http::Errc::response_body_limit);
        check(!perform(*client, request(base, "/truncated")), "truncated response");
        check(!perform(*client, request(base, "/malformed")), "malformed response");

        auto redirect = request(base, "/redirect");
        check(ok(perform(*client, redirect)).status == 302, "no automatic redirect");
        redirect.redirects = http::RedirectMode::same_origin;
        auto followed = ok(perform(*client, redirect));
        check(followed.body == "/target?a=%2F&b=2" && followed.redirects_followed == 1, "checked redirect");
        auto no_hops = redirect;
        no_hops.max_redirects = 0;
        error(perform(*client, std::move(no_hops)), http::Errc::redirect_limit);
        auto loop = request(base, "/loop");
        loop.redirects = http::RedirectMode::same_origin;
        error(perform(*client, std::move(loop)), http::Errc::redirect_loop);
        auto foreign = request(base, "/foreign");
        foreign.redirects = http::RedirectMode::same_origin;
        error(perform(*client, std::move(foreign)), http::Errc::redirect_denied);
        auto invalid = request(base, "/bad-location");
        invalid.redirects = http::RedirectMode::same_origin;
        check(!perform(*client, std::move(invalid)), "userinfo in redirect");
        redirect.headers.push_back({"Authorization", "test-secret"});
        rejected(*client, std::move(redirect), http::Errc::redirect_denied);
        auto inject = request(base, "/");
        inject.headers.push_back({"X-Test", "one\r\nInjected: yes"});
        rejected(*client, std::move(inject), http::Errc::invalid_header);
        auto host = request(base, "/");
        host.headers.push_back({"Host", "wrong.invalid"});
        rejected(*client, std::move(host), http::Errc::invalid_header);
        auto dup = request(base, "/");
        dup.headers = {{"X-A", "1"}, {"x-a", "2"}};
        rejected(*client, std::move(dup), http::Errc::invalid_header);
        auto large = request(base, "/echo");
        large.method = http::Method::post;
        large.body = std::string(1025, 'x');
        rejected(*client, std::move(large), http::Errc::request_limit);
        check(!client->async_request({base + "/must-not-send", take(net::Deadline::after(5s))}, [](auto) { std::terminate(); }), "private endpoint denied");
        auto too_long_header = request(base, "/must-not-send");
        too_long_header.headers = {{"X-Test", std::string(1024, 'x')}};
        rejected(*client, std::move(too_long_header), http::Errc::request_limit);
        std::stop_source already_stopped;
        already_stopped.request_stop();
        auto before = client->async_request(request(base, "/must-not-send"), [](auto) { std::terminate(); }, already_stopped.get_token());
        check(!before && before.error() == std::errc::operation_canceled, "canceled before admission");

        auto one = ok(perform(*client, request(base, "/connection")));
        auto two = ok(perform(*client, request(base, "/connection")));
        check(one.body == two.body && two.transfer.new_connections == 0, "TCP reuse");
        // Если libcurl захочет повторить POST после EOF на reused TCP,
        // PREREQ блокирует второй допуск. Fixture проверяет число POST.
        auto post = request(base, "/drop-after-request");
        post.method = http::Method::post;
        post.body = "order";
        auto dropped = perform(*client, std::move(post));
        check(!dropped && dropped.error().delivery == http::Delivery::possibly_sent, "ambiguous delivery");
        check(ok(perform(*client, request(base, "/seen/drop-after-request"))).body == "1", "no automatic POST replay");
        error(perform(*client, request(base, "/slow", 40ms)), std::make_error_code(std::errc::timed_out));
        std::stop_source stop;
        auto future = submit(*client, request(base, "/slow"), stop.get_token());
        stop.request_stop();
        error(wait(std::move(future)), std::make_error_code(std::errc::operation_canceled));
        // Реальная active cancellation после получения запроса сервером.
        std::stop_source active_stop;
        auto active_job = submit(*client, request(base, "/gate/active"), active_stop.get_token());
        wait_seen(*client, base, "gate/active");
        active_stop.request_stop();
        auto canceled = wait(std::move(active_job));
        check(!canceled && canceled.error().code == std::errc::operation_canceled &&
              canceled.error().delivery == http::Delivery::possibly_sent, "active cancellation delivery");
        check(ok(perform(*client, request(base, "/release/active"))).status == 200, "active cancellation independent");

        // Callback может поставить следующий запрос и выбросить исключение.
        // Worker продолжает обработку и освобождает admission ровно один раз.
        std::promise<http::Outcome> nested_promise;
        auto nested = nested_promise.get_future();
        auto reentrant = client->async_request(request(base, "/"),
            [&client, &base, p = std::move(nested_promise)](http::Outcome out) mutable
            {
                if (!out) { p.set_value(std::move(out)); return; }
                const auto accepted = client->async_request(request(base, "/"),
                    [next = std::move(p)](http::Outcome result) mutable { next.set_value(std::move(result)); });
                if (!accepted) throw std::system_error(accepted.error());
                throw std::runtime_error("expected callback exception");
            });
        check(reentrant.has_value(), "reentrant admission");
        check(ok(wait(std::move(nested))).status == 200, "reentrant completion");
        check(client->statistics().callback_exceptions == 1, "callback exception accounted");

        // Параллельная постановка задач с разных producer threads.
        std::array<std::future<http::Response>, 4> producers;
        for (auto& f : producers)
            f = std::async(std::launch::async, [&] { return ok(perform(*client, request(base, "/"))); });
        for (auto& f : producers) check(f.get().status == 200, "parallel producers");
        auto shutdown_job = submit(*client, request(base, "/slow"));
        check(client->shutdown().has_value(), "shutdown");
        error(wait(std::move(shutdown_job)), std::make_error_code(std::errc::operation_canceled));
        rejected(*client, request(base, "/"), http::Errc::client_closed);
        auto stats = client->statistics();
        check(stats.pending == 0 && stats.active == 0 && stats.reserved_bytes == 0 &&
              stats.accepted == stats.completed && stats.completed == stats.succeeded + stats.failed + stats.canceled + stats.timed_out,
              "accounting after drain");

        // Один active slot: timeout ожидающего запроса не продлевается.
        opts.max_active = 1;
        opts.max_requests = 2;
        auto queue = take(http::Client::create(opts));
        auto first = submit(*queue, request(base, "/slow"));
        auto pending = submit(*queue, request(base, "/", 50ms));
        rejected(*queue, request(base, "/"), std::make_error_code(std::errc::no_buffer_space));
        auto expired = wait(std::move(pending));
        check(!expired && expired.error().code == std::errc::timed_out && expired.error().delivery == http::Delivery::not_sent,
              "pending deadline and delivery");
        check(ok(wait(std::move(first))).status == 200, "active request unaffected");
        auto queue_observer = take(http::Client::create());
        auto hold = submit(*queue, request(base, "/gate/pending"));
        wait_seen(*queue_observer, base, "gate/pending");
        std::stop_source queued_stop;
        auto waiting = submit(*queue, request(base, "/must-not-send"), queued_stop.get_token());
        queued_stop.request_stop();
        auto queued_canceled = wait(std::move(waiting));
        check(!queued_canceled && queued_canceled.error().code == std::errc::operation_canceled &&
              queued_canceled.error().delivery == http::Delivery::not_sent, "queued cancellation");
        check(ok(perform(*queue_observer, request(base, "/release/pending"))).status == 200, "queue release");
        check(ok(wait(std::move(hold))).status == 200, "queued cancellation independent");
        check(queue->shutdown().has_value() && queue_observer->shutdown().has_value(), "queue shutdown");

        // Лимит aggregate bytes независим от max_requests.
        opts.max_requests = 8;
        opts.max_active = 4;
        opts.max_response_lines = 32;
        opts.max_admitted_bytes = 50000;
        auto budget = take(http::Client::create(opts));
        auto observer = take(http::Client::create());
        auto charge = request(base, "/gate/budget");
        charge.max_redirects = 0;
        auto occupied = submit(*budget, std::move(charge));
        wait_seen(*observer, base, "gate/budget");
        auto overflow = request(base, "/must-not-send");
        overflow.max_redirects = 0;
        rejected(*budget, std::move(overflow), std::make_error_code(std::errc::no_buffer_space));
        check(ok(perform(*observer, request(base, "/release/budget"))).status == 200, "release budget gate");
        check(ok(wait(std::move(occupied))).status == 200, "aggregate admission released");
        check(budget->shutdown().has_value() && observer->shutdown().has_value(), "budget shutdown");
    }

    void tls(const std::string& good, const std::string& wrong,
             const std::string& cn, const std::string& ca)
    {
        http::Options opts;
        opts.tls = {false, ca};
        auto client = take(http::Client::create(opts));
        check(ok(perform(*client, request(good, "/"))).status == 200, "trusted IP SAN");
        auto dns = good;
        dns.replace(dns.find("127.0.0.1"), 9, "localhost");
        auto response = ok(perform(*client, request(dns, "/host")));
        check(response.body.starts_with("localhost:"), "DNS pinning preserves Host");
        check(ok(perform(*client, request(dns, "/sni"))).body == "localhost", "DNS SNI preserved");
        auto first = ok(perform(*client, request(dns, "/connection")));
        auto second = ok(perform(*client, request(dns, "/connection")));
        check(first.body == second.body && second.transfer.new_connections == 0, "TLS reuse");
        // Тот же origin и уже открытое соединение, но другая policy.
        // DNS localhost возвращает непубличные IP; без allowlist не
        // допускаем reuse ранее одобренного TCP/TLS соединения.
        auto denied = request(dns, "/must-not-send");
        denied.policy = take(net::EndpointPolicy::trusted_origin(take(net::parse_url(dns))));
        auto denied_result = perform(*client, std::move(denied));
        check(!denied_result && denied_result.error().code == net::Errc::address_denied &&
              denied_result.error().delivery == http::Delivery::not_sent, "stricter policy cannot reuse socket");
        for (const auto& origin : {wrong, cn})
        {
            auto name = origin;
            name.replace(name.find("127.0.0.1"), 9, "localhost");
            auto failure = perform(*client, request(name, "/must-not-send"));
            check(!failure && failure.error().delivery == http::Delivery::not_sent, "SAN mismatch or CN-only rejected");
        }
        auto wrong_ip = perform(*client, request(wrong, "/must-not-send"));
        check(!wrong_ip && wrong_ip.error().delivery == http::Delivery::not_sent, "wrong IP SAN rejected");
        auto untrusted = take(http::Client::create());
        auto failure = perform(*untrusted, request(good, "/must-not-send"));
        check(!failure && failure.error().delivery == http::Delivery::not_sent, "untrusted CA rejected");
        auto gate = submit(*client, request(dns, "/gate/tls-active"));
        wait_seen(*client, dns, "gate/tls-active");
        check(ok(perform(*client, request(dns, "/release/tls-active"))).status == 200,
              "concurrent TLS HTTP/1.1 connection");
        check(ok(wait(std::move(gate))).status == 200, "TLS gate completed");
        check(client->shutdown().has_value() && untrusted->shutdown().has_value(), "TLS shutdown");
    }

    void dns_test(const std::string& base)
    {
        namespace fixture = qxs::test::dns;
        const auto origin = take(net::parse_url(base));
        const auto a = boost::asio::ip::make_address("127.0.0.1");
        const auto b = boost::asio::ip::make_address("127.0.0.2");
        const std::array both{a, b};
        const std::array only_a{a};
        const auto broad = take(net::EndpointPolicy::trusted_origin(origin, both));
        const auto narrow = take(net::EndpointPolicy::trusted_origin(origin, only_a));
        auto make = [&](std::string_view path, const net::EndpointPolicy& policy,
                        std::chrono::milliseconds timeout = 5s)
        {
            return http::Request(base + std::string(path), take(net::Deadline::after(timeout)), policy);
        };
        auto client = take(http::Client::create());
        // Даже при исключении в тесте разблокируем DNS ДО destructor Client.
        struct Release
        {
            ~Release() { fixture::release(); }
        } release;

        fixture::set(fixture::Answer::first);
        check(ok(perform(*client, make("/who", broad))).body == "127.0.0.1", "first DNS address");
        fixture::set(fixture::Answer::second);
        check(ok(perform(*client, make("/who", broad))).body == "127.0.0.2", "DNS change cannot reuse old peer");
        error(perform(*client, make("/must-not-send", narrow)), net::Errc::address_denied);
        fixture::set(fixture::Answer::mixed);
        auto allowed = submit(*client, make("/who", broad));
        auto denied = submit(*client, make("/must-not-send", narrow));
        check(ok(wait(std::move(allowed))).status == 200, "concurrent broader policy");
        error(wait(std::move(denied)), net::Errc::address_denied);
        fixture::set(fixture::Answer::first);
        auto reused = ok(perform(*client, make("/who", narrow)));
        check(reused.body == "127.0.0.1" && reused.transfer.new_connections == 0, "compatible peer reuse");

        fixture::set(fixture::Answer::blocked);
        std::stop_source stop;
        auto pending = submit(*client, make("/must-not-send", broad), stop.get_token());
        check(fixture::wait_blocked(3s), "DNS entered system lookup");
        stop.request_stop();
        auto canceled = wait(std::move(pending));
        check(!canceled && canceled.error().code == std::errc::operation_canceled &&
              canceled.error().delivery == http::Delivery::not_sent, "cancel while system DNS is blocked");
        fixture::release();
        check(client->shutdown().has_value(), "DNS drain after physical release");

        // Отдельный экземпляр исключает зависимость от завершения
        // предыдущего физического lookup. Release уничтожается первым.
        auto deadline_client = take(http::Client::create());
        Release deadline_release;
        fixture::set(fixture::Answer::blocked);
        auto timed = submit(*deadline_client, make("/must-not-send", broad, 500ms));
        check(fixture::wait_blocked(3s), "DNS deadline fixture entered");
        auto expired = wait(std::move(timed));
        check(!expired && expired.error().code == std::errc::timed_out &&
              expired.error().delivery == http::Delivery::not_sent, "absolute deadline while DNS blocked");
        fixture::release();
        check(deadline_client->shutdown().has_value(), "deadline DNS drain");
    }

    void h2(const std::string& base, const std::string& ca)
    {
        http::Options opts;
        opts.tls = {false, ca};
        opts.max_total_connections = 1;
        opts.max_host_connections = 1;
        auto client = take(http::Client::create(opts));
        auto a = submit(*client, request(base, "/a"));
        auto b = submit(*client, request(base, "/b"));
        auto first = ok(wait(std::move(a)));
        auto second = ok(wait(std::move(b)));
        check(first.transfer.http_version == CURL_HTTP_VERSION_2_0 &&
              second.transfer.http_version == CURL_HTTP_VERSION_2_0 &&
              first.body == second.body, "HTTP/2 streams on same TLS connection");
        check(client->shutdown().has_value(), "H2 shutdown");
    }
}

int main(int argc, char** argv)
{
    try
    {
        check(argc >= 3, "fixture arguments");
        const std::string_view mode = argv[1];
        if (mode == "plain" && argc == 3) plain(std::string("http://127.0.0.1:") + argv[2]);
        else if (mode == "dns" && argc == 3)
            dns_test(std::string("http://") + std::string(qxs::test::dns::hostname) + ":" + argv[2]);
        else if (mode == "tls" && argc == 6)
            tls(std::string("https://127.0.0.1:") + argv[2], std::string("https://127.0.0.1:") + argv[3],
                std::string("https://127.0.0.1:") + argv[4], argv[5]);
        else if (mode == "h2" && argc == 4)
        {
            // В версиях libcurl >= 8.10 curl_version_info доступен
            // до init в однопоточном main. Этот вызов только для теста.
            const auto* version = curl_version_info(CURLVERSION_NOW);
            if (!version || !(version->features & CURL_VERSION_HTTP2))
            {
                std::cout << "HTTP/2 test skipped: runtime has no HTTP/2 support\n";
                return 77;
            }
            h2(std::string("https://127.0.0.1:") + argv[2], argv[3]);
        }
        else throw std::runtime_error("invalid fixture mode");
        std::cout << "HTTP " << mode << ": OK\n";
        return 0;
    }
    catch (const std::exception& e)
    {
        std::cerr << "HTTP test failed: " << e.what() << '\n';
        return 1;
    }
}
