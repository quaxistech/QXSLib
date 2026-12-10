#pragma once
#include <qxs/db/db.hpp>

namespace qxs::db
{
    // Технический журнал намерений, а не logger. Никаких payloads,
    // API secrets, биржевых алгоритмов и автоматических повторов.
    enum class OperationState : std::int64_t
    {
        reserved = 0, uncertain = 1, confirmed = 2, rejected = 3
    };
    struct Operation
    {
        std::string id;
        std::string fingerprint; // SHA-256, 64 lowercase hex; рассчитывает приложение.
        OperationState state = OperationState::reserved;
        std::int64_t created_ms = 0;
        std::int64_t updated_ms = 0;
    };
    struct Reservation { Operation operation; bool inserted = false; };

    // Работает на отдельном файловом SQLite Session/lease. :memory:
    // отклоняется: такой журнал не переживает restart. Методы блокируют
    // вызывающий worker и выполняют собственные атомарные транзакции.
    class Journal final
    {
    public:
        [[nodiscard]] static Outcome<void> initialize(Session&,Control = {});
        [[nodiscard]] static Outcome<Reservation> reserve(Session&,std::string_view id,
            std::string_view fingerprint,Control = {});
        [[nodiscard]] static Outcome<std::optional<Operation>> read(Session&,std::string_view id,Control = {});
        // Compare-and-swap. Только true разрешает начать внешнюю отправку
        // после reserved -> uncertain. false = не приобрели право отправки.
        // Ошибка/неизвестный COMMIT также НЕ разрешает отправку.
        [[nodiscard]] static Outcome<bool> transition(Session&,std::string_view id,std::string_view fingerprint,
            OperationState from,OperationState to,Control = {});
        // Keyset pagination, id > after_id. Пустая строка — первая страница.
        [[nodiscard]] static Outcome<std::vector<Operation>> uncertain(Session&,std::string_view after_id,
            std::size_t count,Control = {});
    };
}
