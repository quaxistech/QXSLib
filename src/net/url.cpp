#include <qxs/net/url.hpp>
#include <qxs/net/error.hpp>

#include <boost/url.hpp>

#include <charconv>
#include <utility>

namespace qxs::net
{
    namespace
    {
        constexpr bool letter(char c) noexcept
        {
            return
                (c >= 'a' && c <= 'z') ||
                (c >= 'A' && c <= 'Z');
        }

        constexpr bool digit(char c) noexcept
        {
            return c >= '0' && c <= '9';
        }

        // ====================================================
        // Проверка DNS-имени.
        //
        // Синтаксис URI разбирает Boost.URL.
        //
        // Здесь реализуем только политику DNS-имён,
        // более строгую, чем общее понятие reg-name
        // из RFC 3986.
        // ====================================================

        bool dns_name(std::string_view name) noexcept
        {
            if (name.empty() ||
                name.size() > 253 ||
                name.back() == '.')
            {
                return false;
            }

            std::size_t begin = 0;

            while (begin < name.size())
            {
                auto end = name.find('.', begin);

                if (end == std::string_view::npos)
                {
                    end = name.size();
                }

                const auto label =
                    name.substr(begin, end - begin);

                if (label.empty() ||
                    label.size() > 63 ||
                    label.front() == '-' ||
                    label.back() == '-')
                {
                    return false;
                }

                for (const char c : label)
                {
                    if (!letter(c) &&
                        !digit(c) &&
                        c != '-')
                    {
                        return false;
                    }
                }

                // Последняя DNS-метка начинается с буквы.
                //
                // Тем самым исключаем альтернативные
                // числовые формы IPv4:
                //
                // 127.1
                // 0177.0.0.1
                // 2130706433
                // 0x7f000001
                //
                // Разные библиотеки могут интерпретировать
                // такие адреса по-разному.
                if (end == name.size())
                {
                    return letter(label.front());
                }

                begin = end + 1;
            }

            return false;
        }

        // DNS и scheme не чувствительны к регистру ASCII.
        //
        // Не используем locale-dependent преобразования.
        std::string lower_ascii(std::string_view text)
        {
            std::string result(text);

            for (auto& c : result)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c = static_cast<char>(
                        c - 'A' + 'a'
                    );
                }
            }

