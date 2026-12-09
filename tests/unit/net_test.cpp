#include <qxs/net/control.hpp>
#include <qxs/net/endpoint.hpp>
#include <qxs/net/error.hpp>
#include <qxs/net/resolver.hpp>

#include <boost/asio/io_context.hpp>

#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <random>
#include <thread>
#include <vector>

namespace
{
    using namespace qxs::net;

    using namespace std::chrono_literals;

    namespace asio = boost::asio;

    // ========================================================
    // Проверки не зависят от NDEBUG.
    //
    // В отличие от assert они работают и в Release.
    // ========================================================

    void check(
        bool condition,
        std::string_view description
    )
    {
        if (!condition)
        {
            std::cerr
                << "FAILED: "
                << description
                << '\n'
                << std::flush;

            std::_Exit(EXIT_FAILURE);
        }
    }

    Url url(std::string_view text)
    {
        auto parsed = parse_url(text);

        check(parsed.has_value(), text);

        return std::move(*parsed);
    }

    auto ip(std::string_view text)
    {
        return asio::ip::make_address(
            std::string(text)
        );
    }

    // ========================================================
    // URL: корректные адреса, неоднозначные представления,
    // сохранение исходного path/query, ресурсные ограничения.
    // ========================================================

    void test_url()
    {
        const auto first = url(
            "HTTPS://API.Example.COM:443/a%2Fb?x=%26&x=2"
        );

        check(
            first.text() ==
                "https://api.example.com/a%2Fb?x=%26&x=2",
            "canonical URL"
        );

        check(
            first.target() == "/a%2Fb?x=%26&x=2",
            "exact encoded target"
        );

        check(
            first.secure() &&
            first.port() == 443 &&
            !first.literal(),
            "DNS URL"
        );

        check(
            first.same_origin(
                url("https://api.example.com/other")
            ),
            "same origin different path"
        );

        check(
            !first.same_origin(
                url("wss://api.example.com/other")
            ),
            "scheme is part of origin"
        );

        check(
            !first.same_origin(
                url("https://api.example.com:8443/other")
            ),
            "port is part of origin"
        );

        check(
            url("wss://example.com?").target() == "/?",
            "empty query preserved"
        );

        check(
            url("http://example.com").text() ==
                "http://example.com/",
            "empty path"
        );

        check(
            url("https://8.8.8.8").literal().has_value(),
            "IPv4 literal"
        );

        const auto ipv6 = url(
            "wss://[2606:4700:0000::1111]:8443/ws"
        );

        check(
            ipv6.host() == "2606:4700::1111" &&
            ipv6.authority() ==
                "[2606:4700::1111]:8443",
            "IPv6 authority"
        );

        // ====================================================
        // Негативные проверки.
        //
        // Особенно важно проверять формы адресов,
        // которые могут интерпретироваться различными
        // URL-парсерами и транспортами неодинаково.
        // ====================================================

        const std::array invalid
        {
            "",
            "/relative",
            "https:example.com",
            "https:///",
            "https://user@host.com",
            "https://@host.com",
            "https://host.com#",
            "https://host.com/#frag",
            "https://host.com:0",
            "https://host.com:65536",
            "https://host.com:",
            "https://host.com:0443",
            "https://host.com:+443",
            "https://host.com./",
            "https://host..com",
            "https://-host.com",
            "https://host-.com",
            "https://a_b.com",
            "https://%65xample.com",
            "https://127.1",
            "https://2130706433",
            "https://0177.0.0.1",
            "https://0x7f000001",
            "https://[fe80::1%25eth0]",
            "https://[v1.a]",
            "https://host.com/a%zz",
            "https://host.com\\evil",
            "https://host.com/a b",
            "https://host.com/a\r\n",
            "https://\xD0\xB0.com"
        };

        for (const auto* text : invalid)
        {
            check(!parse_url(text), text);
        }

        const auto unsupported =
            parse_url("ftp://example.com/");

        check(
            !unsupported &&
            unsupported.error() ==
                make_error_code(Errc::unsupported_scheme),
            "unsupported protocol"
        );

        check(
            !parse_url(
                std::string(
                    "https://example.com/\0x",
                    22
                )
            ),
            "embedded NUL"
        );

        check(
            !parse_url(std::string(8193, 'a')),
            "URL byte limit"
        );

        check(
            !parse_url(
                "https://" +
                std::string(64, 'a') +
                ".com"
            ),
            "DNS label limit"
        );
    }

