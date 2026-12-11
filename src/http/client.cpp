#include <qxs/http/client.hpp>
#include <qxs/net/error.hpp>
#include <qxs/net/resolver.hpp>

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/system/system_error.hpp>
#include <curl/curl.h>
#include <openssl/x509v3.h>

#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <cstddef>
#include <netinet/in.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cerrno>
#include <cstring>
#include <limits>
#include <list>
#include <mutex>
#include <new>
#include <string_view>
#include <thread>

#if LIBCURL_VERSION_NUM < 0x080a00
#error QXSLib HTTP requires libcurl 8.10.0 or newer
#endif

namespace qxs::http
{
    namespace
    {
        using Clock = net::Deadline::Clock;
        using namespace std::chrono_literals;

        std::error_code ec(std::errc code) noexcept
        {
            return std::make_error_code(code);
        }

        // Отдельные категории сохраняют числовой код C API. Строки
        // curl_easy_strerror/curl_multi_strerror — статические описания,
        // а не потенциально секретный текст errorbuffer конкретного запроса.
        class EasyCategory final : public std::error_category
        {
        public:
            const char* name() const noexcept override { return "qxs.curl.easy"; }
            std::string message(int code) const override
            {
                return curl_easy_strerror(static_cast<CURLcode>(code));
            }
        };

        class MultiCategory final : public std::error_category
        {
        public:
            const char* name() const noexcept override { return "qxs.curl.multi"; }
            std::string message(int code) const override
            {
                return curl_multi_strerror(static_cast<CURLMcode>(code));
            }
        };

        std::error_code easy_error(CURLcode code) noexcept
        {
            static const EasyCategory category;
            return {static_cast<int>(code), category};
        }

        std::error_code multi_error(CURLMcode code) noexcept
        {
            static const MultiCategory category;
            return {static_cast<int>(code), category};
        }

        // Вызывать только в catch. Не используем what(): текст ошибки
        // внешней библиотеки может содержать URL или файловый путь.
        std::error_code exception_code() noexcept
        {
            try { throw; }
            catch (const std::bad_alloc&) { return ec(std::errc::not_enough_memory); }
            catch (const boost::system::system_error& e)
            { return static_cast<std::error_code>(e.code()); }
            catch (const std::system_error& e) { return e.code(); }
            catch (...) { return ec(std::errc::io_error); }
        }

        // Стандарт гарантирует потокобезопасную инициализацию локального
        // static. Наш единственный global_init уравновешен cleanup при
        // завершении процесса, не при уничтожении одного из клиентов.
        // Другие потребители curl отвечают за собственные пары init/cleanup.
        struct Runtime
        {
            CURLcode code = curl_global_init(CURL_GLOBAL_DEFAULT);
            ~Runtime() { if (code == CURLE_OK) curl_global_cleanup(); }
        };

        const Runtime& runtime()
        {
            static const Runtime instance;
            return instance;
        }

        struct EasyDeleter { void operator()(CURL* p) const noexcept { curl_easy_cleanup(p); } };
        struct MultiDeleter { void operator()(CURLM* p) const noexcept { curl_multi_cleanup(p); } };
        using Easy = std::unique_ptr<CURL, EasyDeleter>;
        using Multi = std::unique_ptr<CURLM, MultiDeleter>;

        // curl_slist_append при ошибке возвращает nullptr, но прежний
        // список остаётся у владельца. Нельзя сразу присваивать результат
        // head: при OOM потеряем исходный указатель и всю цепочку.
        struct Slist
        {
            curl_slist* head = nullptr;
            Slist() = default;
            Slist(const Slist&) = delete;
            Slist& operator=(const Slist&) = delete;
            ~Slist() { clear(); }
            void clear() noexcept { curl_slist_free_all(head); head = nullptr; }
            void append(const std::string& value)
            {
                auto* next = curl_slist_append(head, value.c_str());
                if (!next) throw std::bad_alloc();
                head = next;
            }
        };

        // Linux eventfd — счётчик событий ядра. Не создаёт очередь
        // объектов при каждом wakeup. Все producers, stop_callbacks и
        // DNS completion записывают сюда; только Multi worker читает.
        // В отличие от вызова Multi API чужими потоками, этот дескриптор
        // никак не зависит от внутреннего состояния CURLM.
        struct Event
        {
            int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
            const int error = fd < 0 ? errno : 0;
            Event() = default;
            Event(const Event&) = delete;
            Event& operator=(const Event&) = delete;
            ~Event() { if (fd >= 0) ::close(fd); }

            static void signal(int descriptor) noexcept
            {
                const std::uint64_t one = 1;
                ssize_t rc;
                do { rc = ::write(descriptor, &one, sizeof(one)); }
                while (rc < 0 && errno == EINTR);
                // EAGAIN означает, что счётчик уже заполнен, поэтому
                // дескриптор всё равно готов к чтению. Иных ошибок при
                // корректном lifetime дескриптора не ожидается.
            }

            void drain() const noexcept
            {
                std::uint64_t value = 0;
                ssize_t rc;
                do { rc = ::read(fd, &value, sizeof(value)); }
                while (rc < 0 && errno == EINTR);
            }
        };

        struct Wake
        {
            int fd;
            void operator()() const noexcept { Event::signal(fd); }
        };

        constexpr char lower(char c) noexcept
        {
            return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
        }

        bool iequal(std::string_view a, std::string_view b) noexcept
        {
            return a.size() == b.size() && std::ranges::equal(a, b,
                [](char x, char y) { return lower(x) == lower(y); });
        }

        // RFC 9110 field-name = token. Список ASCII tchar закрытый,
        // locale-зависимые isalnum здесь применять нельзя.
        bool header_token(std::string_view name) noexcept
        {
            if (name.empty()) return false;
            for (const char c : name)
            {
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') ||
                    std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos)
                    continue;
                return false;
            }
            return true;
        }

        bool field_value(std::string_view value, bool response) noexcept
        {
            for (const unsigned char c : value)
                if ((c < 32 && !(response && c == 9)) || c == 127) return false;
            // В запросах не принимаем неоднозначный leading/trailing OWS.
            return response || value.empty() || (value.front() != ' ' && value.back() != ' ');
        }

        std::string_view trim_ows(std::string_view s) noexcept
        {
            while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
            while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
            return s;
        }

        bool forbidden_header(std::string_view name) noexcept
        {
            // Framing, proxy, upgrade, compression и identity соединения
            // контролируются транспортом. Запрещены дубли всех request
            // headers; response headers, наоборот, сохраняются раздельно.
            constexpr std::string_view names[] = {
                "Host", "Content-Length", "Transfer-Encoding", "Connection",
                "Proxy-Connection", "Proxy-Authorization", "Proxy-Authenticate",
                "TE", "Trailer", "Upgrade", "Expect", "Accept-Encoding",
                "Keep-Alive", "HTTP2-Settings", "Alt-Used", "Early-Data"
            };
            if (name.size() >= 6 && iequal(name.substr(0, 6), "proxy-")) return true;
            return std::ranges::any_of(names, [&](auto n) { return iequal(name, n); });
        }

        bool has_header(const std::vector<Header>& headers, std::string_view name) noexcept
        {
            return std::ranges::any_of(headers, [&](const Header& h) { return iequal(h.name, name); });
        }

        const char* method_name(Method method) noexcept
        {
            switch (method)
            {
                case Method::get: return "GET";
                case Method::head: return "HEAD";
                case Method::post: return "POST";
                case Method::put: return "PUT";
                case Method::patch: return "PATCH";
                case Method::delete_: return "DELETE";
                case Method::options: return "OPTIONS";
            }
            return nullptr;
        }

        bool read_only(Method method) noexcept
        {
            return method == Method::get || method == Method::head;
        }

        bool is_http(const net::Url& url) noexcept
        {
            return url.scheme() == net::Scheme::http || url.scheme() == net::Scheme::https;
        }

