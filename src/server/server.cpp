#include "internal.hpp"
#include <qxs/net/unix.hpp>
#include <algorithm>
#include <sys/file.h>
#include <cstring>
#include <boost/asio/post.hpp>
#include <boost/asio/ip/v6_only.hpp>
#include <openssl/ssl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <limits>

namespace qxs::server::detail
{
    namespace
    {
        std::error_code sys_error() noexcept { return {errno, std::generic_category()}; }
        void cancel_timer(asio::steady_timer& timer) noexcept
        {
            // В Boost.Asio 1.90 осталась только throwing перегрузка cancel().
            // Обработчики всё равно проверяют состояние, поэтому cleanup
            // не зависит от того, успела ли физическая отмена таймера.
            try { static_cast<void>(timer.cancel()); } catch (...) {}
        }
        template<class Socket>
        void close_socket(Socket& socket) noexcept
        { Error ignored; socket.close(ignored); }
    }

    UnixPath::~UnixPath()
    {
        static_cast<void>(cleanup());
        if (dir >= 0) static_cast<void>(::close(dir));
    }
    Result<std::string> UnixPath::prepare(const Options& options)
    {
        const auto& path = options.unix_path;
        // Не принимаем abstract socket или относительный путь. Не удаляем
        // найденный socket автоматически: он может принадлежать живому процессу.
        if (!net::valid_unix_path(path))
            return std::unexpected(make_error_code(Errc::unsafe_socket_path));
        const auto slash = path.rfind('/');
        name = path.substr(slash + 1);
        if (name.empty() || name == "." || name == "..")
            return std::unexpected(make_error_code(Errc::unsafe_socket_path));
        const auto parent = slash == 0 ? std::string("/") : path.substr(0, slash);
        // O_NOFOLLOW на каждом компоненте, а не только на последнем.
        dir = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (dir < 0) return std::unexpected(sys_error());
        std::size_t first = 1;
        while (first < parent.size())
        {
            const auto end = parent.find('/', first);
            const auto component = parent.substr(first, end == parent.npos ? parent.npos : end - first);
            const int next = ::openat(dir, component.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (next < 0) return std::unexpected(sys_error());
            static_cast<void>(::close(dir)); dir = next;
            if (end == parent.npos) break;
            first = end + 1;
        }
        struct stat st{};
        if (::fstat(dir, &st) != 0) return std::unexpected(sys_error());
        const auto permissions = st.st_mode & 0777;
        const bool valid_mode = options.unix_group ?
            ((permissions == 0750 || permissions == 0710) && st.st_gid == *options.unix_group) : permissions == 0700;
        if (!S_ISDIR(st.st_mode) || st.st_uid != ::geteuid() || !valid_mode)
            return std::unexpected(make_error_code(Errc::unsafe_socket_path));
        // Все QXS listeners удерживают один lock до закрытия acceptor.
        // Lock-файл никогда не удаляется, иначе два процесса могут взять
        // flock на разных inode. Group не имеет write-доступа к directory.
        const auto lock_name = name + ".lock";
        const bool existing = ::fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
        if (!existing && errno != ENOENT) return std::unexpected(sys_error());
        bool previous_lock = true;
        if (existing)
        {
            // Не создаём признак managed socket для чужого pathname.
            lock_fd = ::openat(dir, lock_name.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (lock_fd < 0 && errno == ENOENT) return std::unexpected(ec(std::errc::file_exists));
        }
        else
        {
            lock_fd = ::openat(dir, lock_name.c_str(), O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (lock_fd >= 0) previous_lock = false;
            else if (errno == EEXIST) lock_fd = ::openat(dir, lock_name.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        }
        if (lock_fd < 0) return std::unexpected(sys_error());
        struct stat lock_stat{};
        if (::fstat(lock_fd, &lock_stat) != 0) return std::unexpected(sys_error());
        if (!S_ISREG(lock_stat.st_mode) || lock_stat.st_uid != ::geteuid() || lock_stat.st_nlink != 1 ||
            (lock_stat.st_mode & 0777) != 0600) return std::unexpected(make_error_code(Errc::unsafe_socket_path));
        if (::flock(lock_fd, LOCK_EX | LOCK_NB) != 0)
        {
            // Другой listener уже владеет этим именем, в том числе пока
            // bind ещё не завершён. Блокировку не обходим и socket не
            // удаляем даже при явно включённом stale recovery.
            const auto error = sys_error();
            if (error == std::errc::operation_would_block)
                return std::unexpected(ec(std::errc::file_exists));
            return std::unexpected(error);
        }
        auto anchored = "/proc/self/fd/" + std::to_string(dir) + "/" + name;
        if (anchored.size() >= sizeof(sockaddr_un::sun_path))
            return std::unexpected(make_error_code(Errc::unsafe_socket_path));
        if (::fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0)
        {
            // Не удаляем произвольный existing socket. Нужен прежний
            // lock, явно разрешённое recovery и kernel ECONNREFUSED.
            if (!options.unix_recover_stale || !previous_lock || !S_ISSOCK(st.st_mode) ||
                st.st_uid != ::geteuid() || (st.st_mode & 0777) != (options.unix_group ? 0660 : 0600) ||
                (options.unix_group && st.st_gid != *options.unix_group))
                return std::unexpected(ec(std::errc::file_exists));
            const int probe = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
            if (probe < 0) return std::unexpected(sys_error());
            sockaddr_un address{}; address.sun_family = AF_UNIX;
            std::memcpy(address.sun_path, anchored.c_str(), anchored.size() + 1);
            const auto connected = ::connect(probe, reinterpret_cast<sockaddr*>(&address), sizeof(address));
            const int reason = errno;
            static_cast<void>(::close(probe));
            if (connected == 0 || reason != ECONNREFUSED) return std::unexpected(ec(std::errc::file_exists));
            struct stat again{};
            if (::fstatat(dir, name.c_str(), &again, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISSOCK(again.st_mode) ||
                again.st_dev != st.st_dev || again.st_ino != st.st_ino || again.st_uid != ::geteuid())
                return std::unexpected(make_error_code(Errc::unsafe_socket_path));
            if (::unlinkat(dir, name.c_str(), 0) != 0) return std::unexpected(sys_error());
        }
        else if (errno != ENOENT) return std::unexpected(sys_error());
        // Linux procfs удерживает открытый directory inode до bind.
        return anchored;
    }
    Result<void> UnixPath::claim(const Options& options)
    {
        struct stat st{};
        if (::fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0) return std::unexpected(sys_error());
        if (!S_ISSOCK(st.st_mode) || st.st_uid != ::geteuid())
            return std::unexpected(make_error_code(Errc::unsafe_socket_path));
        device = st.st_dev; inode = st.st_ino; owned = true;
        // Устанавливаем group и mode до listen. Directory не writable
        // для группы; никто не может заменить inode между fstat/chmod,
        // кроме доверенного service UID/root. Process-wide umask не меняем.
        if (options.unix_group && ::fchownat(dir, name.c_str(), static_cast<uid_t>(-1),
            static_cast<gid_t>(*options.unix_group), AT_SYMLINK_NOFOLLOW) != 0) return std::unexpected(sys_error());
        if (::fchmodat(dir, name.c_str(), options.unix_group ? 0660 : 0600, 0) != 0) return std::unexpected(sys_error());
        return {};
    }
    std::error_code UnixPath::cleanup() noexcept
    {
        // Lock освобождается только после unlink/check; на всех путях.
        struct Unlock { int& fd; ~Unlock() { if (fd >= 0) { static_cast<void>(::close(fd)); fd = -1; } } } unlock{lock_fd};
        if (!owned) return {};
        owned = false;
        struct stat st{};
        if (::fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) != 0)
        {
            if (errno == ENOENT) return {};
            return sys_error();
        }
        if (!S_ISSOCK(st.st_mode) || st.st_dev != device || st.st_ino != inode)
            return make_error_code(Errc::unsafe_socket_path);
        if (::unlinkat(dir, name.c_str(), 0) != 0 && errno != ENOENT) return sys_error();
        return {};
    }
    Result<std::unique_ptr<ssl::context>> make_tls_context(const TlsOptions& o)
    {
        if (o.certificate_chain_file.empty() || o.private_key_file.empty() ||
            o.certificate_chain_file.find('\0') != std::string::npos ||
            o.private_key_file.find('\0') != std::string::npos || o.client_ca_file.find('\0') != std::string::npos)
            return std::unexpected(ec(std::errc::invalid_argument));
        try
        {
            auto ctx = std::make_unique<ssl::context>(ssl::context::tls_server);
            auto* native_ctx = ctx->native_handle();
            if (SSL_CTX_set_min_proto_version(native_ctx, TLS1_2_VERSION) != 1 ||
                SSL_CTX_set_max_early_data(native_ctx, 0) != 1 || SSL_CTX_set_num_tickets(native_ctx, 0) != 1)
                return std::unexpected(make_error_code(Errc::tls_configuration));
            SSL_CTX_set_options(native_ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_TICKET);
            SSL_CTX_set_session_cache_mode(native_ctx, SSL_SESS_CACHE_OFF);
            // Daemon не должен неожиданно ждать ввода passphrase в терминале.
            // Этот профиль принимает PEM key, доступный без интерактивного ввода.
            ctx->set_password_callback([](std::size_t, ssl::context::password_purpose) { return std::string{}; });
            ctx->use_certificate_chain_file(o.certificate_chain_file);
            ctx->use_private_key_file(o.private_key_file, ssl::context::pem);
            if (SSL_CTX_check_private_key(native_ctx) != 1)
                return std::unexpected(make_error_code(Errc::tls_configuration));
            if (!o.client_ca_file.empty())
            {
                ctx->load_verify_file(o.client_ca_file);
                ctx->set_verify_mode(ssl::verify_peer | ssl::verify_fail_if_no_peer_cert);
                // Передаём имена CA в CertificateRequest (не заменяет проверку цепочки).
                auto* names = SSL_load_client_CA_file(o.client_ca_file.c_str());
                if (!names) return std::unexpected(make_error_code(Errc::tls_configuration));
                SSL_CTX_set_client_CA_list(native_ctx, names); // OpenSSL принимает владение.
            }
            else ctx->set_verify_mode(ssl::verify_none);
            return ctx;
        }
        catch (...) { return std::unexpected(exception_code()); }
    }

    State::State(asio::any_io_executor executor, Options value, Handlers callbacks)
        : strand(asio::make_strand(std::move(executor))), options(std::move(value)),
          handlers(std::move(callbacks)), retry_(strand), shutdown_(strand) {}

    Result<void> State::bind()
    {
        // Синхронно открываем только локальные ресурсы, до публикации State.
        // Никакой DNS, connect или пользовательский callback здесь не выполняется.
        if (!options.unix_path.empty())
        {
            auto path = unix_path_.prepare(options);
            if (!path) return std::unexpected(path.error());
            local_.emplace(strand);
            local_->open(Local());
            local_->bind(Local::endpoint(*path));
            if (auto result = unix_path_.claim(options); !result) return result;
            local_->listen(options.backlog);
            return {};
        }
        Error error;
        const auto addr = asio::ip::make_address(options.address, error);
        if (error) return std::unexpected(native(error));
        if (!options.tls && !addr.is_loopback() && !options.allow_non_loopback_plaintext)
            return std::unexpected(ec(std::errc::permission_denied));
        if (options.tls)
        {
            auto ctx = make_tls_context(*options.tls);
            if (!ctx) return std::unexpected(ctx.error());
            tls_context = std::move(*ctx);
        }
        const Tcp::endpoint endpoint(addr, options.port);
        tcp_.emplace(strand);
        tcp_->open(endpoint.protocol());
        if (addr.is_v6()) tcp_->set_option(asio::ip::v6_only(true));
        tcp_->set_option(asio::socket_base::reuse_address(true));
        tcp_->bind(endpoint);
        tcp_->listen(options.backlog);
        bound_port = tcp_->local_endpoint().port();
        return {};
    }
    void State::start()
    {
        asio::post(strand, [self = shared_from_this()] { self->accept_next(); });
    }
    void State::accept_next() noexcept
    {
        if (requested.load() != 0) { accept_alive_.store(false); return; }
        try
        {
            // Обе перегрузки создают принятый socket на том же strand.
            // Одновременно выполняется только один accept на listener.
            auto handler = [self = shared_from_this()](Error error, auto socket)
            {
                if (self->requested.load() != 0)
                { close_socket(socket); self->accept_alive_.store(false); return; }
                if (error)
                {
                    self->report(0, {Stage::accept, native(error)});
                    self->retry_accept(); return;
                }
                try
                {
                    // Ограничиваем скорость accept/reject при исчерпанных
                    // слотах: соединения остаются в ограниченном backlog ОС.
                    if (!self->accepted(std::move(socket))) { self->retry_accept(); return; }
                }
                catch (...)
                {
                    self->counters.rejected.fetch_add(1);
                    self->report(0, {Stage::accept, exception_code()});
                    self->retry_accept(); return;
                }
                self->accept_next();
            };
            if (tcp_) tcp_->async_accept(strand, std::move(handler));
            else local_->async_accept(strand, std::move(handler));
        }
        catch (...)
        {
            report(0, {Stage::accept, exception_code()});
            retry_accept();
        }
    }
    void State::retry_accept() noexcept
    {
        if (requested.load() != 0) { accept_alive_.store(false); return; }
        try
        {
            // EMFILE/ENFILE и transient ошибки не должны образовывать busy loop.
            retry_.expires_after(std::chrono::milliseconds(100));
            retry_.async_wait([self = shared_from_this()](Error error)
            {
                if (self->requested.load() != 0) { self->accept_alive_.store(false); return; }
                if (error)
                {
                    self->report(0, {Stage::accept, native(error)});
                    self->accept_alive_.store(false);
                    static_cast<void>(self->request_stop(StopMode::abort));
                    return;
                }
                self->accept_next();
            });
        }
        catch (...)
        {
            report(0, {Stage::accept, exception_code()});
            accept_alive_.store(false);
            // В частности, невозможность выделить память для таймера.
            // Выполняем аварийный shutdown на уже принадлежащем нам strand.
            { std::lock_guard lock(stop_mutex_); requested.store(2); }
            stop_on_strand();
        }
    }
    bool State::admit_ip(const Peer& peer) const noexcept
    {
        std::size_t count = 0;
        for (const auto& [id, weak] : sessions_)
        {
            static_cast<void>(id);
            if (auto session = weak.lock(); session && !session->peer().local && session->peer().address == peer.address)
                ++count;
        }
        return count < options.max_connections_per_ip;
    }
    bool State::accepted(Tcp::socket socket)
    {
        Error error;
        const auto remote = socket.remote_endpoint(error);
        if (error) throw boost::system::system_error(error);
        Peer peer; peer.address = remote.address().to_string(); peer.port = remote.port(); peer.tls = bool(tls_context);
        if (counters.active.load() >= options.max_connections || !admit_ip(peer) || next_id_ == std::numeric_limits<std::uint64_t>::max())
        { counters.rejected.fetch_add(1); close_socket(socket); return false; }
        peer.id = next_id_++;
        socket.set_option(Tcp::no_delay(true), error);
        if (error) throw boost::system::system_error(error);
        register_session(tls_context ? make_tls(shared_from_this(), std::move(peer), std::move(socket)) :
                                       make_plain(shared_from_this(), std::move(peer), std::move(socket)));
        return true;
    }
    bool State::accepted(Local::socket socket)
    {
        // Проверяем фактического Linux peer непосредственно после accept.
        // Unix file permissions сами по себе не являются идентичностью.
        auto cred = net::unix_peer(socket.native_handle());
        if (!cred) throw std::system_error(cred.error());
        const bool allowed = options.unix_group ?
            std::ranges::find(options.unix_allowed_uids, cred->uid) != options.unix_allowed_uids.end() : cred->uid == ::geteuid();
        if (!allowed ||
            counters.active.load() >= options.max_connections || next_id_ == std::numeric_limits<std::uint64_t>::max())
        { counters.rejected.fetch_add(1); close_socket(socket); return false; }
        Peer peer; peer.id = next_id_++; peer.local = true;
        peer.uid = cred->uid; peer.gid = cred->gid; peer.pid = cred->pid;
        register_session(make_local(shared_from_this(), std::move(peer), std::move(socket)));
        return true;
    }
    void State::register_session(std::shared_ptr<Session> session)
    {
        sessions_.emplace(session->peer().id, session);
        counters.accepted.fetch_add(1);
        session->start();
    }
    Result<void> State::request_stop(StopMode mode)
    {
        try
        {
            if (mode != StopMode::drain && mode != StopMode::abort)
                return std::unexpected(ec(std::errc::invalid_argument));
            std::lock_guard lock(stop_mutex_);
            const int desired = mode == StopMode::abort ? 2 : 1;
            if (requested.load() >= desired) return {};
            // post может выделять память. Сначала успешно ставим задачу,
            // затем публикуем stop. stop_on_strand синхронизируется mutex.
            asio::post(strand, [self = shared_from_this()] { self->stop_on_strand(); });
            requested.store(desired);
            return {};
        }
        catch (...) { return std::unexpected(exception_code()); }
    }
    void State::stop_sessions(bool abort_all) noexcept
    {
        // abort()/drain() могут удалить текущую запись. Сначала продвигаем
        // iterator; пользовательские callbacks не выполняют stop inline.
        for (auto it = sessions_.begin(); it != sessions_.end();)
        {
            auto current = it++;
            if (auto session = current->second.lock())
            {
                if (abort_all) session->abort({Stage::shutdown, ec(std::errc::operation_canceled)});
                else session->drain();
            }
        }
    }
    void State::stop_on_strand() noexcept
    {
        int mode;
        { std::lock_guard lock(stop_mutex_); mode = requested.load(); }
        if (!stop_processed_.load())
        {
            if (tcp_) close_socket(*tcp_);
            if (local_) close_socket(*local_);
            if (auto failure = unix_path_.cleanup()) report(0, {Stage::shutdown, failure});
            cancel_timer(retry_);
            if (mode == 1)
            {
                try
                {
                    shutdown_.expires_after(options.shutdown_timeout);
                    shutdown_.async_wait([self = shared_from_this()](Error error)
                    {
                        if (!error) self->stop_sessions(true);
                    });
                }
                catch (...) { mode = 2; }
            }
        }
        if (mode == 2) cancel_timer(shutdown_);
        stop_sessions(mode == 2);
        if (sessions_.empty()) cancel_timer(shutdown_);
        stop_processed_.store(true);
    }
    void State::remove(std::uint64_t id) noexcept
    {
        sessions_.erase(id);
        if (requested.load() != 0 && sessions_.empty()) cancel_timer(shutdown_);
    }
    void State::report(std::uint64_t id, Failure failure) noexcept
    {
        counters.errors.fetch_add(1);
        if (failure.code == ec(std::errc::timed_out)) counters.timeouts.fetch_add(1);
        try { if (handlers.error) handlers.error(id, failure); } catch (...) {}
    }
    void State::notify_closed(std::uint64_t id, Failure failure) noexcept
    {
        try { if (handlers.closed) handlers.closed(id, failure); }
        catch (...) { report(id, {Stage::application, exception_code()}); }
    }
    Statistics State::snapshot() const noexcept
    {
        // Снимок счётчиков не транзакционный, но каждый элемент атомарен.
        Statistics s;
        s.accepted=counters.accepted.load(); s.rejected=counters.rejected.load(); s.active=counters.active.load();
        s.http_requests=counters.http_requests.load(); s.http_responses=counters.http_responses.load();
        s.websocket_opened=counters.websocket_opened.load(); s.messages_received=counters.messages_received.load();
        s.sends_accepted=counters.sends_accepted.load(); s.sends_completed=counters.sends_completed.load();
        s.errors=counters.errors.load(); s.timeouts=counters.timeouts.load();
        s.stopping=requested.load()!=0;
        s.stopped=s.stopping && stop_processed_.load() && !accept_alive_.load() && s.active==0;
        return s;
    }

    Session::Session(std::shared_ptr<State> owner, Peer peer)
        : owner_(std::move(owner)), peer_(std::move(peer))
    { owner_->counters.active.fetch_add(1); }
    Session::~Session() { owner_->counters.active.fetch_sub(1); }

    void Session::schedule_wake_locked()
    {
        if (wake_pending_) return;
        asio::post(owner_->strand, [self = shared_from_this()]
        {
            { std::lock_guard lock(self->mutex_); self->wake_pending_ = false; }
            self->wake();
        });
        wake_pending_ = true;
    }
    void Session::open_reply(std::uint64_t epoch, Clock::time_point deadline)
    {
        std::lock_guard lock(mutex_);
        epoch_ = epoch; reply_deadline_ = deadline; reply_open_ = true;
    }
    Result<void> Session::reply(std::uint64_t epoch, Response response)
    {
        if (auto valid = validate_response(response, owner_->options); !valid) return valid;
        try
        {
            std::lock_guard lock(mutex_);
            if (sealed_ || !reply_open_ || epoch != epoch_ || owner_->requested.load() == 2)
                return std::unexpected(make_error_code(Errc::stale_handle));
            if (Clock::now() >= reply_deadline_) return std::unexpected(ec(std::errc::timed_out));
            schedule_wake_locked();
            reply_.emplace(std::move(response)); reply_open_ = false;
            return {};
        }
        catch (...) { return std::unexpected(exception_code()); }
    }
    std::optional<Response> Session::take_reply(bool expire)
    {
        std::lock_guard lock(mutex_);
        if (reply_)
        {
            // Ответ был принят до deadline. На strand дополнительно проверим
            // общий application deadline перед началом отправки.
            auto result = std::move(reply_); reply_.reset(); return result;
        }
        if (expire) reply_open_ = false;
        return {};
    }
    void Session::open_websocket()
    { std::lock_guard lock(mutex_); ws_open_ = true; }
    Result<void> Session::send(Message message, SendHandler handler)
    {
        const auto& o = owner_->options;
        if (!handler || (message.kind != MessageKind::text && message.kind != MessageKind::binary) ||
            message.data.size() > o.max_message_bytes || (message.kind == MessageKind::text && !utf8(message.data)))
            return std::unexpected(make_error_code(Errc::invalid_message));
        Pending pending{std::move(message), std::move(handler), Clock::now() + o.write_timeout};
        try
        {
            std::unique_lock lock(mutex_);
            if (sealed_ || !ws_open_ || close_requested_ || owner_->requested.load()!=0)
                return std::unexpected(make_error_code(Errc::stale_handle));
            if (queued_count_ >= o.max_queue_messages || pending.message.data.size() > o.max_queue_bytes - queued_bytes_)
                return std::unexpected(make_error_code(Errc::queue_full));
            // Wake сначала: если deque allocation выбросит исключение,
            // уже запланированный wake увидит пустую очередь, не потеряв слот.
            schedule_wake_locked();
            queue_.push_back(std::move(pending));
            ++queued_count_; queued_bytes_ += queue_.back().message.data.size();
            owner_->counters.sends_accepted.fetch_add(1);
            return {};
        }
        catch (...) { return std::unexpected(exception_code()); }
    }
    Result<void> Session::close()
    {
        try
        {
            std::lock_guard lock(mutex_);
            if (sealed_ || !ws_open_) return std::unexpected(make_error_code(Errc::stale_handle));
            if (close_requested_) return {};
            schedule_wake_locked(); close_requested_ = true;
            return {};
        }
        catch (...) { return std::unexpected(exception_code()); }
    }
    bool Session::wants_close()
    { std::lock_guard lock(mutex_); return close_requested_ || owner_->requested.load()!=0; }
    bool Session::has_send()
    { std::lock_guard lock(mutex_); return !queue_.empty(); }
    std::optional<Pending> Session::pop_send()
    {
        std::lock_guard lock(mutex_);
        if (queue_.empty() || sealed_ || close_requested_ || owner_->requested.load()!=0) return {};
        auto entry = std::move(queue_.front()); queue_.pop_front();
        // Слот остаётся занятым, пока async_write использует payload.
        return entry;
    }
    void Session::complete(Pending pending, SendResult result) noexcept
    {
        {
            std::lock_guard lock(mutex_);
            --queued_count_; queued_bytes_ -= pending.message.data.size();
        }
        owner_->counters.sends_completed.fetch_add(1);
        try { pending.handler(result); }
        catch (...) { owner_->report(peer_.id, {Stage::application, exception_code()}); }
    }
    void Session::discard_queue(std::error_code reason) noexcept
    {
        // Не создаём временный deque в noexcept: его default constructor
        // может аллоцировать память. Извлекаем по одному, вызываем вне lock.
        for (;;)
        {
            std::optional<Pending> entry;
            {
                std::lock_guard lock(mutex_);
                if (queue_.empty()) return;
                entry.emplace(std::move(queue_.front())); queue_.pop_front();
            }
            complete(std::move(*entry), {Delivery::not_sent, reason});
        }
    }
    void Session::seal_mailbox() noexcept
    {
        std::lock_guard lock(mutex_);
        sealed_ = true; ws_open_ = false; reply_open_ = false; reply_.reset();
    }
}

namespace qxs::server
{
    std::optional<std::string_view> Request::find_header(std::string_view name) const noexcept
    {
        for (const auto& field : headers)
            if (detail::equal_ascii(field.name, name)) return field.value;
        return {};
    }
    Result<void> Reply::respond(Response response) const
    {
        if (auto session = session_.lock()) return session->reply(epoch_, std::move(response));
        return std::unexpected(make_error_code(Errc::stale_handle));
    }
    Result<void> WebSocket::send(Message message, SendHandler handler) const
    {
        if (auto session = session_.lock()) return session->send(std::move(message), std::move(handler));
        return std::unexpected(make_error_code(Errc::stale_handle));
    }
    Result<void> WebSocket::close() const
    {
        if (auto session = session_.lock()) return session->close();
        return std::unexpected(make_error_code(Errc::stale_handle));
    }
    Server::Server(std::shared_ptr<detail::State> state) noexcept : state_(std::move(state)) {}
    Result<std::unique_ptr<Server>> Server::listen(boost::asio::any_io_executor executor, Options options, Handlers handlers)
    {
        try
        {
            if (auto valid = detail::validate_options(options); !valid) return std::unexpected(valid.error());
            auto state = std::make_shared<detail::State>(std::move(executor), std::move(options), std::move(handlers));
            if (auto bound = state->bind(); !bound) return std::unexpected(bound.error());
            auto server = std::unique_ptr<Server>(new Server(state));
            state->start();
            return server;
        }
        catch (...) { return std::unexpected(detail::exception_code()); }
    }
    Server::~Server()
    {
        if (state_ && !state_->snapshot().stopped)
            static_cast<void>(state_->request_stop(StopMode::abort));
    }
    std::uint16_t Server::port() const noexcept { return state_->bound_port; }
    Statistics Server::statistics() const noexcept { return state_->snapshot(); }
    Result<void> Server::request_stop(StopMode mode) { return state_->request_stop(mode); }
}
