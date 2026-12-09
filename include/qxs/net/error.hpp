#pragma once

#include <system_error>
#include <type_traits>

namespace qxs::net
{
    // Только ошибки, специфичные для сетевых контрактов QXSLib.
    //
    // Тайм-аут, отмена и исчерпание очереди используют std::errc.
    enum class Errc
    {
        invalid_url = 1,
        unsupported_scheme,
        origin_denied,
        address_denied,
        invalid_resolution,
        too_many_endpoints,
        tls_setup_failed,
        tls_peer_unverified
    };

    [[nodiscard]]
    std::error_code make_error_code(Errc error) noexcept;
}

namespace std
{
    // Разрешаем неявное преобразование нашего enum в error_code.
    //
    // ADL найдёт make_error_code в пространстве имён qxs::net.
    template <>
    struct is_error_code_enum<qxs::net::Errc> : true_type {};
}
