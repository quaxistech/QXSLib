#include "internal.hpp"
#include <limits>
#include <algorithm>
#include <array>
#include <limits>

namespace qxs::server::detail
{
    // Вызывается только из catch. Нативные коды Boost.System не теряются;
    // bad_alloc классифицируется отдельно от ошибки приложения.
    std::error_code exception_code() noexcept
    {
        try { throw; }
        catch (const std::bad_alloc&) { return ec(std::errc::not_enough_memory); }
        catch (const boost::system::system_error& e) { return native(e.code()); }
        catch (const std::system_error& e) { return e.code(); }
        catch (...) { return make_error_code(Errc::handler_failed); }
    }
    namespace
    {
        constexpr unsigned char lower(unsigned char c) noexcept
        {
            return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
        }
        constexpr bool alnum(unsigned char c) noexcept
        {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        }
        constexpr bool hex(unsigned char c) noexcept
        {
            return (c >= '0' && c <= '9') || (lower(c) >= 'a' && lower(c) <= 'f');
        }
        constexpr bool digit(unsigned char c) noexcept { return c >= '0' && c <= '9'; }
    }
    bool equal_ascii(std::string_view a, std::string_view b) noexcept
    {
        return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
            [](char x, char y) { return lower(static_cast<unsigned char>(x)) == lower(static_cast<unsigned char>(y)); });
    }
    bool token(std::string_view value) noexcept
    {
        constexpr std::string_view specials = "!#$%&'*+-.^_`|~";
        return !value.empty() && std::all_of(value.begin(), value.end(), [&](char c)
            { return alnum(static_cast<unsigned char>(c)) || specials.find(c) != std::string_view::npos; });
    }
    bool header_value(std::string_view value) noexcept
    {
        // Строгий ASCII профиль: даже HTAB внутри значения не принимаем.
        // CR/LF/NUL не могут превратиться в новые заголовки.
        return std::all_of(value.begin(), value.end(), [](char c)
        { const auto u = static_cast<unsigned char>(c); return u >= 32 && u <= 126; });
    }
    bool valid_host(std::string_view value) noexcept
    {
        // Проверяем форму authority, а не DNS и не право доступа.
        // Для защиты от DNS rebinding приложение задаёт allowed_hosts.
        if (value.empty() || value.size() > 255) return false;
        std::string_view host, port;
        bool explicit_port = false;
        if (value.front() == '[')
        {
            const auto end = value.find(']');
            if (end == std::string_view::npos || end == 1) return false;
            host = value.substr(1, end - 1);
            if (host.find(':') == std::string_view::npos ||
                !std::all_of(host.begin(), host.end(), [](char c) { return hex(static_cast<unsigned char>(c)) || c == ':' || c == '.'; })) return false;
            // Это синтаксический разбор IP, а не DNS lookup.
            try
            {
                Error error;
                static_cast<void>(asio::ip::make_address_v6(host, error));
                if (error) return false;
            }
            catch (...) { return false; }
            if (end + 1 != value.size())
            {
                if (value[end + 1] != ':') return false;
                explicit_port = true; port = value.substr(end + 2);
            }
        }
        else
        {
            const auto colon = value.find(':');
            host = value.substr(0, colon);
            if (host.empty() || !std::all_of(host.begin(), host.end(), [](char c)
                { return alnum(static_cast<unsigned char>(c)) || c == '.' || c == '-'; })) return false;
            // Не принимаем пустые DNS labels или дефис на границе label.
            auto labels = host;
            for (;;)
            {
                const auto dot = labels.find('.');
                const auto label = labels.substr(0, dot);
                if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') return false;
                if (dot == std::string_view::npos) break;
                labels.remove_prefix(dot + 1);
            }
            if (colon != std::string_view::npos) { explicit_port = true; port = value.substr(colon + 1); }
        }
        if (!explicit_port) return true;
        if (port.empty() || port.size() > 5) return false;
        unsigned number = 0;
        for (char c : port)
        {
            if (!digit(static_cast<unsigned char>(c))) return false;
            number = number * 10U + static_cast<unsigned>(c - '0');
        }
        return number > 0 && number <= 65535;
    }
    bool valid_target(std::string_view value) noexcept
    {
        // Не нормализуем path/query: приложение может проверять подпись.
        // Запрещены absolute-form, authority-form, fragment и backslash.
        if (value.empty() || value.front() != '/' || value.starts_with("//") || value.size() > 8192) return false;
        for (std::size_t i = 0; i < value.size(); ++i)
        {
            const auto c = static_cast<unsigned char>(value[i]);
            if (c < 33 || c > 126 || c == '#' || c == '\\') return false;
            if (c == '%')
            {
                if (value.size() - i < 3 || !hex(static_cast<unsigned char>(value[i+1])) || !hex(static_cast<unsigned char>(value[i+2]))) return false;
                i += 2;
            }
        }
        return true;
    }
    bool utf8(std::string_view value) noexcept
    {
        // RFC 3629: исключаем overlong, surrogates, кодовые точки > U+10FFFF.
        // Beast валидирует входящие text messages; исходящие проверяем до admission.
        for (std::size_t i = 0; i < value.size();)
        {
            auto c = static_cast<unsigned char>(value[i++]);
            if (c <= 0x7f) continue;
            unsigned remaining = 0;
            unsigned char lo = 0x80, hi = 0xbf;
            if (c >= 0xc2 && c <= 0xdf) remaining = 1;
            else if (c >= 0xe0 && c <= 0xef)
            {
                remaining = 2;
                if (c == 0xe0) lo = 0xa0;
                if (c == 0xed) hi = 0x9f;
            }
            else if (c >= 0xf0 && c <= 0xf4)
            {
                remaining = 3;
                if (c == 0xf0) lo = 0x90;
                if (c == 0xf4) hi = 0x8f;
            }
            else return false;
            if (value.size() - i < remaining) return false;
            while (remaining-- != 0)
            {
                c = static_cast<unsigned char>(value[i++]);
                if (c < lo || c > hi) return false;
                lo = 0x80; hi = 0xbf;
            }
        }
        return true;
    }
    bool offered_protocol(std::string_view list, std::string_view selected) noexcept
    {
        // Все элементы должны быть непустыми token, сравнение case-sensitive.
        bool found = selected.empty();
        if (list.empty()) return found;
        for (;;)
        {
            auto comma = list.find(',');
            auto part = list.substr(0, comma);
            while (!part.empty() && part.front() == ' ') part.remove_prefix(1);
            while (!part.empty() && part.back() == ' ') part.remove_suffix(1);
            if (!token(part)) return false;
            if (part == selected) found = true;
            if (comma == std::string_view::npos) return found;
            list.remove_prefix(comma + 1);
        }
    }
    Result<void> validate_options(const Options& o)
    {
        constexpr std::size_t mib = 1024 * 1024;
        auto valid_time = [](std::chrono::milliseconds x)
        { return x >= std::chrono::milliseconds(1) && x <= std::chrono::hours(24); };
        if (o.max_connections == 0 || o.max_connections > 1024 ||
            o.max_connections_per_ip == 0 || o.max_connections_per_ip > 1024 ||
            o.backlog < 1 || o.backlog > 4096 || o.max_header_bytes < 1024 || o.max_header_bytes > 64*1024 ||
            o.max_header_fields == 0 || o.max_header_fields > 256 ||
            o.max_request_bytes == 0 || o.max_request_bytes > 32*mib ||
            o.max_response_bytes == 0 || o.max_response_bytes > 32*mib ||
            o.max_requests_per_connection == 0 || o.max_requests_per_connection > 100000 ||
            o.max_message_bytes == 0 || o.max_message_bytes > 32*mib ||
            o.max_queue_bytes == 0 || o.max_queue_bytes > 64*mib ||
            o.max_queue_messages == 0 || o.max_queue_messages > 4096 ||
            o.max_buffer_budget == 0 || o.max_buffer_budget > 16ULL*1024*mib ||
            !valid_time(o.handshake_timeout) || !valid_time(o.read_timeout) ||
            !valid_time(o.application_timeout) || !valid_time(o.write_timeout) ||
            !valid_time(o.idle_timeout) || !valid_time(o.close_timeout) || !valid_time(o.shutdown_timeout) ||
            o.allowed_hosts.size() > 128 || o.address.size() > 128 || o.address.find('\0') != std::string::npos ||
            (!o.unix_path.empty() && (o.tls || o.port != 0)))
            return std::unexpected(ec(std::errc::invalid_argument));
        if ((o.unix_recover_stale && o.unix_path.empty()) || (!o.unix_group && !o.unix_allowed_uids.empty()) ||
            (o.unix_group && (o.unix_path.empty() || o.unix_allowed_uids.empty() || o.unix_allowed_uids.size() > 1024 ||
                *o.unix_group == std::numeric_limits<std::uint32_t>::max())))
            return std::unexpected(ec(std::errc::invalid_argument));
        for (const auto uid : o.unix_allowed_uids)
            if (uid == std::numeric_limits<std::uint32_t>::max()) return std::unexpected(ec(std::errc::invalid_argument));
        for (const auto& host : o.allowed_hosts)
            if (!valid_host(host)) return std::unexpected(ec(std::errc::invalid_argument));
        // Все слагаемые ограничены выше, поэтому uint64_t не переполняется.
        // Учитываем одновременное существование parser/body, callback copy,
        // response, WS buffer/message copy и очереди. Это расчётный бюджет,
        // не учёт аллокатора, памяти приложения или буферов ядра/TLS.
        const std::uint64_t per = 2ULL*o.max_request_bytes + 2ULL*o.max_response_bytes +
            2ULL*o.max_message_bytes + o.max_queue_bytes + 4ULL*o.max_header_bytes + 8192ULL;
        if (per * o.max_connections > o.max_buffer_budget)
            return std::unexpected(make_error_code(Errc::resource_limit));
        return {};
    }
    Result<void> validate_response(const Response& r, const Options& o) noexcept
    {
        constexpr std::array<std::string_view, 11> reserved{
            "content-length", "transfer-encoding", "connection", "upgrade", "trailer",
            "keep-alive", "proxy-connection", "proxy-authenticate", "proxy-authorization",
            "te", "sec-websocket-accept"};
        if (r.status < 200 || r.status > 599 || r.body.size() > o.max_response_bytes ||
            ((r.status == 204 || r.status == 205 || r.status == 304) && !r.body.empty()) ||
            r.headers.size() > o.max_header_fields)
            return std::unexpected(make_error_code(Errc::invalid_response));
        // Резервируем место для status line и управляемых transport fields.
        std::size_t bytes = 128;
        for (const auto& h : r.headers)
        {
            if (!token(h.name) || !header_value(h.value) || h.name.size() > o.max_header_bytes ||
                h.value.size() > o.max_header_bytes ||
                std::any_of(reserved.begin(), reserved.end(), [&](auto name){ return equal_ascii(h.name,name); }))
                return std::unexpected(make_error_code(Errc::invalid_response));
            const auto n = h.name.size() + h.value.size() + 4;
            if (n > o.max_header_bytes - bytes) return std::unexpected(make_error_code(Errc::invalid_response));
            bytes += n;
        }
        return {};
    }
}
