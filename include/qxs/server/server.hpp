#pragma once

#include <qxs/result.hpp>
#include <boost/asio/any_io_executor.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

namespace qxs::server
{
    namespace detail { class Session; class State; }

    // Ошибки admission и протокольного профиля. Нативные ошибки
    // Asio/OpenSSL сохраняют собственную std::error_category.
    enum class Errc
    {
        stale_handle = 1, queue_full, invalid_message, invalid_response,
        unsafe_socket_path, peer_denied, resource_limit, handler_failed,
        invalid_upgrade, tls_configuration
    };
    [[nodiscard]] std::error_code make_error_code(Errc) noexcept;

    enum class Stage { accept, tls, http_read, application, http_write,
                       upgrade, ws_read, ws_write, close, shutdown };
    struct Failure
    {
        Stage stage = Stage::shutdown;
        std::error_code code;
        // 0 — peer close code не получен или событие не относится к WS.
        std::uint16_t websocket_close_code = 0;
    };

    struct Header { std::string name; std::string value; };
    struct Peer
    {
        // Номер соединения уникален внутри экземпляра Server.
        std::uint64_t id = 0;
        bool local = false;
        bool tls = false;
        std::string address;
        std::uint16_t port = 0;
        // Данные Linux SO_PEERCRED, а не поля запроса HTTP.
        std::optional<std::uint32_t> uid, gid, pid;
        // Только для успешно проверенного клиентского сертификата mTLS.
        std::string certificate_sha256;
    };
    struct Request
    {
        Peer peer;
        std::string method;
        // Исходный encoded origin-form target; не декодируется библиотекой.
        std::string target;
        std::vector<Header> headers;
        std::string body;
        // Невладеющий view действителен только пока живёт Request и его
        // headers не изменяются. Имена сравниваются без ASCII-регистра.
        [[nodiscard]] std::optional<std::string_view> find_header(std::string_view name) const noexcept;
    };
    struct Response
    {
        unsigned status = 200;
        std::vector<Header> headers;
        std::string body;
        bool close = false;
    };
    enum class MessageKind { text, binary };
    struct Message { MessageKind kind = MessageKind::text; std::string data; };
    enum class Delivery { not_sent, possibly_sent, written };
    struct SendResult
    {
        Delivery delivery = Delivery::not_sent;
        std::error_code error;
    };
    using SendHandler = std::move_only_function<void(SendResult)>;

