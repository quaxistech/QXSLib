#include "internal.hpp"
#include <qxs/db/journal.hpp>
#include <algorithm>
#include <array>

namespace qxs::db
{
    namespace
    {
        using namespace detail;
        bool id_ok(std::string_view s) noexcept
        {
            return !s.empty() && s.size() <= 128 && std::ranges::all_of(s, [](char c) {
                return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == ':'; });
        }
        bool hash_ok(std::string_view s) noexcept
        {
            return s.size() == 64 && std::ranges::all_of(s, [](char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
        }
        bool metadata_ok(std::string_view s) noexcept
        { return s.size() <= journal_metadata_limit && s.find('\0') == s.npos; }
        std::int64_t now_ms() noexcept
        { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
        bool terminal(OperationState s) noexcept
        { return s == OperationState::confirmed || s == OperationState::rejected || s == OperationState::not_sent; }
        bool allowed(OperationState from, OperationState to) noexcept
        {
            return (from == OperationState::reserved && (to == OperationState::uncertain || to == OperationState::not_sent)) ||
                (from == OperationState::uncertain && terminal(to));
        }
        constexpr auto select_one = "SELECT id,fingerprint,state,created_ms,updated_ms,metadata FROM main.qxs_operation_journal WHERE id=?1";
        Outcome<Operation> decode(const Row& r)
        {
            if (r.size() != 6) return std::unexpected(fail(Errc::journal_conflict));
            const auto* id = std::get_if<std::string>(&r[0]);
            const auto* hash = std::get_if<std::string>(&r[1]);
            const auto* state = std::get_if<std::int64_t>(&r[2]);
            const auto* created = std::get_if<std::int64_t>(&r[3]);
            const auto* updated = std::get_if<std::int64_t>(&r[4]);
            const auto* metadata = std::get_if<std::string>(&r[5]);
            if (!id || !hash || !state || !created || !updated || !metadata || !id_ok(*id) ||
                !hash_ok(*hash) || *state < 0 || *state > 4 || *created < 0 || *created > *updated || !metadata_ok(*metadata))
                return std::unexpected(fail(Errc::journal_conflict));
            return Operation{*id, *hash, static_cast<OperationState>(*state), *created, *updated, *metadata};
        }
        Outcome<std::optional<Operation>> one(Outcome<Rows> result)
        {
            if (!result) return std::unexpected(result.error());
            if (result->values.empty()) return std::optional<Operation>{};
            if (result->values.size() != 1) return std::unexpected(fail(Errc::journal_conflict));
            auto value = decode(result->values.front());
            if (!value) return std::unexpected(value.error());
            return std::optional<Operation>{std::move(*value)};
        }
        Outcome<Reservation> insert(Session& s, const Intent& intent, OperationState initial, Control c)
        {
            if (!s.file_backed_sqlite() || !id_ok(intent.id) || !hash_ok(intent.fingerprint) || !metadata_ok(intent.metadata))
                return std::unexpected(fail(Errc::invalid_argument));
            try
            {
                auto tx = s.begin(c, {.sqlite_immediate = true});
                if (!tx) return std::unexpected(tx.error());
                auto r = tx->execute("INSERT INTO main.qxs_operation_journal(id,fingerprint,state,created_ms,updated_ms,metadata) VALUES(?1,?2,?3,?4,?4,?5) ON CONFLICT(id) DO NOTHING RETURNING id",
                    {intent.id, intent.fingerprint, static_cast<std::int64_t>(initial), now_ms(), intent.metadata}, c);
                if (!r) return std::unexpected(r.error());
                if (r->values.size() > 1) return std::unexpected(fail(Errc::journal_conflict));
                auto found = one(tx->execute(select_one, {intent.id}, c));
                if (!found) return std::unexpected(found.error());
                if (!*found || (**found).fingerprint != intent.fingerprint || (**found).metadata != intent.metadata)
                    return std::unexpected(fail(Errc::journal_conflict));
                Reservation result{std::move(**found), !r->values.empty()};
                if (auto committed = tx->commit(c); !committed) return std::unexpected(committed.error());
                return result;
            }
            catch (...) { return std::unexpected(fail(Errc::internal)); }
        }
        bool valid_page(std::string_view after, std::size_t count) noexcept
        { return (after.empty() || id_ok(after)) && count > 0 && count <= 1000; }
    }
    Outcome<void> Journal::initialize(Session& s, Control c)
    {
        using namespace detail;
        if (!s.file_backed_sqlite()) return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            // v2 — самостоятельная схема. Старые базы не изменяем и не
            // сбрасываем: CREATE TABLE без IF NOT EXISTS откажет безопасно.
            const std::array migrations{Migration{1, {
                "CREATE TABLE main.qxs_operation_journal (id TEXT PRIMARY KEY NOT NULL, fingerprint TEXT NOT NULL CHECK(length(fingerprint)=64), state INTEGER NOT NULL CHECK(state BETWEEN 0 AND 4), created_ms INTEGER NOT NULL CHECK(created_ms>=0), updated_ms INTEGER NOT NULL CHECK(updated_ms>=created_ms), metadata TEXT NOT NULL CHECK(length(CAST(metadata AS BLOB))<=8192)) STRICT",
                "CREATE INDEX main.qxs_operation_journal_state ON qxs_operation_journal(state,id)",
                "CREATE INDEX main.qxs_operation_journal_retention ON qxs_operation_journal(state,updated_ms,id)"}}};
            auto r = migrate(s, "qxslib.operation_journal.v2", migrations, c);
            if (!r) return std::unexpected(r.error());
            return {};
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
    Outcome<Reservation> Journal::reserve(Session& s, const Intent& intent, Control c)
    { return insert(s, intent, OperationState::reserved, c); }
    Outcome<Reservation> Journal::begin(Session& s, const Intent& intent, Control c)
    { return insert(s, intent, OperationState::uncertain, c); }
    Outcome<std::optional<Operation>> Journal::read(Session& s, std::string_view id, Control c)
    {
        using namespace detail;
        if (!s.file_backed_sqlite() || !id_ok(id)) return std::unexpected(fail(Errc::invalid_argument));
        try { return one(s.execute(select_one, {std::string(id)}, c)); }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
    Outcome<bool> Journal::transition(Session& s, std::string_view id, std::string_view hash,
        OperationState from, OperationState to, Control c)
    {
        using namespace detail;
        if (!s.file_backed_sqlite() || !id_ok(id) || !hash_ok(hash) || !allowed(from, to))
            return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            auto tx = s.begin(c, {.sqlite_immediate = true});
            if (!tx) return std::unexpected(tx.error());
            auto r = tx->execute("UPDATE main.qxs_operation_journal SET state=?1,updated_ms=max(updated_ms,?2) WHERE id=?3 AND fingerprint=?4 AND state=?5 RETURNING id",
                {static_cast<std::int64_t>(to), now_ms(), std::string(id), std::string(hash), static_cast<std::int64_t>(from)}, c);
            if (!r) return std::unexpected(r.error());
            if (r->values.size() > 1) return std::unexpected(fail(Errc::journal_conflict));
            const bool changed = !r->values.empty();
            if (auto committed = tx->commit(c); !committed) return std::unexpected(committed.error());
            return changed;
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
    Outcome<std::vector<Operation>> Journal::unresolved(Session& s, std::string_view after, std::size_t count, Control c)
    {
        using namespace detail;
        if (!s.file_backed_sqlite() || !valid_page(after, count)) return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            auto rows = s.execute("SELECT id,fingerprint,state,created_ms,updated_ms,metadata FROM main.qxs_operation_journal WHERE state IN (0,1) AND id>?1 ORDER BY id LIMIT ?2",
                {std::string(after), static_cast<std::int64_t>(count)}, c);
            if (!rows) return std::unexpected(rows.error());
            std::vector<Operation> out; out.reserve(rows->values.size());
            for (const auto& row : rows->values)
            {
                auto item = decode(row);
                if (!item) return std::unexpected(item.error());
                out.push_back(std::move(*item));
            }
            return out;
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
    Outcome<std::size_t> Journal::prune_terminal(Session& s, std::int64_t cutoff, std::size_t count, Control c)
    {
        using namespace detail;
        if (!s.file_backed_sqlite() || !valid_page({}, count) || cutoff < 0 || cutoff > now_ms())
            return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            auto tx = s.begin(c, {.sqlite_immediate = true});
            if (!tx) return std::unexpected(tx.error());
            auto rows = tx->execute("DELETE FROM main.qxs_operation_journal WHERE id IN (SELECT id FROM main.qxs_operation_journal WHERE state IN (2,3,4) AND updated_ms<=?1 ORDER BY updated_ms,id LIMIT ?2) AND state IN (2,3,4) RETURNING id",
                {cutoff, static_cast<std::int64_t>(count)}, c);
            if (!rows) return std::unexpected(rows.error());
            const auto removed = rows->values.size();
            if (auto committed = tx->commit(c); !committed) return std::unexpected(committed.error());
            return removed;
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
}