    // ========================================================
    // Endpoint policy и IP classification.
    // ========================================================

    void test_policy()
    {
        // Проверяем границы CIDR, а не только середины.
        for (
            const auto* value :
            {
                "8.8.8.8",
                "1.1.1.1",
                "100.63.255.255",
                "100.128.0.0",
                "172.15.255.255",
                "172.32.0.0",
                "2606:4700::1111"
            }
        )
        {
            check(
                is_public_address(ip(value)),
                value
            );
        }

        for (
            const auto* value :
            {
                "0.0.0.0",
                "0.1.2.3",
                "10.0.0.1",
                "100.64.0.0",
                "100.127.255.255",
                "127.0.0.1",
                "169.254.169.254",
                "172.16.0.0",
                "172.31.255.255",
                "192.0.0.9",
                "192.0.2.1",
                "192.168.0.1",
                "198.19.255.255",
                "198.51.100.1",
                "203.0.113.1",
                "224.0.0.1",
                "240.0.0.1",
                "255.255.255.255",
                "::",
                "::1",
                "::ffff:8.8.8.8",
                "64:ff9b::a00:1",
                "fc00::1",
                "fe80::1",
                "ff02::1",
                "2001::1",
                "2001:db8::1",
                "2002:7f00:1::",
                "3fff::1"
            }
        )
        {
            check(
                !is_public_address(ip(value)),
                value
            );
        }

        const auto policy =
            EndpointPolicy::public_only();

        const auto destination =
            url("https://api.example.com/");

        check(
            policy.check_url(destination).has_value(),
            "public origin allowed"
        );

        for (
            const auto* text :
            {
                "https://localhost/",
                "https://a.local/",
                "https://a.internal/",
                "https://a.onion/",
                "https://localhost.example/",
                "https://api.example.com:8443/",
                "https://127.0.0.1/",
                "http://api.example.com/"
            }
        )
        {
            check(
                !policy.check_url(url(text)),
                text
            );
        }

        check(
            EndpointPolicy::public_only(true)
                .check_url(
                    url("http://api.example.com/")
                ).has_value(),
            "plain opt in"
        );

        const auto private_url =
            url("https://127.0.0.1:8443/");

        check(
            !EndpointPolicy::trusted_origin(private_url),
            "private disabled by default"
        );

        const std::array local_ips
        {
            ip("127.0.0.1")
        };

        const auto trusted =
            EndpointPolicy::trusted_origin(
                private_url,
                local_ips
            );

        check(
            trusted &&
            trusted->check_url(private_url).has_value(),
            "explicit private origin"
        );

        check(
            !trusted->check_url(
                url("https://127.0.0.1:8444/")
            ),
            "other port denied"
        );

        check(
            !trusted->check_address(ip("127.0.0.2")),
            "other private address denied"
        );

        // ====================================================
        // Проверка результата DNS.
        //
        // Здесь передаём контролируемые fixtures напрямую
        // в approve_endpoints, чтобы детерминированно
        // воспроизводить смешанные ответы и ошибки.
        // ====================================================

        const TcpEndpoint a(ip("8.8.8.8"), 443);

        const TcpEndpoint b(ip("1.1.1.1"), 443);

        const std::array good{a, a, b};

        auto approved =
            approve_endpoints(
                destination,
                policy,
                good
            );

        check(
            approved &&
            approved->addresses().size() == 2,
            "deduplicate DNS answers"
        );

        check(
            approved->addresses()[0] == a &&
            approved->addresses()[1] == b,
            "preserve resolver order"
        );

        check(
            approved->allows_peer(a) &&
            !approved->allows_peer(
                TcpEndpoint(a.address(), 80)
            ),
            "peer port checked"
        );

        const std::array mixed
        {
            a,
            TcpEndpoint(ip("127.0.0.1"), 443)
        };

        check(
            !approve_endpoints(
                destination,
                policy,
                mixed
            ),
            "mixed DNS response rejected"
        );

        const std::array wrong_port
        {
            TcpEndpoint(a.address(), 80)
        };

        check(
            !approve_endpoints(
                destination,
                policy,
                wrong_port
            ),
            "unexpected DNS port"
        );

        check(
            !approve_endpoints(
                destination,
                policy,
                {}
            ),
            "empty DNS response"
        );

        const std::vector<TcpEndpoint> oversized(
            65,
            a
        );

        check(
            !approve_endpoints(
                destination,
                policy,
                oversized
            ),
            "raw DNS result limit"
        );

        const std::array wrong_literal{b};

        check(
            !approve_endpoints(
                url("https://8.8.8.8/"),
                policy,
                wrong_literal
            ),
            "literal mismatch"
        );
    }

