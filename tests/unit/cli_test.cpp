#include <qxs/cli.hpp>
#include "ops_test_support.hpp"
#include <CLI/CLI.hpp>
#include <sstream>

using test::check;
using test::ok;

int main()
{
    return test::run([]{
        // Каждый тест использует свежий App: parse failure не транзакционен.
        for (int mode = 0; mode < 4; ++mode)
        {
            CLI::App app("Service fixture"); qxs::cli::ServiceOptions options;
            ok(qxs::cli::configure_service(app, options, "fixture", "1.2.3"), "configure CLI");
            int threads = 0;
            app.add_option("--threads", threads)->check(CLI::Range(1, 64));
            std::ostringstream out, err;
            if (mode == 0)
            {
                const char* argv[] = {"untrusted-argv0", "--config", "/tmp/config.json", "--check-config", "--threads", "4"};
                auto r = qxs::cli::parse(app, 6, argv, out, err);
                check(r.run && r.exit_code == 0 && options.config == "/tmp/config.json" && options.check_config && threads == 4, "valid options");
            }
            else if (mode == 1)
            {
                const char* argv[] = {"untrusted-argv0", "--help"};
                auto r = qxs::cli::parse(app, 2, argv, out, err);
                check(!r.run && r.exit_code == 0 && out.str().find("--config") != std::string::npos && out.str().find("untrusted-argv0") == std::string::npos, "help");
            }
            else if (mode == 2)
            {
                const char* argv[] = {"fixture", "--version"}; auto r = qxs::cli::parse(app, 2, argv, out, err);
                check(!r.run && r.exit_code == 0 && out.str().find("1.2.3") != std::string::npos, "version");
            }
            else
            {
                const char* argv[] = {"fixture", "--unknown-secret=SHOULD_NOT_APPEAR"}; auto r = qxs::cli::parse(app, 2, argv, out, err);
                check(!r.run && r.exit_code != 0 && err.str().find("SHOULD_NOT_APPEAR") == std::string::npos, "redacted parse error");
            }
        }
    });
}
