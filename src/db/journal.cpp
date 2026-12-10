#include "internal.hpp"
#include <qxs/db/journal.hpp>

namespace qxs::db
{
    namespace
    {
        using namespace detail;
        bool id_ok(std::string_view s) noexcept
        {
            return !s.empty() && s.size()<=128 && std::all_of(s.begin(),s.end(),[](char ch){
                return (ch>='a'&&ch<='z')||(ch>='A'&&ch<='Z')||(ch>='0'&&ch<='9')||ch=='-'||ch=='_'||ch=='.'||ch==':'; });
        }
        bool hash_ok(std::string_view s) noexcept
        {
            return s.size()==64 && std::all_of(s.begin(),s.end(),[](char ch){return (ch>='0'&&ch<='9')||(ch>='a'&&ch<='f');});
        }
        bool sqlite(Session& s) noexcept { return s.file_backed_sqlite(); }
        std::int64_t now_ms() noexcept
        { return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count()); }
        Outcome<Operation> decode(const Row& r)
        {
            if (r.size()!=5) return std::unexpected(fail(Errc::journal_conflict));
            const auto* id=std::get_if<std::string>(&r[0]);
            const auto* hash=std::get_if<std::string>(&r[1]);
            const auto* state=std::get_if<std::int64_t>(&r[2]);
            const auto* created=std::get_if<std::int64_t>(&r[3]);
            const auto* updated=std::get_if<std::int64_t>(&r[4]);
            if (!id||!hash||!state||!created||!updated||!id_ok(*id)||!hash_ok(*hash)||*state<0||*state>3||*created>*updated)
                return std::unexpected(fail(Errc::journal_conflict));
            return Operation{*id,*hash,static_cast<OperationState>(*state),*created,*updated};
        }
        constexpr auto select_one="SELECT id,fingerprint,state,created_ms,updated_ms FROM main.qxs_operation_journal WHERE id=?1";
        Outcome<std::optional<Operation>> one(Outcome<Rows> r)
        {
            if (!r) return std::unexpected(r.error());
            if (r->values.empty()) return std::optional<Operation>{};
            if (r->values.size()!=1) return std::unexpected(fail(Errc::journal_conflict));
            auto op=decode(r->values.front());
            if (!op) return std::unexpected(op.error());
            return std::optional<Operation>(std::move(*op));
        }
        bool allowed(OperationState from,OperationState to) noexcept
        {
            return (from==OperationState::reserved && (to==OperationState::uncertain || to==OperationState::rejected)) ||
                (from==OperationState::uncertain && (to==OperationState::confirmed || to==OperationState::rejected));
        }
    }
    Outcome<void> Journal::initialize(Session& s,Control c)
    {
        using namespace detail;
        if (!sqlite(s)) return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            // Versioned schema: журнал не изменяет таблицы приложения.
            const std::array migrations{Migration{1,{
                "CREATE TABLE main.qxs_operation_journal (id TEXT PRIMARY KEY NOT NULL, fingerprint TEXT NOT NULL CHECK(length(fingerprint)=64), state INTEGER NOT NULL CHECK(state BETWEEN 0 AND 3), created_ms INTEGER NOT NULL, updated_ms INTEGER NOT NULL CHECK(updated_ms>=created_ms)) STRICT",
                "CREATE INDEX main.qxs_operation_journal_state ON qxs_operation_journal(state,id)"}}};
            auto r=migrate(s,"qxslib.operation_journal",migrations,c);
            if (!r) return std::unexpected(r.error());
            return {};
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
    Outcome<Reservation> Journal::reserve(Session& s,std::string_view id,std::string_view hash,Control c)
    {
        using namespace detail;
        if (!sqlite(s)||!id_ok(id)||!hash_ok(hash)) return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            auto tx=s.begin(c,{.sqlite_immediate=true});
            if (!tx) return std::unexpected(tx.error());
            auto r=tx->execute("INSERT INTO main.qxs_operation_journal(id,fingerprint,state,created_ms,updated_ms) VALUES(?1,?2,0,?3,?3) ON CONFLICT(id) DO NOTHING RETURNING id",
                {std::string(id),std::string(hash),now_ms()},c);
            if (!r) return std::unexpected(r.error());
            const bool inserted=!r->values.empty();
            auto found=one(tx->execute(select_one,{std::string(id)},c));
            if (!found) return std::unexpected(found.error());
            if (!*found || (**found).fingerprint!=hash) return std::unexpected(fail(Errc::journal_conflict));
            Reservation result{std::move(**found),inserted};
            if (auto committed=tx->commit(c); !committed) return std::unexpected(committed.error());
            return result;
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
    Outcome<std::optional<Operation>> Journal::read(Session& s,std::string_view id,Control c)
    {
        using namespace detail;
        if (!sqlite(s)||!id_ok(id)) return std::unexpected(fail(Errc::invalid_argument));
        try { return one(s.execute(select_one,{std::string(id)},c)); }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
    Outcome<bool> Journal::transition(Session& s,std::string_view id,std::string_view hash,OperationState from,OperationState to,Control c)
    {
        using namespace detail;
        if (!sqlite(s)||!id_ok(id)||!hash_ok(hash)||!allowed(from,to)) return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            auto tx=s.begin(c,{.sqlite_immediate=true});
            if (!tx) return std::unexpected(tx.error());
            auto r=tx->execute("UPDATE main.qxs_operation_journal SET state=?1,updated_ms=max(updated_ms,?2) WHERE id=?3 AND fingerprint=?4 AND state=?5 RETURNING id",
                {static_cast<std::int64_t>(to),now_ms(),std::string(id),std::string(hash),static_cast<std::int64_t>(from)},c);
            if (!r) return std::unexpected(r.error());
            const bool changed=!r->values.empty();
            if (auto committed=tx->commit(c); !committed) return std::unexpected(committed.error());
            return changed;
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
    Outcome<std::vector<Operation>> Journal::uncertain(Session& s,std::string_view after,std::size_t count,Control c)
    {
        using namespace detail;
        if (!sqlite(s)||(!after.empty()&&!id_ok(after))||!count||count>1000) return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            auto rows=s.execute("SELECT id,fingerprint,state,created_ms,updated_ms FROM main.qxs_operation_journal WHERE state=1 AND id>?1 ORDER BY id LIMIT ?2",
                {std::string(after),static_cast<std::int64_t>(count)},c);
            if (!rows) return std::unexpected(rows.error());
            std::vector<Operation> result; result.reserve(rows->values.size());
            for (const auto& row:rows->values)
            {
                auto op=decode(row);
                if (!op) return std::unexpected(op.error());
                result.push_back(std::move(*op));
            }
            return result;
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
}
