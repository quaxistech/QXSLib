#include <qxs/log.hpp>

#include <cstdlib>
#include <cstdint>

int main()
{
    // Используем библиотеку точно так же, как впоследствии
    // её будет использовать QXSGateway.
    qxs::LogOptions options;

    options.mode = qxs::LogMode::synchronous;

    auto context = qxs::LogContext::create(options);

    if (!context)
    {
        return EXIT_FAILURE;
    }

    auto logger = (*context)->create_logger(
        "external.consumer"
    );

    if (!logger)
    {
        return EXIT_FAILURE;
    }

    const auto status = logger->log(
        qxs::LogLevel::info,
        "consumer.started",
        qxs::PublicText{"External consumer works"},
        {
            {"version", std::uint64_t{1}}
        }
    );

    if (status != qxs::LogStatus::submitted)
    {
        return EXIT_FAILURE;
    }

    const auto report = (*context)->shutdown();

    if (!report.closed ||
        report.backend_errors != 0 ||
        report.final_flush_errors != 0)
    {
        return EXIT_FAILURE;
    }

    return EXIT_SUCCESS;
}
