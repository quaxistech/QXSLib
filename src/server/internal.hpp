#pragma once

#include <qxs/server/server.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>

#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <utility>
#include <string_view>
#include <sys/types.h>

namespace qxs::server::detail
{
    namespace asio = boost::asio;
    namespace ssl = asio::ssl;
    using Tcp = asio::ip::tcp;
    using Local = asio::local::stream_protocol;
    using Error = boost::system::error_code;
    using Clock = std::chrono::steady_clock;
    using Strand = asio::strand<asio::any_io_executor>;

    inline std::error_code ec(std::errc value) noexcept { return std::make_error_code(value); }
    inline std::error_code native(Error value) noexcept { return static_cast<std::error_code>(value); }
    std::error_code exception_code() noexcept;
    bool token(std::string_view value) noexcept;
    bool header_value(std::string_view value) noexcept;
    bool valid_host(std::string_view value) noexcept;
    bool equal_ascii(std::string_view a, std::string_view b) noexcept;
    bool utf8(std::string_view value) noexcept;
    bool valid_target(std::string_view value) noexcept;
    bool offered_protocol(std::string_view list, std::string_view selected) noexcept;
    Result<void> validate_options(const Options&);
    Result<void> validate_response(const Response&, const Options&) noexcept;

    // RAII для имени файлового Unix socket. Дескриптор каталога
    // удерживает конкретный inode, даже если его путь был переименован.
    // Удаляем только inode, созданный нашим bind().
    struct UnixPath final
    {
        int dir = -1;
        int lock_fd = -1;
        std::string name;
        dev_t device = 0;
        ino_t inode = 0;
        bool owned = false;
        ~UnixPath();
        UnixPath() = default;
        UnixPath(const UnixPath&) = delete;
        UnixPath& operator=(const UnixPath&) = delete;
        Result<std::string> prepare(const Options&);
        Result<void> claim(const Options&);
        std::error_code cleanup() noexcept;
    };
    Result<std::unique_ptr<ssl::context>> make_tls_context(const TlsOptions&);

    class Session;
    struct Counters
    {
        std::atomic<std::uint64_t> accepted{0}, rejected{0}, active{0},
            http_requests{0}, http_responses{0}, websocket_opened{0},
            messages_received{0}, sends_accepted{0}, sends_completed{0},
            errors{0}, timeouts{0};
    };

    // State переживает фасад Server до завершения I/O. Карта содержит
    // weak_ptr: State и Session не образуют циклического владения.
    class State final : public std::enable_shared_from_this<State>
    {
    public:
        State(asio::any_io_executor executor, Options value, Handlers callbacks);
        Result<void> bind();
        void start();
        Result<void> request_stop(StopMode);
        void remove(std::uint64_t id) noexcept;
        void report(std::uint64_t id, Failure failure) noexcept;
        void notify_closed(std::uint64_t id, Failure failure) noexcept;
        Statistics snapshot() const noexcept;

        Strand strand;
        const Options options;
        Handlers handlers;
        Counters counters;
        std::unique_ptr<ssl::context> tls_context;
        std::uint16_t bound_port = 0;
        std::atomic<int> requested{0};
    private:
        void accept_next() noexcept;
        void retry_accept() noexcept;
        bool accepted(Tcp::socket socket);
        bool accepted(Local::socket socket);
        void register_session(std::shared_ptr<Session> session);
        bool admit_ip(const Peer&) const noexcept;
        void stop_on_strand() noexcept;
        void stop_sessions(bool abort) noexcept;

        std::optional<Tcp::acceptor> tcp_;
        std::optional<Local::acceptor> local_;
        UnixPath unix_path_;
        asio::steady_timer retry_, shutdown_;
        std::map<std::uint64_t, std::weak_ptr<Session>> sessions_;
        std::uint64_t next_id_ = 1;
        std::mutex stop_mutex_;
        std::atomic<bool> accept_alive_{true}, stop_processed_{false};
    };

    struct Pending
    {
        Message message;
        SendHandler handler;
        Clock::time_point deadline;
    };

    // Общая часть всех трёх транспортов. mutex защищает только mailbox:
    // ни socket, ни timers, ни callback приложения под ним не вызываются.
    // Суммарный лимит включает запись, находящуюся в активном async_write.
    class Session : public std::enable_shared_from_this<Session>
    {
    public:
        Session(std::shared_ptr<State> owner, Peer peer);
        virtual ~Session();
        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;
        virtual void start() noexcept = 0;
        virtual void drain() noexcept = 0;
        virtual void abort(Failure) noexcept = 0;
        const Peer& peer() const noexcept { return peer_; }
        Result<void> reply(std::uint64_t epoch, Response response);
        Result<void> send(Message message, SendHandler handler);
        Result<void> close();
    protected:
        Reply reply_handle(std::uint64_t epoch) { return Reply(weak_from_this(), epoch); }
        WebSocket websocket_handle() { return WebSocket(weak_from_this(), peer_.id); }
        void open_reply(std::uint64_t epoch, Clock::time_point deadline);
        std::optional<Response> take_reply(bool expire = false);
        void open_websocket();
        void seal_mailbox() noexcept;
        bool wants_close();
        bool has_send();
        std::optional<Pending> pop_send();
        void discard_queue(std::error_code) noexcept;
        void complete(Pending pending, SendResult result) noexcept;
        virtual void wake() noexcept = 0;
        std::shared_ptr<State> owner_;
        Peer peer_;
    private:
        // Вызывается только при захваченном mutex. post не выполняет
        // handler inline. Один wake на любое число ожидающих сообщений.
        void schedule_wake_locked();
        std::mutex mutex_;
        bool wake_pending_ = false, sealed_ = false, ws_open_ = false, close_requested_ = false;
        bool reply_open_ = false;
        std::uint64_t epoch_ = 0;
        Clock::time_point reply_deadline_{};
        std::optional<Response> reply_;
        std::deque<Pending> queue_;
        std::size_t queued_count_ = 0, queued_bytes_ = 0;
    };

    std::shared_ptr<Session> make_plain(std::shared_ptr<State>, Peer, Tcp::socket);
    std::shared_ptr<Session> make_tls(std::shared_ptr<State>, Peer, Tcp::socket);
    std::shared_ptr<Session> make_local(std::shared_ptr<State>, Peer, Local::socket);
}
