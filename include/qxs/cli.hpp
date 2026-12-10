#pragma once

#include <qxs/result.hpp>
#include <iosfwd>
#include <string>
#include <string_view>

namespace CLI { class App; }
namespace qxs::cli
{
    // CLI11 остаётся полноценным parser: subcommands, validators,
    // positional options, dependencies. QXSLib только задаёт общие
    // правила запуска и sanitization ошибок, не дублирует CLI11.
    struct ServiceOptions
    {
        std::string config;
        bool check_config = false;
    };
    struct ParseResult
    {
        bool run = false; // false: main возвращает exit_code без запуска сервиса.
        int exit_code = 0;
    };
    // App должен быть свежим. ServiceOptions живёт до конца parse().
    // name/version/description/help — доверенный публичный текст. При
    // ошибке регистрации App нужно уничтожить: CLI11 не транзакционен.
    [[nodiscard]] Result<void> configure_service(CLI::App&, ServiceOptions&,
        std::string_view name, std::string_view version);
    // Не выводим raw ParseError::what() или argv (там могут быть токены).
    // Help/version генерирует CLI11 из доверенной конфигурации. Не включать
    // секреты в default_str, descriptions, argv или environment options.
    // Parse failure может частично изменить bound variables; использовать
    // их разрешено только при run=true. App/streams не thread-safe.
    [[nodiscard]] ParseResult parse(CLI::App&, int argc, const char* const* argv,
        std::ostream& out, std::ostream& err);
}
