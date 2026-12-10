#include <qxs/db/postgres.hpp>

int main()
{
    // Не нужен работающий PostgreSQL для link smoke test. Вызов
    // реального API проверяет транзитивную линковку libpq.
    qxs::db::PostgresOptions options;
    auto bad = qxs::db::connect_postgres(options);
    return !bad && bad.error().code == qxs::db::make_error_code(qxs::db::Errc::invalid_argument) ? 0 : 1;
}