    // ========================================================
    // Deadline, cancellation, backoff, jitter и rate limit.
    // ========================================================

    void test_control()
    {
        check(
            !Deadline::after(-1ms) &&
            !Deadline::after(25h),
            "deadline limits"
        );

        const auto expired =
            Deadline::after(0ms);

        check(
            expired &&
            expired->expired() &&
            expired->remaining() == 0ms,
            "expired deadline"
        );

        const auto deadline =
            Deadline::after(10s);

        check(
            deadline &&
            !deadline->expired() &&
            deadline->remaining() <= 10s,
            "active deadline"
        );

        std::stop_source source;

        source.request_stop();

        auto canceled = check_operation(
            *expired,
            source.get_token()
        );

        check(
            !canceled &&
            canceled.error() ==
                std::errc::operation_canceled,
            "cancellation wins over timeout"
        );

        auto timed_out =
            check_operation(*expired);

        check(
            !timed_out &&
            timed_out.error() == std::errc::timed_out,
            "timeout status"
        );

        // ====================================================
        // Backoff: насыщение и экстремальный индекс попытки.
        // ====================================================

        auto backoff = Backoff::create(
            {100ms, 750ms, Jitter::none}
        );

        check(
            backoff &&
            backoff->ceiling(0) == 100ms &&
            backoff->ceiling(1) == 200ms &&
            backoff->ceiling(2) == 400ms &&
            backoff->ceiling(3) == 750ms &&

            backoff->ceiling(
                std::numeric_limits<std::uint32_t>::max()
            ) == 750ms,

            "saturating exponential"
        );

        check(
            !Backoff::create(
                {0ms, 1s, Jitter::full}
            ),
            "invalid backoff"
        );

        // Фиксированный seed нужен только для тестов.
        //
        // В production нельзя инициализировать все клиенты
        // одинаковым постоянным seed.
        std::mt19937_64 rng(42);

        check(
            backoff->delay(10, rng) == 750ms,
            "no jitter"
        );

        auto full = Backoff::create(
            {100ms, 1s, Jitter::full}
        );

        auto equal = Backoff::create(
            {100ms, 1s, Jitter::equal}
        );

        check(
            full && equal,
            "jitter construction"
        );

        for (int i = 0; i < 1000; ++i)
        {
            const auto f = full->delay(2, rng);

            const auto e = equal->delay(2, rng);

            check(
                f >= 0ms &&
                f <= 400ms &&
                e >= 200ms &&
                e <= 400ms,
                "jitter bounds"
            );
        }

        // ====================================================
        // Rate limiter: детерминированное время.
        //
        // Не используем реальные задержки между запросами.
        // Передаём точные тестовые time_point.
        // ====================================================

        using Clock = RateLimiter::Clock;

        const Clock::time_point start{};

        auto bucket = RateLimiter::create(
            {
                .tokens = 2,
                .period = 1s,
                .burst = 3,
                .start_full = true
            },
            start
        );

        check(
            bucket.has_value(),
            "bucket creation"
        );

        auto& limiter = **bucket;

        check(
            limiter.try_acquire_at(3, start)->allowed,
            "initial burst"
        );

        auto denied =
            limiter.try_acquire_at(
                1,
                start + 499999us
            );

        check(
            denied &&
            !denied->allowed &&
            denied->retry_after == 1us,
            "fractional refill"
        );

        check(
            limiter.try_acquire_at(
                1,
                start + 500ms
            )->allowed,
            "exact refill boundary"
        );

        check(
            !limiter.try_acquire_at(
                1,
                start
            )->allowed,
            "backward clock does not refill"
        );

        check(
            limiter.try_acquire_at(
                3,
                start + 24h
            )->allowed,
            "refill saturates at capacity"
        );

        check(
            !limiter.try_acquire_at(
                1,
                start + 24h
            )->allowed,
            "no excess tokens"
        );

        check(
            !limiter.try_acquire_at(0, start) &&
            !limiter.try_acquire_at(4, start),
            "invalid weighted cost"
        );

        // Проверяем частоту меньше одного запроса в секунду.
        auto slow = RateLimiter::create(
            {
                .tokens = 1,
                .period = 60s,
                .burst = 1,
                .start_full = false
            },
            start
        );

        check(
            slow &&

            !(**slow).try_acquire_at(
                1,
                start + 59s
            )->allowed &&

            (**slow).try_acquire_at(
                1,
                start + 60s
            )->allowed,

            "one token per minute"
        );

        check(
            !RateLimiter::create({.tokens = 0}),
            "zero rate"
        );

        check(
            !RateLimiter::create(
                {
                    .tokens = 1,
                    .period = 24h,
                    .burst = 2
                }
            ),
            "refill horizon limit"
        );

        // ====================================================
        // Конкурентный token bucket.
        //
        // Четыре потока пытаются получить 200 токенов.
        //
        // В bucket только 100 токенов,
        // время во время теста не изменяется.
        //
        // Должно быть ровно 100 успешных операций.
        // ====================================================

        auto concurrent = RateLimiter::create(
            {
                .tokens = 100,
                .period = 1s,
                .burst = 100
            },
            start
        );

        check(
            concurrent.has_value(),
            "concurrent limiter"
        );

        std::atomic<unsigned> admitted{0};

        std::vector<std::jthread> producers;

        for (int i = 0; i < 4; ++i)
        {
            producers.emplace_back(
                [&]
                {
                    for (int j = 0; j < 50; ++j)
                    {
                        const auto decision =
                            (**concurrent).try_acquire_at(
                                1,
                                start
                            );

                        check(
                            decision.has_value(),
                            "parallel decision"
                        );

                        if (decision->allowed)
                        {
                            admitted.fetch_add(
                                1,
                                std::memory_order_relaxed
                            );
                        }
                    }
                }
            );
        }

        // Уничтожение jthread выполняет join.
        producers.clear();

        check(
            admitted.load() == 100,
            "concurrent exact capacity"
        );
    }

