#pragma once

#include <qxs/net/control.hpp>
#include <qxs/net/endpoint.hpp>
#include <qxs/net/tls.hpp>
#include <qxs/net/unix.hpp>

#include <boost/asio/any_io_executor.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <vector>

namespace qxs::websocket
{
    enum class Errc
    {
        not_open = 1,
        invalid_header,
        invalid_text,
        subprotocol_mismatch,
        unsupported_extension,
        peer_closed,
        callback_failed
    };

    [[nodiscard]] std::error_code make_error_code(Errc error) noexcept;

    // Один WebSocket message, а не TCP packet или отдельный frame.
    // std::string владеет байтами и сохраняет встроенные NUL.
    struct Message
    {
        std::string data;
        bool text = true;
    };

    struct Header
    {
        std::string name;
        std::string value;
    };

    enum class Delivery
    {
        not_sent,
        possibly_sent,
        written // локальная запись завершилась, не подтверждение обработки сервером
    };

    struct SendResult
    {
        std::error_code error;
        Delivery delivery = Delivery::not_sent;
    };

    enum class Status { connecting, open, disconnected, stopped };
    enum class Stage { none, dns, tcp, local, tls, upgrade, read, write, close, callback };

    // generation увеличивается при каждой попытке соединения, включая
    // неуспешные. После open приложение должно восстановить подписки
    // и авторизацию согласно протоколу конкретного поставщика.
    struct Event
    {
        Status status;
        std::uint64_t generation;
        Stage stage = Stage::none;
        std::error_code error;
        std::uint16_t peer_close_code = 0;
        bool will_reconnect = false;
        std::chrono::milliseconds retry_after{0};
        unsigned http_status = 0; // 0: HTTP response не получен или не разобран Beast
    };

    // Снимок под одним mutex: queued включает ожидающие и активную
    // запись. Счётчики накопительные, насыщаются на UINT64_MAX.
    struct Statistics
    {
        Status status = Status::connecting;
        std::uint64_t generation = 0;
        std::size_t queued = 0;
        std::size_t queued_bytes = 0;
        std::uint64_t accepted = 0;
        std::uint64_t rejected = 0;
        std::uint64_t completed = 0;
        std::uint64_t written = 0;
        std::uint64_t failed = 0;
        std::uint64_t received = 0;
        std::uint64_t received_bytes = 0;
        std::uint64_t reconnects = 0;
        std::uint64_t callback_errors = 0;
    };

    struct Options
    {
        // Все подключения одного Client используют один strand, общий DNS
        // admission и неизменяемый TLS context. Потоки предоставляет приложение.
        std::size_t max_connections = 32;
        std::size_t max_dns = 32;
        std::size_t max_message_bytes = 4 * 1024 * 1024;
        std::size_t max_queue_messages = 128;
        std::size_t max_queue_bytes = 4 * 1024 * 1024;
        std::chrono::milliseconds connect_timeout{10000};
        std::chrono::milliseconds idle_timeout{30000};
        std::chrono::milliseconds close_timeout{5000};
        std::chrono::milliseconds stable_after{60000};
        std::uint32_t max_reconnects = 5; // 0 отключает автоматический reconnect
        net::BackoffOptions backoff{};
        net::TlsClientOptions tls{};
        std::optional<net::UnixEndpoint> local{};
    };

    struct Request
    {
        std::string url;
        net::EndpointPolicy policy = net::EndpointPolicy::public_only();
        std::vector<Header> headers;
        // Один необязательный subprotocol. Если задан, сервер обязан
        // выбрать именно его, а не произвольное другое значение.
        std::string subprotocol;
    };

    struct Handlers
    {
        std::move_only_function<void(Event)> event;
        std::move_only_function<void(std::uint64_t, Message)> message;
    };

    namespace detail { struct State; struct Context; }

    class Connection final
    {
    public:
        using SendHandler = std::move_only_function<void(SendResult)>;
        ~Connection();
        Connection(const Connection&) = delete;
        Connection& operator=(const Connection&) = delete;

        // Admission потокобезопасен; при отказе callback не вызывается.
        // generation берётся из open event: команда старого поколения
        // не сможет случайно попасть в уже восстановленное соединение.
        // Дедлайн охватывает очередь и фактическую запись. Истечение
        // активной записи аварийно закрывает транспорт, поскольку часть
        // сообщения уже могла уйти в сеть.
        [[nodiscard]] Result<void> send(std::uint64_t generation, Message message,
            net::Deadline deadline, SendHandler completion, std::stop_token stop = {});

        // Отмена ожидающей записи не влияет на другие операции. Отмена
        // уже начатой записи закрывает поколение: прерывание фрагмента
        // не позволяет безопасно продолжить тот же WebSocket stream.
        [[nodiscard]] Statistics statistics() const;

        // close: прекратить admission, отменить не начатые записи,
        // дождаться текущей записи в пределах close_timeout и выполнить
        // RFC 6455 close handshake. abort: немедленно отменить I/O.
        // Завершение наблюдается через stopped event, не через return.
        [[nodiscard]] Result<void> close() noexcept;
        [[nodiscard]] Result<void> abort() noexcept;

    private:
        friend class Client;
        explicit Connection(std::shared_ptr<detail::State> state) noexcept;
        std::shared_ptr<detail::State> state_;
    };

    class Client final
    {
    public:
        // Executor и его execution_context должны существовать и исполняться
        // до уничтожения всех Connection и завершения всех I/O (drain).
        // Нельзя вызывать io_context::stop вместо drain. Callback не должен
        // блокировать strand или ожидать завершения другой операции клиента.
        [[nodiscard]] static Result<std::unique_ptr<Client>> create(
            boost::asio::any_io_executor executor, Options options = {});
        ~Client();
        Client(const Client&) = delete;
        Client& operator=(const Client&) = delete;

        // Принятие возвращает владеющий Connection. DNS/TCP/TLS/upgrade
        // и все последующие события асинхронны. Обработчики выполняются
        // на общем strand; ни один не вызывается inline из connect/send.
        [[nodiscard]] Result<std::unique_ptr<Connection>> connect(
            Request request, Handlers handlers, std::stop_token stop = {});

        // Закрывает admission навсегда и запрашивает abort всех подключений.
        // Не блокирует executor; приложение обеспечивает последующий drain.
        void shutdown() noexcept;

    private:
        explicit Client(std::shared_ptr<detail::Context> context) noexcept;
        std::shared_ptr<detail::Context> context_;
    };
}

namespace std
{
    template <> struct is_error_code_enum<qxs::websocket::Errc> : true_type {};
}