        bool redirect_status(int status) noexcept
        {
            return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
        }

        // Проверка сложения до вычисления суммы: не полагаемся на wraparound
        // unsigned. Используется для лимитов и агрегированного admission.
        bool add(std::size_t& total, std::size_t value, std::size_t maximum) noexcept
        {
            if (total > maximum || value > maximum - total) return false;
            total += value;
            return true;
        }

        bool valid_options(const Options& o) noexcept
        {
            constexpr std::size_t MiB = 1024U * 1024U;
            return o.max_requests > 0 && o.max_requests <= 4096 &&
                o.max_active > 0 && o.max_active <= 1024 && o.max_active <= o.max_requests &&
                o.max_dns > 0 && o.max_dns <= 1024 &&
                o.max_request_body <= 64 * MiB && o.max_response_body <= 64 * MiB &&
                o.max_request_header_bytes > 0 && o.max_request_header_bytes <= MiB &&
                o.max_response_header_bytes > 0 && o.max_response_header_bytes <= MiB &&
                o.max_request_headers > 0 && o.max_request_headers <= 1024 &&
                o.max_response_lines > 0 && o.max_response_lines <= 4096 &&
                o.max_admitted_bytes > 0 && o.max_admitted_bytes <= 1024 * MiB &&
                o.max_total_connections > 0 && o.max_total_connections <= 1024 &&
                o.max_host_connections > 0 && o.max_host_connections <= o.max_total_connections &&
                o.max_cached_connections > 0 && o.max_cached_connections <= 1024 &&
                o.max_concurrent_streams > 0 && o.max_concurrent_streams <= 1024 &&
                o.max_idle_seconds > 0 && o.max_idle_seconds <= 86400 &&
                o.max_lifetime_seconds > 0 && o.max_lifetime_seconds <= 86400 &&
                o.connect_timeout > 0ms && o.connect_timeout <= 24h;
        }

        Result<std::size_t> validate(const Request& r, const Options& o)
        {
            if (!method_name(r.method) || (read_only(r.method) && r.body) ||
                (r.redirects != RedirectMode::disabled && r.redirects != RedirectMode::same_origin &&
                 r.redirects != RedirectMode::policy_checked) || r.max_redirects > 16)
                return std::unexpected(make_error_code(Errc::invalid_request));
            if (r.redirects != RedirectMode::disabled &&
                (!read_only(r.method) || !r.headers.empty() || r.body))
                return std::unexpected(make_error_code(Errc::redirect_denied));
            if (r.url.size() > net::max_url_bytes || r.headers.size() > o.max_request_headers ||
                (r.body && r.body->size() > o.max_request_body))
                return std::unexpected(make_error_code(Errc::request_limit));

            std::size_t wire = 0;
            // Бюджет включает capacity переданных строк/вектора, копии
            // request headers в curl_slist и запас под response. Он не
            // претендует на учёт TLS, allocator metadata и CURL buffers.
            std::size_t charge = 0;
            const auto max = o.max_admitted_bytes;
            if (!add(charge, o.max_response_body, max) ||
                !add(charge, o.max_response_header_bytes, max) ||
                !add(charge, (r.max_redirects + 4) * net::max_url_bytes, max) ||
                !add(charge, o.max_response_lines * sizeof(HeaderBlock), max) ||
                r.headers.capacity() > max / sizeof(Header) ||
                !add(charge, r.headers.capacity() * sizeof(Header), max) ||
                (r.body && !add(charge, r.body->capacity(), max)))
                return std::unexpected(make_error_code(Errc::request_limit));

            for (std::size_t i = 0; i < r.headers.size(); ++i)
            {
                const auto& h = r.headers[i];
                // Сначала проверяем длину, чтобы не сканировать заведомо
                // oversized строку, предоставленную producer.
                if (!add(wire, h.name.size(), o.max_request_header_bytes) ||
                    !add(wire, h.value.size(), o.max_request_header_bytes) ||
                    !add(wire, 4, o.max_request_header_bytes) ||
                    !add(charge, h.name.capacity(), max) || !add(charge, h.value.capacity(), max))
                    return std::unexpected(make_error_code(Errc::request_limit));
                if (!header_token(h.name) || !field_value(h.value, false) || forbidden_header(h.name))
                    return std::unexpected(make_error_code(Errc::invalid_header));
                for (std::size_t j = 0; j < i; ++j)
                    if (iequal(h.name, r.headers[j].name))
                        return std::unexpected(make_error_code(Errc::invalid_header));
            }
            if (!add(charge, wire, max)) return std::unexpected(make_error_code(Errc::request_limit));
            return charge;
        }

        // Отдельный mailbox не удерживает весь запрос при физически
        // незавершившемся DNS. Его память ограничена max_dns в Net.
        struct DnsMailbox
        {
            std::mutex mutex;
            std::optional<Result<net::ResolvedEndpoint>> result;
        };

        struct Job;
        using Jobs = std::list<std::unique_ptr<Job>>;

        // Каждый Job остаётся по стабильному адресу, пока зарегистрированы
        // callbacks libcurl. Easy создаётся заново для каждой попытки
        // подключения/redirect: отсутствует наследование опций от прошлого
        // запроса. Connection cache принадлежит Multi и при этом сохраняется.
        struct Job
        {
            Job(Request r, net::Url parsed, Client::Handler completion,
                std::stop_token token_, std::size_t charge_, const Options& opts,
                SSL_CTX* tls_, const std::atomic<bool>& closing_, int fd)
                : url(std::move(parsed)), policy(std::move(r.policy)), deadline(r.deadline),
                  method(r.method), headers(std::move(r.headers)), body(std::move(r.body)),
                  redirects(r.redirects), max_redirects(r.max_redirects), decompress(r.decompress),
                  handler(std::move(completion)), token(token_), charge(charge_), options(opts),
                  tls(tls_), closing(closing_), registration(std::in_place, token, Wake{fd})
            {
                if (redirects != RedirectMode::disabled) visited.push_back(url.text());
            }

            net::Url url;
            const net::EndpointPolicy policy;
            const net::Deadline deadline;
            const Method method;
            const std::vector<Header> headers;
            const std::optional<std::string> body;
            const RedirectMode redirects;
            const std::size_t max_redirects;
            const bool decompress;
            Client::Handler handler;
            const std::stop_token token;
            const std::size_t charge;
            const Options& options;
            SSL_CTX* const tls;
            // В Unix profile каждое Easy имеет собственный свежий socket.
            curl_socket_t local_socket = CURL_SOCKET_BAD;
            const std::atomic<bool>& closing;
            const Clock::time_point accepted_at = Clock::now();
            std::optional<std::stop_callback<Wake>> registration;

            // DNS thread пишет только mailbox под mutex. Остальные поля
            // ниже (кроме mailbox) принадлежат строго Multi worker.
            std::shared_ptr<DnsMailbox> mailbox;
            std::stop_source dns_stop;
            bool resolving = false;
            Clock::time_point dns_started{};
            std::optional<net::ResolvedEndpoint> resolved;
            std::size_t candidate = 0;
            std::chrono::microseconds resolver_elapsed{};

            std::vector<std::string> visited;
            std::size_t hops = 0;
            bool active = false;
            bool attached = false;
            bool ever_started = false;
            bool attempt_started = false;
            std::error_code callback_error;
            Response response;
            std::size_t header_bytes = 0;
            std::size_t header_lines = 0;
            bool header_complete = false;
            bool final_header = false;

            // Порядок объявления важен: Easy уничтожается первым,
            // затем списки, на которые у него заимствованные указатели.
            Slist request_headers;
            Slist connect_to;
            Easy easy;

            void reset_transfer() noexcept
            {
                // Вызывать только после remove_handle. Нет освобождения
                // callback state/slists, пока handle находится в Multi.
                easy.reset();
                local_socket = CURL_SOCKET_BAD;
                request_headers.clear();
                connect_to.clear();
                response = {};
                header_bytes = header_lines = 0;
                header_complete = final_header = attempt_started = false;
                callback_error.clear();
            }

