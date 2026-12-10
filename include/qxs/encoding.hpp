#pragma once

#include <qxs/result.hpp>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qxs::encoding
{
    using Bytes = std::vector<std::byte>;
    using ByteView = std::span<const std::byte>;
    inline constexpr std::size_t max_bytes = 16*1024*1024;
    // Представление текста как последовательности байтов: без копирования,
    // без кодировки, без NUL-termination. Время жизни — как у исходной строки.
    [[nodiscard]] inline ByteView bytes(std::string_view s) noexcept
    { return std::as_bytes(std::span(s.data(),s.size())); }

    enum class HexCase { lower, upper };
    [[nodiscard]] Result<std::string> hex_encode(ByteView, HexCase = HexCase::lower);
    // Оба регистра допустимы. Нет 0x prefix, whitespace, нечётной длины.
    [[nodiscard]] Result<Bytes> hex_decode(std::string_view, std::size_t limit = max_bytes);

    enum class Base64 { standard_padded, url_unpadded };
    // Строгий RFC 4648 профиль: standard требует '=' при необходимости,
    // URL alphabet не принимает '='. Не смешиваем два алфавита, не
    // игнорируем whitespace и не принимаем ненулевые pad bits.
    [[nodiscard]] Result<std::string> base64_encode(ByteView, Base64 = Base64::standard_padded);
    [[nodiscard]] Result<Bytes> base64_decode(std::string_view,
        Base64 = Base64::standard_padded, std::size_t limit = max_bytes);

    // RFC 3986: кодирование одного значения/компонента, не полного URL.
    // Только ALPHA / DIGIT / '-' / '.' / '_' / '~' остаются буквально.
    // Hex в %XX всегда uppercase. '+' не является пробелом.
    [[nodiscard]] Result<std::string> percent_encode(ByteView);
    // Декодирует %XX, оставляет остальные байты как есть. Не проверяет
    // UTF-8/URL и не выполняет path normalization. Нельзя использовать
    // как самостоятельную проверку безопасности URL или filesystem path.
    [[nodiscard]] Result<Bytes> percent_decode(std::string_view, std::size_t limit = max_bytes);
}
