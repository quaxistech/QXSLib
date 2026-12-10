#pragma once

#include <qxs/result.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace qxs::db
{
    enum class Backend { postgres, sqlite };

    // Ошибки не содержат SQL, параметров, DSN или сообщений сервера:
    // эти строки могут включать секреты и персональные данные.
    enum class Errc
    {
        invalid_argument = 1, limit, canceled, timeout, connect,
        connection_lost, sql, constraint, busy, serialization,
        transaction_state, pool_closed, pool_full, migration_mismatch,
        journal_conflict, internal
    };
    [[nodiscard]] std::error_code make_error_code(Errc) noexcept;

    struct Failure
    {
        std::error_code code;
        int native_code = 0;                 // SQLite extended result code.
        std::array<char, 6> sqlstate{};       // PostgreSQL: пять ASCII символов.
        // true означает, что вызывающий код НЕ вправе считать операцию
        // неисполненной. В частности, потеря соединения во время COMMIT
        // требует reconciliation, а не автоматического retry.
        bool possibly_applied = false;
    };
    template<class T> using Outcome = std::expected<T, Failure>;

    // Независимый от Net дедлайн; переносится через acquire/connect/query.
    // Не является обещанием прервать блокирующий системный fsync или DNS.
    struct Control
    {
        using Clock = std::chrono::steady_clock;
        Clock::time_point deadline = Clock::now() + std::chrono::seconds(30);
        std::stop_token stop{};
    };
    [[nodiscard]] Outcome<void> check(Control) noexcept;

    using Blob = std::vector<std::byte>;
    // Decimal/NUMERIC PostgreSQL возвращается точным текстом. double
    // допустим лишь для явно вещественных данных, не для денежных сумм.
    using Value = std::variant<std::nullptr_t, std::int64_t, double, std::string, Blob>;
    using Parameters = std::vector<Value>;
    using Row = std::vector<Value>;
    struct Rows
    {
        std::vector<std::string> columns;
        std::vector<Row> values;
        std::optional<std::uint64_t> affected;
        std::string command; // Только серверный command tag, не SQL запроса.
    };
    struct Limits
    {
        std::size_t sql_bytes = 1024 * 1024;
        std::size_t parameters = 1024;
        std::size_t parameter_bytes = 4 * 1024 * 1024;
        std::size_t rows = 10000;
        std::size_t columns = 256;
        std::size_t result_bytes = 16 * 1024 * 1024;
    };

    enum class Isolation { default_level, read_committed, repeatable_read, serializable };
    struct TransactionOptions
    {
        Isolation isolation = Isolation::default_level;
        bool read_only = false;
        bool sqlite_immediate = false; // Только SQLite; false = deferred.
    };

    // SQL — доверенная программа, параметры — данные. Не подставлять
    // пользовательские строки в SQL. Идентификаторы параметрами не бывают.
    // Один вызов = один statement. Синтаксис placeholder зависит от СУБД.
    // Долгие запросы выполняются на worker thread, не на Asio strand.
    namespace detail { struct State; struct PoolState; class Driver; }
    class Transaction;
    class Pool;
    class Session final
    {
    public:
        Session(Session&&) noexcept;
        Session& operator=(Session&&) noexcept;
        ~Session();
        Session(const Session&) = delete;
        Session& operator=(const Session&) = delete;
        [[nodiscard]] bool valid() const noexcept;
        [[nodiscard]] Backend backend() const noexcept; // Требует неперемещённый Session.
        [[nodiscard]] bool file_backed_sqlite() const noexcept;
        [[nodiscard]] Outcome<Rows> execute(std::string_view sql,
            const Parameters& params = {}, Control control = {});
        // PostgreSQL: default_level = READ COMMITTED. SQLite: только
        // default_level (изоляцию обеспечивает SQLite), deferred/immediate.
        [[nodiscard]] Outcome<Transaction> begin(Control control = {}, TransactionOptions options = {});
    private:
        friend class Pool;
        friend class Transaction;
        friend Session detail_session(std::unique_ptr<detail::Driver>);
        explicit Session(std::shared_ptr<detail::State>) noexcept;
        std::shared_ptr<detail::State> state_;
    };

    // Единственный владелец транзакции. Транзакция удерживает lease даже
    // если исходный Session уничтожен. Любая ошибка запроса запрещает
    // commit; destructor делает ограниченный best-effort rollback.
    class Transaction final
    {
    public:
        Transaction(Transaction&&) noexcept;
        Transaction& operator=(Transaction&&) noexcept;
        ~Transaction();
        Transaction(const Transaction&) = delete;
        Transaction& operator=(const Transaction&) = delete;
        [[nodiscard]] Outcome<Rows> execute(std::string_view sql,
            const Parameters& params = {}, Control control = {});
        [[nodiscard]] Outcome<void> commit(Control control = {});
        [[nodiscard]] Outcome<void> rollback(Control control = {});
        [[nodiscard]] bool active() const noexcept { return bool(state_); }
    private:
        friend class Session;
        explicit Transaction(std::shared_ptr<detail::State>) noexcept;
        void cleanup() noexcept;
        std::shared_ptr<detail::State> state_;
    };

    struct PoolOptions { std::size_t connections = 4; std::size_t waiters = 64; };
    struct PoolStatistics
    {
        std::size_t total = 0, idle = 0, leased = 0, waiting = 0;
        bool closed = false;
    };
    // Factory вызывается вне mutex. Он может выполняться параллельно,
    // поэтому захваченная конфигурация должна быть неизменяемой.
    // Pool потокобезопасен; полученный Session/Transaction — нет.
    class Pool final
    {
    public:
        using Factory = std::function<Outcome<Session>(Control)>;
        [[nodiscard]] static Outcome<std::unique_ptr<Pool>> create(PoolOptions, Factory);
        ~Pool();
        Pool(const Pool&) = delete;
        Pool& operator=(const Pool&) = delete;
        [[nodiscard]] Outcome<Session> acquire(Control control = {});
        void close() noexcept; // Не прерывает уже выданные lease.
        [[nodiscard]] Outcome<void> wait_closed(Control control = {});
        [[nodiscard]] PoolStatistics statistics() const;
    private:
        explicit Pool(std::shared_ptr<detail::PoolState>) noexcept;
        std::shared_ptr<detail::PoolState> state_;
    };

    struct Migration
    {
        std::int64_t version = 0; // 1, 2, ... без пропусков.
        std::vector<std::string> statements; // Отдельные доверенные statements.
    };
    // Opt-in метаданные. Scope различает независимые наборы миграций.
    // Весь набор pending применяем атомарно под DB lock. SHA-256 проверяет
    // неизменность уже применённых версий. Не выполняет downgrade.
    [[nodiscard]] Outcome<std::size_t> migrate(Session&, std::string_view scope,
        std::span<const Migration>, Control control = {});
}