            const net::TcpEndpoint& selected() const noexcept
            {
                return resolved->addresses()[candidate];
            }

            void set_error(std::error_code error) noexcept
            {
                if (!callback_error) callback_error = error;
            }

            // Все C callbacks noexcept: исключения C++ не могут пройти
            // через C ABI. Исключения памяти превращаются в код ошибки.
            static size_t write_body(char* data, size_t size, size_t n, void* opaque) noexcept
            {
                auto& j = *static_cast<Job*>(opaque);
                try
                {
                    if (size != 0 && n > std::numeric_limits<size_t>::max() / size)
                    {
                        j.set_error(make_error_code(Errc::response_body_limit));
                        return CURL_WRITEFUNC_ERROR;
                    }
                    const auto bytes = size * n;
                    if (!j.final_header && bytes != 0)
                    {
                        j.set_error(make_error_code(Errc::malformed_response));
                        return CURL_WRITEFUNC_ERROR;
                    }
                    if (bytes > j.options.max_response_body - j.response.body.size())
                    {
                        j.set_error(make_error_code(Errc::response_body_limit));
                        return CURL_WRITEFUNC_ERROR;
                    }
                    j.response.body.append(data, bytes);
                    return bytes;
                }
                catch (...) { j.set_error(exception_code()); return CURL_WRITEFUNC_ERROR; }
            }

            bool consume_header(std::string_view line)
            {
                // curl поставляет полные строки, включая CRLF; для HTTP/2
                // статус/поля синтезируются libcurl. Строгий профиль без
                // obs-fold и bare LF исключает неоднозначное толкование.
                if (!line.ends_with("\r\n")) return false;
                line.remove_suffix(2);
                if (line.starts_with("HTTP/"))
                {
                    if ((!response.blocks.empty() && !header_complete) || final_header) return false;
                    const auto space = line.find(' ');
                    if (space == std::string_view::npos) return false;
                    const auto version = line.substr(0, space);
                    if (version != "HTTP/1.0" && version != "HTTP/1.1" && version != "HTTP/2") return false;
                    line.remove_prefix(space + 1);
                    if (line.size() < 3 || (line.size() > 3 && line[3] != ' ') || !field_value(line, true)) return false;
                    int status = 0;
                    const auto parsed = std::from_chars(line.data(), line.data() + 3, status);
                    if (parsed.ec != std::errc{} || parsed.ptr != line.data() + 3 ||
                        status < 100 || status > 599 || status == 101) return false;
                    response.blocks.push_back(HeaderBlock{status, {}, {}});
                    header_complete = false;
                    return true;
                }
                if (response.blocks.empty()) return false;
                if (line.empty())
                {
                    if (header_complete) return final_header; // возможный конец trailers
                    header_complete = true;
                    final_header = response.blocks.back().status >= 200;
                    return true;
                }
                const auto colon = line.find(':');
                if (colon == std::string_view::npos) return false;
                const auto name = line.substr(0, colon);
                const auto value = trim_ows(line.substr(colon + 1));
                if (!header_token(name) || !field_value(value, true)) return false;
                if (header_complete && !final_header) return false;
                auto& block = response.blocks.back();
                auto& fields = header_complete ? block.trailers : block.fields;
                fields.push_back({std::string(name), std::string(value)});
                return true;
            }

            static size_t write_header(char* data, size_t size, size_t n, void* opaque) noexcept
            {
                auto& j = *static_cast<Job*>(opaque);
                try
                {
                    if (size != 0 && n > std::numeric_limits<size_t>::max() / size)
                    {
                        j.set_error(make_error_code(Errc::response_header_limit));
                        return CURL_WRITEFUNC_ERROR;
                    }
                    const auto bytes = size * n;
                    if (!add(j.header_bytes, bytes, j.options.max_response_header_bytes) ||
                        !add(j.header_lines, 1, j.options.max_response_lines))
                    {
                        j.set_error(make_error_code(Errc::response_header_limit));
                        return CURL_WRITEFUNC_ERROR;
                    }
                    if (!j.consume_header({data, bytes}))
                    {
                        j.set_error(make_error_code(Errc::malformed_response));
                        return CURL_WRITEFUNC_ERROR;
                    }
                    return bytes;
                }
                catch (...) { j.set_error(exception_code()); return CURL_WRITEFUNC_ERROR; }
            }

            // Проверяем фактический sockaddr перед созданием сокета. Это
            // первая линия защиты: даже ошибка выбора адреса внутри curl
            // не должна привести к TCP connect на запрещённый endpoint.
            static curl_socket_t open_socket(void* opaque, curlsocktype purpose,
                                               struct curl_sockaddr* address) noexcept
            {
                auto& j = *static_cast<Job*>(opaque);
                try
                {
                    if (j.options.local)
                    {
                        if (purpose != CURLSOCKTYPE_IPCXN || !address || address->family != AF_UNIX ||
                            address->socktype != SOCK_STREAM || address->protocol != 0 ||
                            address->addrlen < offsetof(sockaddr_un, sun_path) + j.options.local->path.size() + 1 ||
                            address->addrlen > sizeof(sockaddr_un))
                        { j.set_error(make_error_code(Errc::peer_denied)); return CURL_SOCKET_BAD; }
                        sockaddr_un sa{};
                        std::memcpy(&sa, &address->addr, address->addrlen);
                        if (sa.sun_family != AF_UNIX || std::string_view(sa.sun_path, j.options.local->path.size()) != j.options.local->path ||
                            sa.sun_path[j.options.local->path.size()] != '\0')
                        { j.set_error(make_error_code(Errc::peer_denied)); return CURL_SOCKET_BAD; }
                        j.local_socket = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
                        return j.local_socket;
                    }
                    if (purpose != CURLSOCKTYPE_IPCXN || !address || address->socktype != SOCK_STREAM ||
                        (address->protocol != 0 && address->protocol != IPPROTO_TCP))
                    {
                        j.set_error(make_error_code(Errc::peer_denied));
                        return CURL_SOCKET_BAD;
                    }
                    net::TcpEndpoint peer;
                    if (address->family == AF_INET && address->addrlen >= sizeof(sockaddr_in))
                    {
                        sockaddr_in sa{};
                        std::memcpy(&sa, &address->addr, sizeof(sa));
                        boost::asio::ip::address_v4::bytes_type bytes{};
                        std::memcpy(bytes.data(), &sa.sin_addr, bytes.size());
                        peer = {boost::asio::ip::address_v4(bytes), ntohs(sa.sin_port)};
                    }
                    else if (address->family == AF_INET6 && address->addrlen >= sizeof(sockaddr_in6))
                    {
                        sockaddr_in6 sa{};
                        std::memcpy(&sa, &address->addr, sizeof(sa));
                        boost::asio::ip::address_v6::bytes_type bytes{};
                        std::memcpy(bytes.data(), &sa.sin6_addr, bytes.size());
                        peer = {boost::asio::ip::address_v6(bytes, sa.sin6_scope_id), ntohs(sa.sin6_port)};
                    }
                    else
                    {
                        j.set_error(make_error_code(Errc::peer_denied));
                        return CURL_SOCKET_BAD;
                    }
                    if (peer != j.selected() || !j.resolved->allows_peer(peer))
                    {
                        j.set_error(make_error_code(Errc::peer_denied));
                        return CURL_SOCKET_BAD;
                    }
                    // После успешного возврата сокетом владеет libcurl.
                    // libcurl самостоятельно переведёт его в nonblocking.
                    return ::socket(address->family, address->socktype | SOCK_CLOEXEC, address->protocol);
                }
                catch (...) { j.set_error(exception_code()); return CURL_SOCKET_BAD; }
            }

            static constexpr unsigned host_flags = X509_CHECK_FLAG_NEVER_CHECK_SUBJECT |
                                                      X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS;