    // Копируемые handles НЕ владеют соединением. Вызовы потокобезопасны;
    // результат означает admission, не факт получения данных клиентом.
    // Reply дополнительно содержит номер HTTP-запроса, чтобы поздний
    // ответ не мог попасть в следующий запрос keep-alive соединения.
    class Reply final
    {
    public:
        Reply() = default;
        [[nodiscard]] Result<void> respond(Response response) const;
    private:
        friend class detail::Session;
        Reply(std::weak_ptr<detail::Session> session, std::uint64_t epoch)
            : session_(std::move(session)), epoch_(epoch) {}
        std::weak_ptr<detail::Session> session_;
        std::uint64_t epoch_ = 0;
    };
    class WebSocket final
    {
    public:
        WebSocket() = default;
        [[nodiscard]] std::uint64_t id() const noexcept { return id_; }
        // Handler вызывается ровно один раз для принятой записи, на strand.
        // При ошибке admission handler не вызывается.
        [[nodiscard]] Result<void> send(Message message, SendHandler handler) const;
        // Прекращает приём записей, отменяет очередь и начинает нормальное
        // WebSocket close после завершения текущей записи.
        [[nodiscard]] Result<void> close() const;
    private:
        friend class detail::Session;
        WebSocket(std::weak_ptr<detail::Session> session, std::uint64_t id)
            : session_(std::move(session)), id_(id) {}
        std::weak_ptr<detail::Session> session_;
        std::uint64_t id_ = 0;
    };
    struct UpgradeDecision
    {
        // Отказ по умолчанию: прикладная авторизация всегда явная.
        bool accept = false;
        std::string subprotocol;
        unsigned reject_status = 403;
    };
    struct Handlers
    {
        // Обработчик может передать Reply и Request на собственный executor.
        // Если ответ не поступит до application_timeout, вернём 504.
        std::move_only_function<void(Request, Reply)> http;
        // Решение upgrade синхронное и неблокирующее: здесь проверяются
        // Origin, Authorization, cookies и прикладной маршрут.
        std::move_only_function<UpgradeDecision(const Request&)> upgrade;
        std::move_only_function<void(WebSocket, const Request&)> opened;
        std::move_only_function<void(WebSocket, Message)> message;
        std::move_only_function<void(std::uint64_t, Failure)> closed;
        // Диагностика не содержит URL, тела, заголовков или private key.
        std::move_only_function<void(std::uint64_t, Failure)> error;
    };
    struct TlsOptions
    {
        std::string certificate_chain_file;
        std::string private_key_file;
        // Непустой CA включает обязательный mTLS. Файлы из доверенной
        // конфигурации, не из HTTP или WS сообщений.
        std::string client_ca_file;
    };
    struct Options
    {
        // TCP: только числовой IP. Port 0 — атомарный выбор свободного порта ОС.
        // Unix: непустой unix_path вместо TCP; TLS при этом запрещён.
        std::string address = "127.0.0.1";
        std::uint16_t port = 0;
        std::string unix_path;
        // Без group: directory 0700, socket 0600, same effective UID.
        // С group: directory owner=euid, group=gid, 0750/0710, socket
        // 0660; UID должен быть в allowlist. Supplementary groups проверяет
        // filesystem access Linux; SO_PEERCRED содержит только effective GID.
        std::optional<std::uint32_t> unix_group{};
        std::vector<std::uint32_t> unix_allowed_uids{};
        // Восстановление только управляемого pathname после crash.
        bool unix_recover_stale = false;
        std::optional<TlsOptions> tls;
        bool allow_non_loopback_plaintext = false;
        // Если список непустой, Host должен совпасть с одним из значений
        // без учёта ASCII-регистра (включая явно указанный порт).
        std::vector<std::string> allowed_hosts;
        std::size_t max_connections = 64;
        std::size_t max_connections_per_ip = 16;
        int backlog = 128;
        std::size_t max_header_bytes = 16 * 1024;
        std::size_t max_header_fields = 128;
        std::size_t max_request_bytes = 1024 * 1024;
        std::size_t max_response_bytes = 1024 * 1024;
        std::size_t max_requests_per_connection = 100;
        std::size_t max_message_bytes = 1024 * 1024;
        std::size_t max_queue_messages = 128;
        std::size_t max_queue_bytes = 2 * 1024 * 1024;
        // Расчётный бюджет payload/header/buffer, не предел RSS процесса.
        std::uint64_t max_buffer_budget = 640ULL * 1024 * 1024;
        std::chrono::milliseconds handshake_timeout{10000};
        std::chrono::milliseconds read_timeout{15000};
        std::chrono::milliseconds application_timeout{15000};
        std::chrono::milliseconds write_timeout{10000};
        std::chrono::milliseconds idle_timeout{30000};
        std::chrono::milliseconds close_timeout{5000};
        std::chrono::milliseconds shutdown_timeout{20000};
    };
    enum class StopMode { drain, abort };
    struct Statistics
    {
        std::uint64_t accepted = 0, rejected = 0, active = 0;
        std::uint64_t http_requests = 0, http_responses = 0;
        std::uint64_t websocket_opened = 0, messages_received = 0;
        std::uint64_t sends_accepted = 0, sends_completed = 0;
        std::uint64_t errors = 0, timeouts = 0;
        bool stopping = false;
        bool stopped = false;
    };

    // Один Server = один listener; несколько Server могут работать на
    // одном io_context. Все пользовательские callbacks одного listener
    // последовательны. Они обязаны быстро вернуть управление executor.
    // Потребитель продолжает run() до остановки и дренирования обработчиков.
    class Server final
    {
    public:
        [[nodiscard]] static Result<std::unique_ptr<Server>> listen(
            boost::asio::any_io_executor executor, Options options, Handlers handlers);
        ~Server();
        Server(const Server&) = delete;
        Server& operator=(const Server&) = delete;
        [[nodiscard]] std::uint16_t port() const noexcept;
        [[nodiscard]] Statistics statistics() const noexcept;
        // Не блокирует поток. Повторный abort может усилить drain.
        // Ошибка означает, что запрос не удалось поставить в executor.
        [[nodiscard]] Result<void> request_stop(StopMode mode = StopMode::drain);
    private:
        explicit Server(std::shared_ptr<detail::State> state) noexcept;
        std::shared_ptr<detail::State> state_;
    };
}
namespace std
{
    template<> struct is_error_code_enum<qxs::server::Errc> : true_type {};
}
