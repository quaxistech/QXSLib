#pragma once
#include <qxs/db/db.hpp>

namespace qxs::db
{
    struct PostgresOptions
    {
        // Unix socket: абсолютный каталог, hostaddr пустой. TCP: host —
        // identity для verify-full, hostaddr — один заранее известный IP.
        // Не принимаем URI/conninfo от внешнего клиента. libpq может читать
        // доверенную локальную конфигурацию/файлы аутентификации процесса.
        std::string host = "/var/run/postgresql";
        std::string hostaddr;
        std::uint16_t port = 5432;
        std::string database;
        std::string user;
        std::string password;
        std::string ca_file;
        std::string application_name = "qxslib";
        std::chrono::milliseconds statement_timeout{30000};
        Limits limits{};
    };
    // TCP всегда TLS verify-full; Unix — peer/auth по pg_hba.conf.
    // Не открывает транзакцию и не выполняет бизнес-запросы.
    [[nodiscard]] Outcome<Session> connect_postgres(const PostgresOptions&, Control control = {});
}
