#pragma once

#include <qxs/process.hpp>
#include <qxs/crypto.hpp>
#include <qxs/db/db.hpp>
#include <cstdint>
#include <functional>
#include <string>

namespace qxs::example
{
    // Это пример композиции библиотек, а не новый торговый сервис.
    // Listener всегда loopback; никаких реальных ордеров или API бирж.
    struct Settings
    {
        std::uint16_t port = 0;
        std::string ledger_path; // SQLite ledger, отдельный от journal.
        std::string journal_path;
        std::string key_file; // Приватный файл с ровно 32 байтами.
        // Непустой каталог выбирает PostgreSQL вместо SQLite ledger.
        // Только локальный Unix socket; параметры доверенной конфигурации.
        std::string postgres_socket;
        std::uint16_t postgres_port = 5432;
        std::string postgres_database = "postgres";
        std::string postgres_user = "qxslib";
    };
    [[nodiscard]] Result<void> validate(const Settings&);
    [[nodiscard]] Result<crypto::Secret> load_key(const Settings&);
    // Signals создаётся в main до любых threads, включая асинхронный Log.
    // Ready вызывается только после успешного старта; может сообщить port 0
    // (выбранный ОС порт передаётся фактически, а не настроенное значение).
    [[nodiscard]] Result<void> run(const Settings&, const crypto::Secret&, process::Signals&,
        const std::function<void(std::uint16_t)>& ready);
}