    // ========================================================
    // Настоящий асинхронный DNS resolver.
    // ========================================================

    void test_dns()
    {
        asio::io_context io;

        // Ёмкость admission=1 позволяет проверить
        // перегрузку без случайных задержек.
        auto made = DnsResolver::create(
            io.get_executor(),
            1
        );

        check(
            made.has_value(),
            "DNS resolver creation"
        );

        auto resolver = *made;

        auto copy = resolver;

        const auto policy =
            EndpointPolicy::public_only();

        const auto literal =
            url("https://8.8.8.8/");

        const auto deadline =
            *Deadline::after(10s);

        unsigned completed = 0;

        check(
            resolver.async_resolve(
                literal,
                policy,
                deadline,
                {},

                [&](auto result)
                {
                    check(
                        result &&
                        result->addresses().size() == 1 &&

                        result->addresses()[0] ==
                            TcpEndpoint(
                                ip("8.8.8.8"),
                                443
                            ),

                        "literal fast path"
                    );

                    ++completed;
                }
            ).has_value(),

            "admit first DNS job"
        );

        check(
            completed == 0 &&
            resolver.inflight() == 1,
            "not inline and slot reserved before post"
        );

        const auto busy = copy.async_resolve(
            literal,
            policy,
            deadline,
            {},

            [&](auto)
            {
                check(false, "rejected callback");
            }
        );

        check(
            !busy &&
            busy.error() == std::errc::no_buffer_space,
            "copies share admission cap"
        );

        io.run();

        check(
            completed == 1 &&
            resolver.inflight() == 0,
            "literal completion and release"
        );

        // ====================================================
        // Уже истёкший дедлайн.
        // ====================================================

        io.restart();

        const auto expired =
            *Deadline::after(0ms);

        check(
            resolver.async_resolve(
                literal,
                policy,
                expired,
                {},

                [&](auto result)
                {
                    check(
                        !result &&
                        result.error() == std::errc::timed_out,
                        "expired resolve"
                    );

                    ++completed;
                }
            ).has_value(),

            "admit expired resolve"
        );

        io.run();

        check(
            completed == 2 &&
            resolver.inflight() == 0,
            "expired callback once"
        );

        // ====================================================
        // Настоящий системный resolver без обращения
        // к внешним DNS.
        //
        // localhost разрешается через штатную
        // конфигурацию NSS/hosts.
        // ====================================================

        io.restart();

        const auto local =
            url("https://localhost:8443/");

        const std::array local_ips
        {
            ip("127.0.0.1"),
            ip("::1")
        };

        const auto trusted =
            EndpointPolicy::trusted_origin(
                local,
                local_ips
            );

        check(
            trusted.has_value(),
            "localhost allowlist"
        );

        check(
            resolver.async_resolve(
                local,
                *trusted,
                *Deadline::after(10s),
                {},

                [&](auto result)
                {
                    check(
                        result &&
                        !result->addresses().empty(),
                        "localhost DNS"
                    );

                    for (
                        const auto& peer :
                        result->addresses()
                    )
                    {
                        check(
                            peer.address().is_loopback() &&
                            peer.port() == 8443,
                            "localhost endpoints"
                        );
                    }

                    ++completed;
                }
            ).has_value(),

            "admit real DNS"
        );

        io.run();

        check(
            completed == 3 &&
            resolver.inflight() == 0,
            "real DNS drains"
        );

        // ====================================================
        // Отмена после запуска DNS.
        //
        // Выполняем только start handler.
        //
        // Затем устанавливаем stop_token с другого потока.
        // Даже если OS уже вернула результат DNS,
        // completion ещё не обработан.
        // ====================================================

        io.restart();

        std::stop_source source;

        check(
            resolver.async_resolve(
                local,
                *trusted,
                *Deadline::after(10s),
                source.get_token(),

                [&](auto result)
                {
                    check(
                        !result &&
                        result.error() ==
                            std::errc::operation_canceled,
                        "active resolve canceled"
                    );

                    ++completed;
                }
            ).has_value(),

            "admit cancellable DNS"
        );

        check(
            io.poll_one() == 1,
            "DNS start dispatched"
        );

        std::jthread stopper(
            [&]
            {
                source.request_stop();
            }
        );

        stopper.join();

        io.run();

        check(
            completed == 4 &&
            resolver.inflight() == 0,
            "cancel exactly once and drain"
        );

        // ====================================================
        // Отмена до фактического запуска операции.
        // ====================================================

        io.restart();

        source = std::stop_source{};

        source.request_stop();

        check(
            resolver.async_resolve(
                local,
                *trusted,
                *Deadline::after(10s),
                source.get_token(),

                [&](auto result)
                {
                    check(
                        !result &&
                        result.error() ==
                            std::errc::operation_canceled,
                        "pre-canceled DNS"
                    );

                    ++completed;
                }
            ).has_value(),

            "admit pre-canceled DNS"
        );

        io.run();

        check(
            completed == 5 &&
            resolver.inflight() == 0,
            "pre-canceled callback once"
        );

        // ====================================================
        // EndpointPolicy должна отклонить localhost
        // до выполнения системного DNS.
        // ====================================================

        io.restart();

        check(
            resolver.async_resolve(
                local,
                policy,
                *Deadline::after(10s),
                {},

                [&](auto result)
                {
                    check(
                        !result &&
                        result.error() ==
                            make_error_code(
                                Errc::origin_denied
                            ),
                        "policy before DNS"
                    );

                    ++completed;
                }
            ).has_value(),

            "admit policy evaluation"
        );

        io.run();

        check(
            completed == 6 &&
            resolver.inflight() == 0,
            "policy callback once"
        );

        // ====================================================
        // Абсолютный дедлайн после admission.
        //
        // Намеренно не обрабатываем DNS completion
        // до достижения установленной отметки времени.
        //
        // Это целевое ожидание дедлайна,
        // а не случайная задержка для создания race.
        // ====================================================

        io.restart();

        const auto short_deadline =
            *Deadline::after(30ms);

        check(
            resolver.async_resolve(
                local,
                *trusted,
                short_deadline,
                {},

                [&](auto result)
                {
                    check(
                        !result &&
                        result.error() ==
                            std::errc::timed_out,
                        "DNS deadline after admission"
                    );

                    ++completed;
                }
            ).has_value(),

            "admit short deadline"
        );

        check(
            io.poll_one() == 1,
            "dispatch deadline job"
        );

        std::this_thread::sleep_until(
            short_deadline.time_point()
        );

        io.run();

        check(
            completed == 7 &&
            resolver.inflight() == 0,
            "deadline callback once"
        );
    }