            static CURLcode ssl_context(CURL*, void* native, void* opaque) noexcept
            {
                auto& j = *static_cast<Job*>(opaque);
                auto* ctx = static_cast<SSL_CTX*>(native);
                // SSL_CTX принадлежит curl. Передаём ему отдельную ссылку
                // на X509_STORE клиента, а не переиспользуем SSL_CTX Asio.
                // В исходниках curl 8.18 callback выполняется после setup
                // CA store и до SSL_new. Заменяем store целиком, не добавляем
                // случайно системные CA в профиль custom-only.
                auto* trust = SSL_CTX_get_cert_store(j.tls);
                if (!ctx || !trust || SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION) != 1 ||
                    X509_STORE_up_ref(trust) != 1)
                    return CURLE_SSL_CERTPROBLEM;
                SSL_CTX_set_cert_store(ctx, trust);
                if (j.options.tls.identity && !net::copy_tls_identity(ctx, j.tls))
                    return CURLE_SSL_CERTPROBLEM;
                SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, nullptr);
                SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_TICKET);
                SSL_CTX_set_keylog_callback(ctx, nullptr);
                auto* param = SSL_CTX_get0_param(ctx);
                if (!param) return CURLE_SSL_CERTPROBLEM;
                X509_VERIFY_PARAM_set_hostflags(param, host_flags);
                const int result = j.url.literal()
                    ? X509_VERIFY_PARAM_set1_ip_asc(param, j.url.host().c_str())
                    : X509_VERIFY_PARAM_set1_host(param, j.url.host().c_str(), j.url.host().size());
                return result == 1 ? CURLE_OK : CURLE_SSL_CERTPROBLEM;
            }

            bool verify_tls() noexcept
            {
                // PREREQ вызывается после handshake, включая reused TLS
                // connection. Снова проверяем SAN именно текущего URL:
                // даже если transport переиспользовал совместимый сокет,
                // строгая identity текущего запроса остаётся обязательной.
                curl_tlssessioninfo* info = nullptr;
                if (curl_easy_getinfo(easy.get(), CURLINFO_TLS_SSL_PTR, &info) != CURLE_OK ||
                    !info || info->backend != CURLSSLBACKEND_OPENSSL || !info->internals)
                    return false;
                auto* ssl = static_cast<SSL*>(info->internals);
                if (!net::check_tls_peer(ssl) || SSL_version(ssl) < TLS1_2_VERSION) return false;
                auto* cert = SSL_get0_peer_certificate(ssl);
                if (!cert) return false;
                return url.literal()
                    ? X509_check_ip_asc(cert, url.host().c_str(), 0) == 1
                    : X509_check_host(cert, url.host().c_str(), url.host().size(), host_flags, nullptr) == 1;
            }

            static int prereq(void* opaque, char* remote, char*, int port, int) noexcept
            {
                auto& j = *static_cast<Job*>(opaque);
                try
                {
                    if (j.closing.load(std::memory_order_acquire))
                    {
                        j.set_error(ec(std::errc::operation_canceled));
                        return CURL_PREREQFUNC_ABORT;
                    }
                    if (const auto checked = net::check_operation(j.deadline, j.token); !checked)
                    {
                        j.set_error(checked.error());
                        return CURL_PREREQFUNC_ABORT;
                    }
                    // libcurl умеет самостоятельно повторять запрос на
                    // оборванном reused connection и HTTP/2 stream error.
                    // Для исследованного 8.18 повтор возвращается в state_do
                    // и снова вызывает PREREQ. Запрещаем второй допуск даже
                    // GET; решение о повторе принимает приложение.
                    if (j.attempt_started)
                    {
                        j.set_error(make_error_code(Errc::replay_denied));
                        return CURL_PREREQFUNC_ABORT;
                    }
                    if (j.options.local)
                    {
                        const auto checked = net::check_unix_peer(j.local_socket, *j.options.local);
                        if (!checked) { j.set_error(make_error_code(Errc::peer_denied)); return CURL_PREREQFUNC_ABORT; }
                        j.attempt_started = j.ever_started = true;
                        return CURL_PREREQFUNC_OK;
                    }
                    boost::system::error_code error;
                    if (!remote || port <= 0 || port > 65535)
                    {
                        j.set_error(make_error_code(Errc::peer_denied));
                        return CURL_PREREQFUNC_ABORT;
                    }
                    const auto ip = boost::asio::ip::make_address(remote, error);
                    const net::TcpEndpoint peer(ip, static_cast<unsigned short>(port));
                    if (error || peer != j.selected() || !j.resolved->allows_peer(peer))
                    {
                        j.set_error(make_error_code(Errc::peer_denied));
                        return CURL_PREREQFUNC_ABORT;
                    }
                    if (j.url.secure() && !j.verify_tls())
                    {
                        j.set_error(net::make_error_code(net::Errc::tls_peer_unverified));
                        return CURL_PREREQFUNC_ABORT;
                    }
                    j.attempt_started = j.ever_started = true;
                    return CURL_PREREQFUNC_OK;
                }
                catch (...) { j.set_error(exception_code()); return CURL_PREREQFUNC_ABORT; }
            }

            static int progress(void* opaque, curl_off_t, curl_off_t, curl_off_t, curl_off_t) noexcept
            {
                auto& j = *static_cast<Job*>(opaque);
                if (j.closing.load(std::memory_order_acquire))
                {
                    j.set_error(ec(std::errc::operation_canceled));
                    return 1;
                }
                const auto checked = net::check_operation(j.deadline, j.token);
                if (checked) return 0;
                j.set_error(checked.error());
                return 1;
            }
        };

        // Функции setopt имеют C varargs. Обёртка сохраняет точные типы
        // аргументов (long, curl_off_t, указатели, callbacks) и проверяет
        // каждый результат. Не продолжаем частично настроенный запрос.
        template<class T>
        void set(CURL* easy, CURLoption option, T value)
        {
            const auto code = curl_easy_setopt(easy, option, value);
            if (code != CURLE_OK) throw std::system_error(easy_error(code));
        }

        void set_multi(CURLM* multi, CURLMoption option, long value)
        {
            const auto code = curl_multi_setopt(multi, option, value);
            if (code != CURLM_OK) throw std::system_error(multi_error(code));
        }

        // CONNECT_TO не записывает общий DNS override. Указываем только
        // числовой IP из ResolvedEndpoint, включая [] для IPv6. Исходный
        // URL/Host/SNI остаются прежними. Если адресов несколько, следующий
        // пробуем только при ошибке подключения до PREREQ.
        std::string numeric_target(const net::TcpEndpoint& peer)
        {
            const auto ip = peer.address().to_string();
            return "::" + (peer.address().is_v6() ? "[" + ip + "]" : ip) + ":" + std::to_string(peer.port());
        }

        void prepare(Job& j, int features)
        {
            j.easy.reset(curl_easy_init());
            if (!j.easy) throw std::bad_alloc();
            auto* e = j.easy.get();
            const auto remaining = j.deadline.remaining();
            if (remaining <= 0ms) throw std::system_error(ec(std::errc::timed_out));
            // Deadline ограничен Net 24 часами, представим в long даже
            // на 32-bit Linux. Ноль для CURLOPT_TIMEOUT_MS — unlimited,
            // поэтому он никогда не передаётся при истёкшем дедлайне.
            set(e, CURLOPT_TIMEOUT_MS, static_cast<long>(remaining.count()));
            set(e, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(std::min(remaining, j.options.connect_timeout).count()));
            set(e, CURLOPT_NOSIGNAL, 1L);
            set(e, CURLOPT_PROTOCOLS_STR, "http,https");
            set(e, CURLOPT_REDIR_PROTOCOLS_STR, "http,https");
            set(e, CURLOPT_FOLLOWLOCATION, 0L);
            set(e, CURLOPT_PROXY, "");
            set(e, CURLOPT_NOPROXY, "*");
            set(e, CURLOPT_NETRC, static_cast<long>(CURL_NETRC_IGNORED));
            set(e, CURLOPT_HTTPAUTH, static_cast<long>(CURLAUTH_NONE));
            set(e, CURLOPT_UNRESTRICTED_AUTH, 0L);
            set(e, CURLOPT_AUTOREFERER, 0L);
            set(e, CURLOPT_HTTP09_ALLOWED, 0L);
            set(e, CURLOPT_FAILONERROR, 0L);
            set(e, CURLOPT_DNS_CACHE_TIMEOUT, 0L);
            // Fresh Easy: Alt-Svc по умолчанию выключен. Не вызываем
            // ALTSVC_CTRL даже с 0: libcurl 8.10.1 отклоняет это значение.
            // Не устанавливаем ALTSVC filename, не разделяем cache.
            if (features & CURL_VERSION_HSTS) set(e, CURLOPT_HSTS_CTRL, 0L);
            set(e, CURLOPT_PATH_AS_IS, 1L);
            set(e, CURLOPT_URL, j.url.text().c_str());
            set(e, CURLOPT_REQUEST_TARGET, j.url.target().c_str());
            if (j.options.local)
            {
                set(e, CURLOPT_UNIX_SOCKET_PATH, j.options.local->path.c_str());
                // PREREQ получает descriptor из OPENSOCKET. Reuse не
                // вызывает OPENSOCKET; нельзя использовать stale descriptor.
                set(e, CURLOPT_FRESH_CONNECT, 1L);
                set(e, CURLOPT_FORBID_REUSE, 1L);
            }
            else
            {
                j.connect_to.append(numeric_target(j.selected()));
                set(e, CURLOPT_CONNECT_TO, j.connect_to.head);
                set(e, CURLOPT_IPRESOLVE, static_cast<long>(j.selected().address().is_v6() ? CURL_IPRESOLVE_V6 : CURL_IPRESOLVE_V4));
            }
            set(e, CURLOPT_OPENSOCKETFUNCTION, &Job::open_socket);
            set(e, CURLOPT_OPENSOCKETDATA, static_cast<void*>(&j));
            set(e, CURLOPT_PREREQFUNCTION, &Job::prereq);
            set(e, CURLOPT_PREREQDATA, static_cast<void*>(&j));
            set(e, CURLOPT_XFERINFOFUNCTION, &Job::progress);
            set(e, CURLOPT_XFERINFODATA, static_cast<void*>(&j));
            set(e, CURLOPT_NOPROGRESS, 0L);
            set(e, CURLOPT_WRITEFUNCTION, &Job::write_body);
            set(e, CURLOPT_WRITEDATA, static_cast<void*>(&j));
            set(e, CURLOPT_HEADERFUNCTION, &Job::write_header);
            set(e, CURLOPT_HEADERDATA, static_cast<void*>(&j));
            set(e, CURLOPT_PRIVATE, static_cast<void*>(&j));
            set(e, CURLOPT_MAXAGE_CONN, j.options.max_idle_seconds);
            set(e, CURLOPT_MAXLIFETIME_CONN, j.options.max_lifetime_seconds);
            // HTTP/2 в нашем профиле только TLS/ALPN. Не просим
            // PIPEWAIT на plaintext HTTP/1.1: запросы должны открывать
            // свободное TCP соединение, а не ждать занятый h1 сокет.
            const bool h2 = j.url.secure() && j.options.http2 && (features & CURL_VERSION_HTTP2);
            set(e, CURLOPT_HTTP_VERSION, static_cast<long>(h2 ? CURL_HTTP_VERSION_2TLS : CURL_HTTP_VERSION_1_1));
            set(e, CURLOPT_PIPEWAIT, h2 ? 1L : 0L);
            set(e, CURLOPT_SSL_VERIFYPEER, 1L);
            set(e, CURLOPT_SSL_VERIFYHOST, 2L);
            set(e, CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
            set(e, CURLOPT_SSL_SESSIONID_CACHE, 0L);
            set(e, CURLOPT_SSL_OPTIONS, 0L); // в том числе не включаем TLS early data
            set(e, CURLOPT_CAINFO, static_cast<const char*>(nullptr));
            set(e, CURLOPT_CAPATH, static_cast<const char*>(nullptr));
            set(e, CURLOPT_CA_CACHE_TIMEOUT, 0L);
            set(e, CURLOPT_SSL_CTX_FUNCTION, &Job::ssl_context);
            set(e, CURLOPT_SSL_CTX_DATA, static_cast<void*>(&j));
            set(e, CURLOPT_HTTP_CONTENT_DECODING, j.decompress ? 1L : 0L);
            set(e, CURLOPT_HTTP_TRANSFER_DECODING, 1L);
            if (j.decompress) set(e, CURLOPT_ACCEPT_ENCODING, "");

            // CUSTOMREQUEST меняет только строку метода. Сначала выбираем
            // правильное поведение: GET, NOBODY, или POSTFIELDS с явной
            // длиной. Затем при необходимости меняем строку метода.
            if (j.method == Method::head) set(e, CURLOPT_NOBODY, 1L);
            else if (j.method == Method::post || j.method == Method::put || j.method == Method::patch || j.body)
            {
                const char* body = j.body ? j.body->data() : "";
                const auto length = j.body ? j.body->size() : 0;
                set(e, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(length));
                set(e, CURLOPT_POSTFIELDS, body);
                if (j.method != Method::post) set(e, CURLOPT_CUSTOMREQUEST, method_name(j.method));
            }
            else
            {
                set(e, CURLOPT_HTTPGET, 1L);
                if (j.method != Method::get) set(e, CURLOPT_CUSTOMREQUEST, method_name(j.method));
            }
            for (const auto& h : j.headers)
                j.request_headers.append(h.value.empty() ? h.name + ";" : h.name + ": " + h.value);
            // Пустой Header: удаляет внутренний заголовок curl. Header;
            // наоборот отправляет явно пустое поле — различие существенно.
            if (!has_header(j.headers, "Content-Type")) j.request_headers.append("Content-Type:");
            if (!has_header(j.headers, "Accept")) j.request_headers.append("Accept:");
            j.request_headers.append("Expect:");
            set(e, CURLOPT_HTTPHEADER, j.request_headers.head);
        }

        template<class T>
        std::optional<T> info(CURL* e, CURLINFO what) noexcept
        {
            T value{};
            if (curl_easy_getinfo(e, what, &value) != CURLE_OK) return std::nullopt;
            return value;
        }

        std::optional<std::chrono::microseconds> time_info(CURL* e, CURLINFO what) noexcept
        {
            const auto value = info<curl_off_t>(e, what);
            if (!value || *value < 0) return std::nullopt;
            return std::chrono::microseconds(*value);
        }

        TransferMetrics metrics(CURL* e) noexcept
        {
            TransferMetrics m;
            m.connect = time_info(e, CURLINFO_CONNECT_TIME_T);
            m.tls = time_info(e, CURLINFO_APPCONNECT_TIME_T);
            m.first_byte = time_info(e, CURLINFO_STARTTRANSFER_TIME_T);
            m.total = time_info(e, CURLINFO_TOTAL_TIME_T);
            m.uploaded_bytes = info<curl_off_t>(e, CURLINFO_SIZE_UPLOAD_T);
            m.downloaded_bytes = info<curl_off_t>(e, CURLINFO_SIZE_DOWNLOAD_T);
            m.new_connections = info<long>(e, CURLINFO_NUM_CONNECTS);
            m.http_version = info<long>(e, CURLINFO_HTTP_VERSION);
            // На reused connection нулевые connect/appconnect — не
            // измерения новых TCP/TLS handshakes.
            if (!m.new_connections || *m.new_connections == 0) { m.connect.reset(); m.tls.reset(); }
            if (m.tls && m.tls->count() == 0) m.tls.reset();
            return m;
        }

        Result<net::Url> next_url(Job& j)
        {
            const auto& fields = j.response.blocks.back().fields;
            const Header* location = nullptr;
            for (const auto& h : fields)
            {
                if (!iequal(h.name, "Location")) continue;
                if (location) return std::unexpected(make_error_code(Errc::redirect_denied));
                location = &h;
            }
            if (!location || location->value.empty() || location->value.size() > net::max_url_bytes)
                return std::unexpected(make_error_code(Errc::redirect_denied));
            // Не даём URI resolver скрыть запрещённые raw bytes, userinfo,
            // fragment или backslash до последующей строгой валидации Net.
            for (const unsigned char c : location->value)
                if (c < 0x21 || c > 0x7e || c == '\\')
                    return std::unexpected(make_error_code(Errc::redirect_denied));
            const std::string_view reference = location->value;
            if (reference.find('#') != std::string_view::npos)
                return std::unexpected(make_error_code(Errc::redirect_denied));
            // Сначала проверяем absolute URI и network-path reference
            // через Net, до нормализации authority другим парсером.
            const auto colon = reference.find(':');
            const auto delimiter = reference.find_first_of("/?");
            if (colon != std::string_view::npos &&
                (delimiter == std::string_view::npos || colon < delimiter))
                return net::parse_url(reference);
            if (reference.starts_with("//"))
                return net::parse_url(std::string(net::scheme_name(j.url.scheme())) + ":" + location->value);

            // CURLU — штатный URI resolver libcurl. Используем его только
            // для относительного path/query, не для переопределения правил
            // Net. CURLU_DISALLOW_USER запрещает userinfo; CURLU_GET_EMPTY
            // сохраняет пустой query. После разрешения снова вызываем Net.
            using UrlHandle = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>;
            UrlHandle absolute(curl_url(), &curl_url_cleanup);
            if (!absolute) return std::unexpected(ec(std::errc::not_enough_memory));
            if (curl_url_set(absolute.get(), CURLUPART_URL, j.url.text().c_str(),
                    CURLU_DISALLOW_USER) != CURLUE_OK ||
                curl_url_set(absolute.get(), CURLUPART_URL, location->value.c_str(),
                    CURLU_DISALLOW_USER) != CURLUE_OK)
                return std::unexpected(make_error_code(Errc::redirect_denied));
            char* text = nullptr;
            const auto got = curl_url_get(absolute.get(), CURLUPART_URL, &text, CURLU_GET_EMPTY);
            std::unique_ptr<char, decltype(&curl_free)> owned(text, &curl_free);
            if (got != CURLUE_OK || !owned)
                return std::unexpected(make_error_code(Errc::redirect_denied));
            auto parsed = net::parse_url(owned.get());
            if (!parsed) return std::unexpected(parsed.error());
            if (!j.url.same_origin(*parsed))
                return std::unexpected(make_error_code(Errc::redirect_denied));
            return parsed;
        }
    }

    struct Client::Impl
    {
        explicit Impl(Options opts, int feature_bits, std::unique_ptr<boost::asio::ssl::context> context)
            : options(std::move(opts)), features(feature_bits), tls(std::move(context)),
              guard(boost::asio::make_work_guard(dns_context)), multi(curl_multi_init())
        {
        }

        const Options options;
        const int features;
        std::unique_ptr<boost::asio::ssl::context> tls;
        Event event;
        boost::asio::io_context dns_context;
        boost::asio::executor_work_guard<boost::asio::io_context::executor_type> guard;
        std::optional<net::DnsResolver> resolver;
        Multi multi;
        std::mutex mutex; // admission, pending, counters, closed
        std::mutex join_mutex;
        Statistics stats;
        Jobs pending;
        Jobs active; // исключительно Multi owner
        // Release публикует остановку; callback читает acquire. Под
        // admission mutex достаточно relaxed: lock/unlock уже создают
        // happens-before. Все остальные mutable поля Job принадлежат
        // одному потоку и не требуют atomic.
        std::atomic<bool> closed{false};
        std::thread dns_thread;
        std::thread worker;
        // thread_local не требует конкурентного чтения std::thread::id
        // в момент join. Проверка self-join выполняется до join_mutex.
        static thread_local Impl* owner;

        ~Impl()
        {
            stop();
            if (owner == this) std::terminate(); // запрещённое разрушение из callback
            if (worker.joinable()) worker.join();
            guard.reset();
            if (dns_thread.joinable()) dns_thread.join();
        }

        void initialize()
        {
            if (event.fd < 0) throw std::system_error(event.error, std::generic_category());
            if (!multi) throw std::bad_alloc();
            auto dns = net::DnsResolver::create(dns_context.get_executor(), options.max_dns);
            if (!dns) throw std::system_error(dns.error());
            resolver.emplace(std::move(*dns));
            set_multi(multi.get(), CURLMOPT_MAX_TOTAL_CONNECTIONS, options.max_total_connections);
            set_multi(multi.get(), CURLMOPT_MAX_HOST_CONNECTIONS, options.max_host_connections);
            set_multi(multi.get(), CURLMOPT_MAXCONNECTS, options.max_cached_connections);
            set_multi(multi.get(), CURLMOPT_MAX_CONCURRENT_STREAMS, options.max_concurrent_streams);
            set_multi(multi.get(), CURLMOPT_PIPELINING, options.http2 && (features & CURL_VERSION_HTTP2)
                ? static_cast<long>(CURLPIPE_MULTIPLEX) : static_cast<long>(CURLPIPE_NOTHING));
            // Два долгоживущих потока на Client, а не поток на запрос:
            // один обрабатывает DNS executor, другой владеет всем CURLM.
            dns_thread = std::thread([this]
            {
                // Если внешний код Net выбросит исключение из handler,
                // io_context допускает повторный run без restart. Наш DNS
                // handler noexcept; worker всё равно контролирует deadline.
                for (;;)
                {
                    try { dns_context.run(); break; }
                    catch (...) { Event::signal(event.fd); }
                }
            });
            worker = std::thread([this] { run(); });
        }

        void stop() noexcept
        {
            {
                std::lock_guard lock(mutex);
                closed.store(true, std::memory_order_release);
            }
            if (event.fd >= 0) Event::signal(event.fd);
        }

        bool closing()
        {
            return closed.load(std::memory_order_acquire);
        }

        Result<void> reject(std::error_code code, bool limit = false)
        {
            std::lock_guard lock(mutex);
            ++stats.rejected;
            if (limit) ++stats.limit_rejected;
            return std::unexpected(code);
        }

        Result<void> submit(Request r, Handler handler, std::stop_token token)
        {
            try
            {
                if (!handler) return reject(ec(std::errc::invalid_argument));
                const auto control = net::check_operation(r.deadline, token);
                if (!control) return reject(control.error());
                const auto charge = validate(r, options);
                if (!charge) return reject(charge.error(), charge.error() == make_error_code(Errc::request_limit));
                auto url = net::parse_url(r.url);
                if (!url) return reject(url.error());
                if (!is_http(*url)) return reject(net::make_error_code(net::Errc::unsupported_scheme));
                if (options.local)
                {
                    if (auto allowed = net::check_unix_url(*url, net::Scheme::http); !allowed) return reject(allowed.error());
                    if (r.redirects != RedirectMode::disabled) return reject(make_error_code(Errc::redirect_denied));
                }
                else
                {
                    if (const auto allowed = r.policy.check_url(*url); !allowed) return reject(allowed.error());
                    if (const auto allowed = net::check_tls_origin(options.tls, *url); !allowed) return reject(allowed.error());
                    if (options.tls.identity && r.redirects != RedirectMode::disabled) return reject(make_error_code(Errc::redirect_denied));
                }
                {
                    std::lock_guard lock(mutex);
                    if (closed.load(std::memory_order_relaxed)) { ++stats.rejected; return std::unexpected(make_error_code(Errc::client_closed)); }
                    if (const auto checked = net::check_operation(r.deadline, token); !checked)
                    { ++stats.rejected; return std::unexpected(checked.error()); }
                    if (stats.pending + stats.active >= options.max_requests ||
                        *charge > options.max_admitted_bytes - stats.reserved_bytes)
                    {
                        ++stats.rejected;
                        ++stats.limit_rejected;
                        return std::unexpected(ec(std::errc::no_buffer_space));
                    }
                    // Резервируем admission под mutex до публикации Job.
                    // Если выделение памяти не удалось, счётчики не меняем.
                    auto job = std::make_unique<Job>(std::move(r), std::move(*url),
                        std::move(handler), token, *charge, options, tls->native_handle(), closed, event.fd);
                    pending.push_back(std::move(job));
                    ++stats.accepted;
                    ++stats.pending;
                    stats.reserved_bytes += *charge;
                }
                Event::signal(event.fd);
                return {};
            }
            catch (...) { return reject(exception_code()); }
        }

        // Отмена и дедлайн наблюдаются единственным owner. При одновременном
        // наблюдении остановки/тайм-аута отдаём отмену, как в Net.
        static std::error_code control(const Job& j, bool stop_requested) noexcept
        {
            if (stop_requested) return ec(std::errc::operation_canceled);
            const auto result = net::check_operation(j.deadline, j.token);
            return result ? std::error_code{} : result.error();
        }

        void detach(Job& j) noexcept
        {
            if (!j.attached) return;
            // remove_handle должен быть вызван строго один раз для каждого
            // успешного add_handle. При нарушении инварианта невозможно
            // безопасно продолжать и освободить указатели callbacks.
            if (curl_multi_remove_handle(multi.get(), j.easy.get()) != CURLM_OK) std::terminate();
            j.attached = false;
        }

        Failure failure(const Job& j, std::error_code error, std::optional<CURLcode> curl = {},
                        std::optional<CURLMcode> mc = {}) const noexcept
        {
            Failure result;
            result.code = error;
            result.delivery = j.ever_started ? Delivery::possibly_sent : Delivery::not_sent;
            result.redirects_followed = j.hops;
            if (curl && *curl != CURLE_OK) result.curl_code = static_cast<int>(*curl);
            else if (error.category() == easy_error(CURLE_OK).category()) result.curl_code = error.value();
            if (mc && *mc != CURLM_OK) result.multi_code = static_cast<int>(*mc);
            else if (error.category() == multi_error(CURLM_OK).category()) result.multi_code = error.value();
            if (j.easy)
            {
                const auto value = info<long>(j.easy.get(), CURLINFO_OS_ERRNO);
                if (value && *value > 0 && *value <= std::numeric_limits<int>::max())
                    result.os_errno = static_cast<int>(*value);
            }
            return result;
        }

        void finish(Jobs& list, Jobs::iterator it, Outcome result) noexcept
        {
            auto j = std::move(*it);
            list.erase(it);
            detach(*j);
            j->dns_stop.request_stop();
            j->registration.reset();
            // Отсоединяем и очищаем curl до callback. DNS владеет только
            // своим mailbox, а не Job и не буферами HTTP запроса.
            j->reset_transfer();
            {
                std::lock_guard lock(mutex);
                if (j->active) --stats.active;
                else --stats.pending;
                stats.reserved_bytes -= j->charge;
                ++stats.completed;
                if (result) ++stats.succeeded;
                else if (result.error().code == ec(std::errc::operation_canceled)) ++stats.canceled;
                else if (result.error().code == ec(std::errc::timed_out)) ++stats.timed_out;
                else ++stats.failed;
                if (!result)
                {
                    const auto& error = result.error();
                    if (error.code == make_error_code(Errc::response_body_limit) ||
                        error.code == make_error_code(Errc::response_header_limit) ||
                        error.code == ec(std::errc::no_buffer_space)) ++stats.limit_failed;
                    if (error.code.category() == easy_error(CURLE_OK).category() ||
                        error.code.category() == multi_error(CURLM_OK).category()) ++stats.transport_failed;
                }
            }
            auto completion = std::move(j->handler);
            // Не удерживаем mutex и admission во время чужого кода.
            // Callback вправе повторно submit. Исключение из handler не
            // должно остановить transport и сорвать completion других jobs.
            j.reset();
            try { completion(std::move(result)); }
            catch (...) { std::lock_guard lock(mutex); ++stats.callback_exceptions; }
        }

        void fail(Jobs& list, Jobs::iterator it, std::error_code error,
                  std::optional<CURLcode> curl = {}, std::optional<CURLMcode> mc = {}) noexcept
        {
            auto result = failure(**it, error, curl, mc);
            finish(list, it, std::unexpected(result));
        }

        void collect()
        {
            Jobs canceled;
            {
                std::lock_guard lock(mutex);
                // Просроченный запрос в pending не должен ждать освобождения
                // активного слота. Перемещаем list nodes через splice без OOM.
                for (auto it = pending.begin(); it != pending.end();)
                {
                    auto current = it++;
                    if (control(**current, closed.load(std::memory_order_relaxed))) canceled.splice(canceled.end(), pending, current);
                }
                while (!closed.load(std::memory_order_relaxed) && stats.active < options.max_active && !pending.empty())
                {
                    auto it = pending.begin();
                    (*it)->active = true;
                    active.splice(active.end(), pending, it);
                    --stats.pending;
                    ++stats.active;
                }
            }
            while (!canceled.empty())
            {
                const auto it = canceled.begin();
                fail(canceled, it, control(**it, closing()));
            }
        }

        void start_dns(const std::unique_ptr<Job>& j)
        {
            j->dns_started = Clock::now();
            j->mailbox = std::make_shared<DnsMailbox>();
            j->resolving = true;
            const auto admitted = resolver->async_resolve(j->url, j->policy, j->deadline,
                j->dns_stop.get_token(), [mailbox = j->mailbox, fd = event.fd]
                (Result<net::ResolvedEndpoint> result) noexcept
                {
                    {
                        std::lock_guard lock(mailbox->mutex);
                        mailbox->result.emplace(std::move(result));
                    }
                    // fd гарантированно жив до join DNS thread.
                    Event::signal(fd);
                });
            if (!admitted) throw std::system_error(admitted.error());
        }

        void attach(Job& j)
        {
            prepare(j, features);
            const auto mc = curl_multi_add_handle(multi.get(), j.easy.get());
            if (mc != CURLM_OK) throw std::system_error(multi_error(mc));
            j.attached = true;
        }

        void service_active()
        {
            for (auto it = active.begin(); it != active.end();)
            {
                auto current = it++;
                auto& j = **current;
                if (auto error = control(j, closing()); error)
                { fail(active, current, error); continue; }
                if (j.attached) continue;
                try
                {
                    if (!j.options.local && !j.resolving && !j.resolved) start_dns(*current);
                    if (j.resolving)
                    {
                        std::optional<Result<net::ResolvedEndpoint>> result;
                        {
                            std::lock_guard lock(j.mailbox->mutex);
                            if (j.mailbox->result) result = std::move(j.mailbox->result);
                            j.mailbox->result.reset();
                        }
                        if (!result) continue;
                        j.mailbox.reset();
                        j.resolving = false;
                        j.resolver_elapsed += std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - j.dns_started);
                        if (!*result) { fail(active, current, result->error()); continue; }
                        j.resolved.emplace(std::move(**result));
                        j.candidate = 0;
                    }
                    if (const auto error = control(j, closing()); error) { fail(active, current, error); continue; }
                    attach(j);
                }
                catch (...) { fail(active, current, exception_code()); }
            }
        }

        void handle_done(Jobs::iterator it, CURLcode code)
        {
            auto& j = **it;
            if (const auto error = control(j, closing()); error)
            { fail(active, it, error, code); return; }
            if (j.callback_error) { fail(active, it, j.callback_error, code); return; }
            if (code != CURLE_OK)
            {
                // Только fallback подключения до разрешения отправки
                // запроса. Не выполняем повтор POST после send/receive.
                // Абсолютный deadline общий для всех адресов.
                if (!j.options.local && !j.attempt_started && (code == CURLE_COULDNT_CONNECT || code == CURLE_OPERATION_TIMEDOUT) &&
                    j.candidate + 1 < j.resolved->addresses().size() && !j.deadline.expired())
                {
                    detach(j);
                    j.reset_transfer();
                    ++j.candidate;
                    return;
                }
                fail(active, it, code == CURLE_OPERATION_TIMEDOUT ? ec(std::errc::timed_out) : easy_error(code), code);
                return;
            }
            const auto status = info<long>(j.easy.get(), CURLINFO_RESPONSE_CODE);
            if (!j.final_header || !j.header_complete || !status || j.response.blocks.empty() ||
                *status != j.response.blocks.back().status || !j.attempt_started)
            { fail(active, it, make_error_code(Errc::malformed_response)); return; }
            j.response.status = static_cast<int>(*status);
            if (j.redirects != RedirectMode::disabled && redirect_status(j.response.status))
            {
                if (j.hops >= j.max_redirects) { fail(active, it, make_error_code(Errc::redirect_limit)); return; }
                auto next = next_url(j);
                if (!next) { fail(active, it, next.error()); return; }
                if (!is_http(*next) || (j.url.secure() && !next->secure()) ||
                    (j.redirects == RedirectMode::same_origin && !j.url.same_origin(*next)))
                { fail(active, it, make_error_code(Errc::redirect_denied)); return; }
                if (const auto policy = j.policy.check_url(*next); !policy)
                { fail(active, it, policy.error()); return; }
                if (std::ranges::find(j.visited, next->text()) != j.visited.end())
                { fail(active, it, make_error_code(Errc::redirect_loop)); return; }
                j.visited.push_back(next->text());
                detach(j);
                j.reset_transfer();
                j.url = std::move(*next);
                ++j.hops;
                j.resolved.reset();
                j.dns_stop = std::stop_source{};
                return; // новый DNS, тот же admission и абсолютный deadline
            }
            j.response.transfer = metrics(j.easy.get());
            j.response.redirects_followed = j.hops;
            j.response.elapsed = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - j.accepted_at);
            j.response.resolver_elapsed = j.resolver_elapsed;
            finish(active, it, std::move(j.response));
        }

        void messages()
        {
            int left = 0;
            while (auto* message = curl_multi_info_read(multi.get(), &left))
            {
                if (message->msg != CURLMSG_DONE) continue;
                // CURLMsg и его поля недействительны после remove_handle.
                // Копируем значения до detach/finish.
                auto* easy = message->easy_handle;
                const auto result = message->data.result;
                auto it = std::ranges::find_if(active, [easy](const auto& j) { return j->easy.get() == easy; });
                if (it == active.end()) throw std::system_error(ec(std::errc::state_not_recoverable));
                try { handle_done(it, result); }
                catch (...) { fail(active, it, exception_code(), result); }
            }
        }

        bool immediate() const noexcept
        {
            // Новый redirect/fallback требует следующей итерации без poll.
            // Job, ожидающий DNS, напротив не создаёт busy loop: ждём eventfd.
            return std::ranges::any_of(active, [](const auto& j) { return !j->attached && !j->resolving; });
        }

        int poll_timeout()
        {
            // Ближайший дедлайн учитывает pending и active. Multi poll
            // также сам сокращает timeout до ближайшего curl timer.
            auto timeout = 24h / 1ms;
            for (const auto& j : active) timeout = std::min(timeout, j->deadline.remaining().count());
            {
                std::lock_guard lock(mutex);
                if (closed.load(std::memory_order_relaxed) || (!pending.empty() && stats.active < options.max_active)) return 0;
                for (const auto& j : pending) timeout = std::min(timeout, j->deadline.remaining().count());
            }
            return static_cast<int>(timeout);
        }

        void drain_failure(std::error_code error) noexcept
        {
            Jobs queued;
            {
                std::lock_guard lock(mutex);
                closed.store(true, std::memory_order_release);
                queued.splice(queued.end(), pending);
            }
            while (!queued.empty()) fail(queued, queued.begin(), error);
            while (!active.empty()) fail(active, active.begin(), error);
        }

        void run() noexcept
        {
            owner = this;
            try
            {
                for (;;)
                {
                    // Сначала очищаем старый wakeup, затем читаем очередь.
                    // События после drain остаются видимыми следующему poll.
                    event.drain();
                    collect();
                    service_active();
                    if (closing())
                    {
                        drain_failure(ec(std::errc::operation_canceled));
                        break;
                    }
                    int running = 0;
                    const auto mc = curl_multi_perform(multi.get(), &running);
                    if (mc != CURLM_OK) throw std::system_error(multi_error(mc));
                    messages();
                    if (immediate()) continue;
                    curl_waitfd wake{event.fd, CURL_WAIT_POLLIN, 0};
                    const auto poll = curl_multi_poll(multi.get(), &wake, 1, poll_timeout(), nullptr);
                    if (poll != CURLM_OK) throw std::system_error(multi_error(poll));
                }
            }
            catch (...) { drain_failure(exception_code()); }
            // Все Easy уже отсоединены. Закрываем cached sockets именно
            // при shutdown, а не когда пользователь позже уничтожит Client.
            multi.reset();
            owner = nullptr;
        }
    };

    thread_local Client::Impl* Client::Impl::owner = nullptr;

    Client::Client(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
    Client::~Client() = default;

    Result<std::unique_ptr<Client>> Client::create(Options options)
    {
        try
        {
            if (!valid_options(options) || (options.local && (!net::valid_unix_path(options.local->path) || options.tls.identity)))
                return std::unexpected(ec(std::errc::invalid_argument));
            const auto& global = runtime();
            if (global.code != CURLE_OK) return std::unexpected(easy_error(global.code));
            const auto* version = curl_version_info(CURLVERSION_NOW);
            if (!version || version->version_num < 0x080a00 || !(version->features & CURL_VERSION_THREADSAFE) ||
                !version->ssl_version || !std::string_view(version->ssl_version).starts_with("OpenSSL/3."))
                return std::unexpected(make_error_code(Errc::unsupported_runtime));
            if (options.local && !(version->features & CURL_VERSION_UNIX_SOCKETS))
                return std::unexpected(make_error_code(Errc::unsupported_runtime));
            // Неизменяемый context владеет trust store и mTLS identity.
            // Curl получает отдельный SSL_CTX с копией этих настроек.
            auto context = net::create_client_tls_context(options.tls);
            if (!context) return std::unexpected(context.error());
            auto impl = std::make_unique<Impl>(std::move(options), version->features, std::move(*context));
            impl->initialize();
            return std::unique_ptr<Client>(new Client(std::move(impl)));
        }
        catch (...) { return std::unexpected(exception_code()); }
    }

    Result<void> Client::async_request(Request request, Handler handler, std::stop_token stop)
    {
        return impl_->submit(std::move(request), std::move(handler), stop);
    }

    Statistics Client::statistics() const
    {
        std::lock_guard lock(impl_->mutex);
        return impl_->stats;
    }

    void Client::request_stop() noexcept { impl_->stop(); }

    Result<void> Client::shutdown()
    {
        impl_->stop();
        if (Impl::owner == impl_.get()) return std::unexpected(ec(std::errc::resource_deadlock_would_occur));
        try
        {
            // Несколько внешних callers shutdown сериализуются. Не
            // удерживаем admission mutex во время join: worker завершает
            // операции и callbacks, которым этот mutex может требоваться.
            std::lock_guard lock(impl_->join_mutex);
            if (impl_->worker.joinable()) impl_->worker.join();
            impl_->guard.reset();
            if (impl_->dns_thread.joinable()) impl_->dns_thread.join();
            return {};
        }
        catch (...) { return std::unexpected(exception_code()); }
    }
}
