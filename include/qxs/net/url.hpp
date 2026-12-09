#pragma once

#include <qxs/result.hpp>

#include <boost/asio/ip/address.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace qxs::net
{
    enum class Scheme
    {
        http,
        https,
        ws,
        wss
    };

    [[nodiscard]]
    std::string_view scheme_name(Scheme scheme) noexcept;

    [[nodiscard]]
    std::uint16_t default_port(Scheme scheme) noexcept;

    // ========================================================
    // Владеющий результат разбора URL.
    //
    // Не хранит string_view на исходную строку.
    //
    // Создаётся только через parse_url().
    // Поля нельзя произвольно изменить по отдельности.
    //
    // После перемещения исходный объект предназначен только
    // для присваивания нового значения или уничтожения.
    // ========================================================

    class Url final
    {
    public:

        Url(const Url&) = default;

        Url& operator=(const Url&) = default;

        Url(Url&&) noexcept = default;

        Url& operator=(Url&&) noexcept = default;

        [[nodiscard]]
        Scheme scheme() const noexcept
        {
            return scheme_;
        }

        [[nodiscard]]
        bool secure() const noexcept;

        // DNS-имя в нижнем регистре либо канонический IP.
        //
        // IPv6 хранится без квадратных скобок.
        [[nodiscard]]
        const std::string& host() const noexcept
        {
            return host_;
        }

        [[nodiscard]]
        std::uint16_t port() const noexcept
        {
            return port_;
        }

        // Если URL содержит IP literal, DNS не требуется.
        [[nodiscard]]
        const std::optional<boost::asio::ip::address>&
        literal() const noexcept
        {
            return literal_;
        }

        // Encoded path + optional query.
        //
        // Например:
        //
        // /api/v2/market/tickers?symbol=BTCUSDT
        [[nodiscard]]
        const std::string& target() const noexcept
        {
            return target_;
        }

        // Полное каноническое представление URL.
        //
        // Может содержать чувствительные query parameters.
        // Не предназначено для автоматического журналирования.
        [[nodiscard]]
        const std::string& text() const noexcept
        {
            return text_;
        }

        [[nodiscard]]
        bool same_origin(const Url& other) const noexcept;

        [[nodiscard]]
        std::string authority() const;

    private:

        friend Result<Url> parse_url(std::string_view input);

        Url() = default;

        Scheme scheme_ = Scheme::https;

        std::string host_;

        std::uint16_t port_ = 443;

        std::optional<boost::asio::ip::address> literal_;

        std::string target_;

        std::string text_;
    };

    // Строгий профиль абсолютного URL:
    //
    // - ASCII URI;
    // - без userinfo;
    // - без fragment;
    // - без IPv6 zone ID;
    // - без неоднозначных IP;
    // - с проверяемым числовым портом.
    //
    // В path/query сохраняется исходное percent-encoding.
    inline constexpr std::size_t max_url_bytes = 8192;

    [[nodiscard]]
    Result<Url> parse_url(std::string_view input);
}