    // ========================================================
    // Несколько DNS-операций и несколько workers.
    //
    // Отмена одной операции не должна отменять другую.
    // Дополнительно проверяем move-only completion handler.
    // ========================================================

    void test_parallel_dns()
    {
        asio::io_context io;

        auto resolver = DnsResolver::create(
            io.get_executor(),
            4
        );

        check(
            resolver.has_value(),
            "parallel resolver"
        );

        const auto local =
            url("https://localhost/");

        const std::array local_ips
        {
            ip("127.0.0.1"),
            ip("::1")
        };

        const auto trusted =
            EndpointPolicy::trusted_origin(
                local,
                local_ips
            );

        check(
            trusted.has_value(),
            "parallel localhost policy"
        );

        std::atomic<unsigned> completed{0};

        std::stop_source canceled;

        check(
            resolver->async_resolve(
                local,
                *trusted,
                *Deadline::after(10s),
                canceled.get_token(),

                [&](auto result)
                {
                    check(
                        !result &&
                        result.error() ==
                            std::errc::operation_canceled,
                        "one canceled DNS job"
                    );

                    completed.fetch_add(
                        1,
                        std::memory_order_relaxed
                    );
                }
            ).has_value(),

            "first parallel admission"
        );

        check(
            resolver->async_resolve(
                local,
                *trusted,
                *Deadline::after(10s),
                {},

                // Эта lambda владеет unique_ptr.
                //
                // Следовательно, она не копируется.
                //
                // std::move_only_function C++23
                // позволяет передать её в DNS Job.
                [&, owned = std::make_unique<int>(42)](
                    auto result
                )
                {
                    check(
                        result &&
                        !result->addresses().empty() &&
                        *owned == 42,
                        "independent DNS job and move-only handler"
                    );

                    completed.fetch_add(
                        1,
                        std::memory_order_relaxed
                    );
                }
            ).has_value(),

            "second parallel admission"
        );

        canceled.request_stop();

        std::jthread worker1(
            [&]
            {
                io.run();
            }
        );

        std::jthread worker2(
            [&]
            {
                io.run();
            }
        );

        worker1.join();

        worker2.join();

        check(
            completed.load() == 2 &&
            resolver->inflight() == 0,
            "parallel resolver drain"
        );
    }
}

int main()
{
    test_url();

    test_policy();

    test_control();

    test_dns();

    test_parallel_dns();

    std::cout
        << "QXSLib network tests passed\n";

    return EXIT_SUCCESS;
}
