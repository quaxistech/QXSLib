#pragma once

#include <qxs/net/control.hpp>
#include <qxs/net/endpoint.hpp>
#include <qxs/net/tls.hpp>
#include <qxs/net/unix.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace qxs::http
{
    // Категория qxs.http описывает нарушения нашего контракта.
    // Коды libcurl сохраняются отдельно, в qxs.curl.easy/multi.
    // HTTP 404/500 не являются ошибками этой категории.
    enum class Errc
    {
        invalid_request = 1,
        invalid_header,
        request_limit,
        response_body_limit,
        response_header_limit,
        malformed_response,
        redirect_denied,
        redirect_loop,
        redirect_limit,
        peer_denied,
        replay_denied,
        unsupported_runtime,
        client_closed
    };

    [[nodiscard]] std::error_code make_error_code(Errc error) noexcept;

    enum class Method { get, head, post, put, patch, delete_, options };

    struct Header
    {
        std::string name;
        std::string value;
    };

    // Redirect выключен по умолчанию. При включении разрешаем только
    // GET/HEAD без пользовательских заголовков и тела. Это намеренно
    // исключает автоматический перенос подписей, API keys и Cookie.
    enum class RedirectMode { disabled, same_origin, policy_checked };

    struct Request
    {
        Request(std::string address, net::Deadline end,
                net::EndpointPolicy rules = net::EndpointPolicy::public_only())
            : url(std::move(address)), deadline(end), policy(std::move(rules))
        {
        }

        std::string url;
        net::Deadline deadline;
        net::EndpointPolicy policy;
        Method method = Method::get;
        std::vector<Header> headers;

        // nullopt — отсутствие тела; пустая строка — явное пустое тело.
        // POST/PUT/PATCH даже без body передают тело длиной 0.
        // std::string хранит байты, включая встроенные NUL.
        std::optional<std::string> body;
        RedirectMode redirects = RedirectMode::disabled;
        std::size_t max_redirects = 5;
        bool decompress = false;
    };

    struct HeaderBlock
    {
        int status = 0;
        // Сохраняем порядок и повторяющиеся поля, в том числе Set-Cookie.
        std::vector<Header> fields;
        std::vector<Header> trailers;
    };

    // Значения libcurl относятся к последнему easy transfer, а не ко
    // всему запросу. nullopt означает, что измерение не предоставлено.
    struct TransferMetrics
    {
        std::optional<std::chrono::microseconds> connect;
        std::optional<std::chrono::microseconds> tls;
        std::optional<std::chrono::microseconds> first_byte;
        std::optional<std::chrono::microseconds> total;
        std::optional<std::int64_t> uploaded_bytes;
        std::optional<std::int64_t> downloaded_bytes;
        std::optional<long> new_connections;
        std::optional<long> http_version; // исходный CURL_HTTP_VERSION_*
    };

    struct Response
    {
        int status = 0;
        // Промежуточные 1xx и финальный блок последнего redirect hop.
        std::vector<HeaderBlock> blocks;
        std::string body;
        std::size_t redirects_followed = 0;
        std::chrono::microseconds elapsed{};
        std::chrono::microseconds resolver_elapsed{};
        TransferMetrics transfer;
    };

    // Граница до/после допуска PREREQ. possibly_sent не доказывает,
    // что сервер получил хотя бы байт, и не доказывает обратного.
    enum class Delivery { not_sent, possibly_sent };

    struct Failure
    {
        std::error_code code;
        Delivery delivery = Delivery::not_sent;
        std::optional<int> curl_code;
        std::optional<int> multi_code;
        std::optional<int> os_errno;
        std::size_t redirects_followed = 0;
    };

    using Outcome = std::expected<Response, Failure>;

    struct Options
    {
        // max_requests — общий admission: очередь + DNS + transfers.
        // max_active — число операций, допущенных к DNS/transport.
        std::size_t max_requests = 128;
        std::size_t max_active = 32;
        std::size_t max_dns = 64;
        std::size_t max_request_body = 2U * 1024U * 1024U;
        std::size_t max_response_body = 4U * 1024U * 1024U;
        std::size_t max_request_header_bytes = 32U * 1024U;
        std::size_t max_response_header_bytes = 64U * 1024U;
        std::size_t max_request_headers = 128;
        std::size_t max_response_lines = 256;

        // Резервируем бюджет буферов до admission. Это логический
        // лимит наших данных, НЕ строгий предел RSS процесса.
        std::size_t max_admitted_bytes = 128U * 1024U * 1024U;
        long max_total_connections = 32;
        long max_host_connections = 8;
        long max_cached_connections = 32;
        long max_concurrent_streams = 32;
        long max_idle_seconds = 60;
        long max_lifetime_seconds = 300;
        std::chrono::milliseconds connect_timeout{5000};
        bool http2 = true;

        // Одна неизменяемая trust policy на экземпляр клиента.
        // Для других CA создаём другой Client и другой Multi cache.
        net::TlsClientOptions tls;
        // Local-only client: никакого TCP, DNS, proxy, redirect и TLS.
        // Идентичность сервера проверяется до каждого HTTP запроса.
        std::optional<net::UnixEndpoint> local{};
    };

    struct Statistics
    {
        std::uint64_t accepted = 0;
        std::uint64_t rejected = 0;
        std::uint64_t completed = 0;
        std::uint64_t succeeded = 0;
        std::uint64_t canceled = 0;
        std::uint64_t timed_out = 0;
        std::uint64_t failed = 0;
        std::uint64_t limit_rejected = 0;
        std::uint64_t limit_failed = 0;
        std::uint64_t transport_failed = 0;
        std::uint64_t callback_exceptions = 0;
        std::size_t pending = 0;
        std::size_t active = 0;
        std::size_t reserved_bytes = 0;
    };

    // PImpl скрывает CURL/CURLM, внутреннее TLS-состояние и потоки.
    // unique_ptr<Client> задаёт явного владельца долгоживущего контекста.
    class Client final
    {
    public:
        using Handler = std::move_only_function<void(Outcome)>;

        [[nodiscard]] static Result<std::unique_ptr<Client>> create(Options options = {});
        ~Client();
        Client(const Client&) = delete;
        Client& operator=(const Client&) = delete;
        Client(Client&&) = delete;
        Client& operator=(Client&&) = delete;

        // Успех — принятие во владение; callback ровно один раз.
        // Ошибка admission — callback не вызывается.
        // Handler вызывается на единственном Multi worker, не inline.
        // Он может вызвать async_request/request_stop/statistics, но не
        // должен блокироваться в ожидании другого callback этого клиента.
        [[nodiscard]] Result<void> async_request(Request request, Handler handler,
                                                std::stop_token stop = {});
        [[nodiscard]] Statistics statistics() const;

        // Неблокирующее закрытие admission и запрос отмены всех работ.
        // Допустимо из Handler. Деструктор и shutdown — только извне
        // worker. Физическое завершение системного DNS может задержать join.
        void request_stop() noexcept;
        [[nodiscard]] Result<void> shutdown();

    private:
        struct Impl;
        explicit Client(std::unique_ptr<Impl> impl) noexcept;
        std::unique_ptr<Impl> impl_;
    };
}

namespace std
{
    template <> struct is_error_code_enum<qxs::http::Errc> : true_type {};
}
