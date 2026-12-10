#include "internal.hpp"
#include <openssl/evp.h>
#include <charconv>
#include <memory>

namespace qxs::db
{
    namespace
    {
        using namespace detail;
        using Digest = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
        bool safe_scope(std::string_view s) noexcept
        {
            return !s.empty() && s.size()<=128 && std::all_of(s.begin(),s.end(),[](char c){
                return (c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||c=='.'||c=='_'||c=='-'; });
        }
        // Length-prefix предотвращает неоднозначность конкатенации:
        // ["AB","C"] и ["A","BC"] имеют разные hashes.
        bool hash_number(EVP_MD_CTX* ctx,std::uint64_t n) noexcept
        {
            std::array<unsigned char,8> bytes{};
            for (std::size_t i=0;i<8;++i) bytes[7-i]=static_cast<unsigned char>(n>>(i*8));
            return EVP_DigestUpdate(ctx,bytes.data(),bytes.size())==1;
        }
        Outcome<std::string> checksum(const Migration& m)
        {
            Digest ctx(EVP_MD_CTX_new(),EVP_MD_CTX_free);
            if (!ctx || EVP_DigestInit_ex(ctx.get(),EVP_sha256(),nullptr)!=1 ||
                !hash_number(ctx.get(),static_cast<std::uint64_t>(m.version)) || !hash_number(ctx.get(),m.statements.size()))
                return std::unexpected(fail(Errc::internal));
            for (const auto& s:m.statements)
                if (!hash_number(ctx.get(),s.size()) || EVP_DigestUpdate(ctx.get(),s.data(),s.size())!=1)
                    return std::unexpected(fail(Errc::internal));
            std::array<unsigned char,32> bytes{};
            unsigned int n=0;
            if (EVP_DigestFinal_ex(ctx.get(),bytes.data(),&n)!=1 || n!=bytes.size()) return std::unexpected(fail(Errc::internal));
            std::string hex; hex.reserve(64);
            constexpr char alphabet[]="0123456789abcdef";
            for (const auto c:bytes) { hex.push_back(alphabet[c>>4]); hex.push_back(alphabet[c&15]); }
            return hex;
        }
        std::optional<std::int64_t> integer(const Value& value) noexcept
        {
            if (const auto* p=std::get_if<std::int64_t>(&value)) return *p;
            if (const auto* s=std::get_if<std::string>(&value))
            {
                std::int64_t n=0;
                const auto r=std::from_chars(s->data(),s->data()+s->size(),n);
                if (r.ec==std::errc{} && r.ptr==s->data()+s->size()) return n;
            }
            return std::nullopt;
        }
    }
    Outcome<std::size_t> migrate(Session& session,std::string_view scope,std::span<const Migration> migrations,Control c)
    {
        using namespace detail;
        if (!session.valid() || !safe_scope(scope) || migrations.size()>10000) return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            std::vector<std::string> hashes; hashes.reserve(migrations.size());
            std::size_t budget=64U*1024*1024;
            for (std::size_t i=0;i<migrations.size();++i)
            {
                if (auto v=check(c); !v) return std::unexpected(v.error());
                const auto& m=migrations[i];
                if (m.version!=static_cast<std::int64_t>(i+1) || m.statements.empty() || m.statements.size()>1024)
                    return std::unexpected(fail(Errc::invalid_argument));
                for (const auto& s:m.statements)
                    if (s.empty() || nul(s) || s.size()>16U*1024*1024 || !charge(budget,s.size())) return std::unexpected(fail(Errc::limit));
                auto hash=checksum(m);
                if (!hash) return std::unexpected(hash.error());
                hashes.push_back(std::move(*hash));
            }
            const bool pg=session.backend()==Backend::postgres;
            auto tx=session.begin(c,{.sqlite_immediate=!pg});
            if (!tx) return std::unexpected(tx.error());
            // Один transaction-scoped lock на метаданные библиотеки. Он
            // действует и между процессами, освобождается при COMMIT/rollback.
            // READ COMMITTED гарантирует свежий snapshot после ожидания lock.
            if (pg)
                if (auto r=tx->execute("SELECT pg_catalog.pg_advisory_xact_lock(585758145392643::bigint)",{},c); !r)
                    return std::unexpected(r.error());
            const std::string table=pg?"public.qxs_schema_migration":"main.qxs_schema_migration";
            const std::string ddl="CREATE TABLE IF NOT EXISTS "+table+
                " (scope TEXT NOT NULL, version BIGINT NOT NULL CHECK(version>0), checksum TEXT NOT NULL, applied_ms BIGINT NOT NULL, PRIMARY KEY(scope,version))";
            if (auto r=tx->execute(ddl,{},c); !r) return std::unexpected(r.error());
            auto old=tx->execute("SELECT version,checksum FROM "+table+" WHERE scope="+(pg?"$1":"?1")+" ORDER BY version",{std::string(scope)},c);
            if (!old) return std::unexpected(old.error());
            if (old->values.size()>migrations.size()) return std::unexpected(fail(Errc::migration_mismatch));
            for (std::size_t i=0;i<old->values.size();++i)
            {
                const auto& row=old->values[i];
                if (row.size()!=2 || integer(row[0])!=migrations[i].version || row[1]!=Value(hashes[i]))
                    return std::unexpected(fail(Errc::migration_mismatch));
            }
            const auto existing=old->values.size();
            for (std::size_t i=existing;i<migrations.size();++i)
            {
                for (const auto& sql:migrations[i].statements)
                    if (auto r=tx->execute(sql,{},c); !r) return std::unexpected(r.error());
                const auto stamp=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
                const std::string insert="INSERT INTO "+table+"(scope,version,checksum,applied_ms) VALUES("+(pg?"$1,$2,$3,$4)":"?1,?2,?3,?4)");
                if (auto r=tx->execute(insert,{std::string(scope),migrations[i].version,hashes[i],static_cast<std::int64_t>(stamp)},c); !r)
                    return std::unexpected(r.error());
            }
            if (auto r=tx->commit(c); !r) return std::unexpected(r.error());
            return migrations.size()-existing;
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
}