            return result;
        }

        // У Boost есть собственные string_view
        // и pct_string_view.
        //
        // data()/size() дают исходные,
        // а не декодированные байты.
        template <class View>
        std::string_view raw(const View& view) noexcept
        {
            return {view.data(), view.size()};
        }
    }

    std::string_view scheme_name(Scheme scheme) noexcept
    {
        switch (scheme)
        {
            case Scheme::http:  return "http";
            case Scheme::https: return "https";
            case Scheme::ws:    return "ws";
            case Scheme::wss:   return "wss";
        }

        return {};
    }

    std::uint16_t default_port(Scheme scheme) noexcept
    {
        switch (scheme)
        {
            case Scheme::http:
            case Scheme::ws:
                return 80;

            case Scheme::https:
            case Scheme::wss:
                return 443;
        }

        return 0;
    }

    bool Url::secure() const noexcept
    {
        return
            scheme_ == Scheme::https ||
            scheme_ == Scheme::wss;
    }

    bool Url::same_origin(const Url& other) const noexcept
    {
        // Origin — комбинация scheme, host и effective port.
        //
        // Path и query не определяют origin.
        return
            scheme_ == other.scheme_ &&
            port_ == other.port_ &&
            host_ == other.host_;
    }

    std::string Url::authority() const
    {
        // IPv6 в URI/Host header обязательно заключается
        // в квадратные скобки.
        //
        // Для DNS, OpenSSL и сравнения IP адрес хранится
        // без скобок.
        std::string result;

        if (literal_ && literal_->is_v6())
        {
            result = "[" + host_ + "]";
        }
        else
        {
            result = host_;
        }

        // Стандартный порт можно не указывать
        // в каноническом представлении authority.
        if (port_ != default_port(scheme_))
        {
            result += ':';

            result += std::to_string(port_);
        }

        return result;
    }

    Result<Url> parse_url(std::string_view input)
    {
        if (input.size() > max_url_bytes)
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::message_size
                )
            );
        }

        if (input.empty())
        {
            return std::unexpected(
                make_error_code(Errc::invalid_url)
            );
        }

        // ====================================================
        // Предварительная проверка исходных байтов.
        //
        // Не допускаем пробелы, управляющие символы,
        // raw Unicode, NUL и обратную косую черту.
        //
        // Unicode-домены должны быть предварительно
        // представлены в ASCII A-label форме.
        //
        // Unicode path/query должны быть percent-encoded.
        // ====================================================

        for (const unsigned char c : input)
        {
            if (c < 0x21U ||
                c > 0x7eU ||
                c == '\\')
            {
                return std::unexpected(
                    make_error_code(Errc::invalid_url)
                );
            }
        }

        // ====================================================
        // Готовый RFC URI parser из Boost.URL.
        //
        // parse_uri возвращает boost::system::result<url_view>.
        //
        // Мы не реализуем собственную грамматику URI
        // и собственный percent-decoder.
        // ====================================================

        const auto parsed =
            boost::urls::parse_uri(
                {input.data(), input.size()}
            );

        if (!parsed)
        {
            return std::unexpected(
                make_error_code(Errc::invalid_url)
            );
        }

        const auto& view = *parsed;

        Url result;

        const auto scheme =
            lower_ascii(raw(view.scheme()));

        if (scheme == "http")
        {
            result.scheme_ = Scheme::http;
        }
        else if (scheme == "https")
        {
            result.scheme_ = Scheme::https;
        }
        else if (scheme == "ws")
        {
            result.scheme_ = Scheme::ws;
        }
        else if (scheme == "wss")
        {
            result.scheme_ = Scheme::wss;
        }
        else
        {
            return std::unexpected(
                make_error_code(Errc::unsupported_scheme)
            );
        }

        // Запрещаем credentials внутри URL и fragment.
        //
        // Credentials должны передаваться отдельно,
        // согласно политике конкретного приложения.
        if (!view.has_authority() ||
            view.has_userinfo() ||
            view.has_fragment())
        {
            return std::unexpected(
                make_error_code(Errc::invalid_url)
            );
        }

        const auto host =
            raw(view.encoded_host_address());

        // Percent-encoded hostname запрещаем, чтобы
        // исключить расхождения между URL parser,
        // resolver и транспортной библиотекой.
        if (host.empty() ||
            host.find('%') != std::string_view::npos)
        {
            return std::unexpected(
                make_error_code(Errc::invalid_url)
            );
        }

        using boost::urls::host_type;

        if (view.host_type() == host_type::ipv4 ||
            view.host_type() == host_type::ipv6)
        {
            boost::system::error_code error;

            auto address =
                boost::asio::ip::make_address(
                    std::string(host),
                    error
                );

            if (error ||
                (address.is_v6() &&
                 address.to_v6().scope_id() != 0))
            {
                return std::unexpected(
                    make_error_code(Errc::invalid_url)
                );
            }

            result.literal_ = address;

            result.host_ = address.to_string();
        }
        else if (
            view.host_type() == host_type::name &&
            dns_name(host))
        {
            result.host_ = lower_ascii(host);
        }
        else
        {
            // Включая неподдерживаемый IPvFuture.
            return std::unexpected(
                make_error_code(Errc::invalid_url)
            );
        }

        // ====================================================
        // Проверка effective port.
        //
        // Не полагаемся только на port_number().
        //
        // Нам важно различать отсутствие порта,
        // пустой явно заданный порт и overflow.
        // ====================================================

        result.port_ = default_port(result.scheme_);

        if (view.has_port())
        {
            const auto port = raw(view.port());

            unsigned value = 0;

            if (port.empty() ||
                port.size() > 5 ||
                (port.size() > 1 && port.front() == '0'))
            {
                return std::unexpected(
                    make_error_code(Errc::invalid_url)
                );
            }

            const auto conversion = std::from_chars(
                port.data(),
                port.data() + port.size(),
                value
            );

            if (conversion.ec != std::errc{} ||
                conversion.ptr != port.data() + port.size() ||
                value == 0 ||
                value > 65535U)
            {
                return std::unexpected(
                    make_error_code(Errc::invalid_url)
                );
            }

            // Преобразование безопасно:
            // диапазон предварительно проверен.
            result.port_ =
                static_cast<std::uint16_t>(value);
        }

        // ====================================================
        // HTTP request target.
        //
        // Не декодируем и не пересобираем query parameters.
        //
        // Это принципиально для подписанных API-запросов:
        // порядок параметров и точное представление байтов
        // могут участвовать в вычислении подписи.
        // ====================================================

        result.target_ = raw(view.encoded_path());

        if (result.target_.empty())
        {
            result.target_ = "/";
        }

        if (view.has_query())
        {
            result.target_ += '?';

            result.target_ += raw(view.encoded_query());
        }

        result.text_ =
            std::string(scheme_name(result.scheme_)) +
            "://" +
            result.authority() +
            result.target_;

        if (result.text_.size() > max_url_bytes)
        {
            return std::unexpected(
                std::make_error_code(
                    std::errc::message_size
                )
            );
        }

        return result;
    }
}
