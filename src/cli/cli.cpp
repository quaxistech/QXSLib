#include <qxs/cli.hpp>
#include <CLI/CLI.hpp>
#include <cstring>
#include <ostream>

namespace qxs::cli
{
    namespace
    {
        auto ec(std::errc e) noexcept { return std::make_error_code(e); }
        bool public_text(std::string_view s, std::size_t limit)
        {
            if (s.empty() || s.size() > limit) return false;
            for (char c : s) if (c < ' ' || c > '~') return false;
            return true;
        }
        ParseResult bad(std::ostream& err, int code)
        {
            err << "Invalid command line (use --help).\n";
            return {false, code == 0 ? 2 : code};
        }
    }
    Result<void> configure_service(CLI::App& app, ServiceOptions& options,
        std::string_view name, std::string_view version)
    {
        if (!public_text(name, 96) || !public_text(version, 128))
            return std::unexpected(ec(std::errc::invalid_argument));
        try
        {
            app.name(std::string(name)); // не используем untrusted argv[0] в help.
            app.set_version_flag("--version", std::string(version));
            app.add_option("--config", options.config, "Path to service configuration");
            app.add_flag("--check-config", options.check_config, "Validate configuration and exit");
            return {};
        }
        catch (const std::bad_alloc&) { return std::unexpected(ec(std::errc::not_enough_memory)); }
        catch (...) { return std::unexpected(ec(std::errc::invalid_argument)); }
    }
    ParseResult parse(CLI::App& app, int argc, const char* const* argv, std::ostream& out, std::ostream& err)
    {
        // argc/argv имеют стандартный контракт main(). Дополнительно
        // ограничиваем размер, прежде чем передать данные parser.
        if (argc < 1 || argc > 4096 || argv == nullptr || app.get_name().empty()) return bad(err, 2);
        std::size_t total = 0;
        for (int i = 0; i < argc; ++i)
        {
            if (!argv[i]) return bad(err, 2);
            const auto length = ::strnlen(argv[i], 65537);
            if (length > 65536 || total + length + 1 > 1024 * 1024) return bad(err, 2);
            total += length + 1;
        }
        try { app.parse(argc, argv); return {true, 0}; }
        // CLI11 сам корректно формирует help выбранной subcommand.
        catch (const CLI::CallForHelp& e) { return {false, app.exit(e, out, err)}; }
        catch (const CLI::CallForAllHelp& e) { return {false, app.exit(e, out, err)}; }
        catch (const CLI::CallForVersion& e) { return {false, app.exit(e, out, err)}; }
        catch (const CLI::ParseError& e) { return bad(err, e.get_exit_code()); }
        catch (...) { err << "Command line processing failed.\n"; return {false, 1}; }
    }
}
