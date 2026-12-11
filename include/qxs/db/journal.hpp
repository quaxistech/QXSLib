#pragma once
#include <qxs/db/db.hpp>

namespace qxs::db
{
    // Журнал технических намерений. Никогда не хранить ключи, подписи,
    // секретные payloads и не запускать автоматический replay.
    enum class OperationState : std::int64_t
    {
        reserved = 0, uncertain = 1, confirmed = 2, rejected = 3, not_sent = 4
    };
    inline constexpr std::size_t journal_metadata_limit = 8192;
    struct Intent
    {
        std::string id;
        std::string fingerprint; // SHA-256, 64 lowercase hex; считает приложение.
        // Небольшие непрозрачные метаданные reconciliation; не секреты.
        // Библиотека проверяет длину, не интерпретирует содержимое.
        std::string metadata;
    };
    struct Operation
    {
        std::string id;
        std::string fingerprint;
        OperationState state = OperationState::reserved;
        std::int64_t created_ms = 0;
        std::int64_t updated_ms = 0;
        std::string metadata;
    };
    struct Reservation { Operation operation; bool inserted = false; };

    // Отдельный file-backed SQLite Session/lease. Не на I/O strand.
    // Методы используют свои транзакции; Session не потокобезопасен.
    class Journal final
    {
    public:
        [[nodiscard]] static Outcome<void> initialize(Session&, Control = {});
        // reserve не даёт разрешения на отправку. begin атомарно создаёт
        // uncertain intent вместе с metadata. Только inserted == true
        // после успешного COMMIT разрешает первую внешнюю отправку begin.
        [[nodiscard]] static Outcome<Reservation> reserve(Session&, const Intent&, Control = {});
        [[nodiscard]] static Outcome<Reservation> begin(Session&, const Intent&, Control = {});
        [[nodiscard]] static Outcome<std::optional<Operation>> read(Session&, std::string_view id, Control = {});
        // reserved -> uncertain / not_sent; uncertain -> terminal.
        // NOT_SENT требует доказательства отсутствия отправки; confirmed и
        // rejected — достоверного внешнего результата. Ошибка COMMIT не
        // даёт права отправить. Terminal state необратим до retention.
        [[nodiscard]] static Outcome<bool> transition(Session&, std::string_view id,
            std::string_view fingerprint, OperationState from, OperationState to, Control = {});
        // Keyset pagination, включая reserved после crash. Не replay.
        [[nodiscard]] static Outcome<std::vector<Operation>> unresolved(Session&, std::string_view after_id,
            std::size_t count, Control = {});
        // Только terminal, updated_ms <= cutoff; ограниченная транзакция.
        // Выбор retention — политика приложения. Не запускать до окончания
        // всего срока действия ключей идемпотентности внешней системы.
        [[nodiscard]] static Outcome<std::size_t> prune_terminal(Session&, std::int64_t cutoff_ms,
            std::size_t count, Control = {});
    };
}
