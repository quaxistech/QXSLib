#include <qxs/cli.hpp>
#include <CLI/CLI.hpp>
#include <sstream>
int main()
{
    CLI::App app("Example"); qxs::cli::ServiceOptions options;
    if (!qxs::cli::configure_service(app, options, "example", "1.0")) return 1;
    const char* argv[] = {"example", "--check-config"};
    std::ostringstream out, err;
    auto result = qxs::cli::parse(app, 2, argv, out, err);
    return result.run && options.check_config ? 0 : 2;
}
