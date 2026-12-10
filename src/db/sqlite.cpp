#include "internal.hpp"
#include <qxs/db/sqlite.hpp>
#include <sqlite3.h>
#include <cctype>
#include <cstring>
#include <memory>
#include <cerrno>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace qxs::db
{
    namespace
    {
        using namespace detail;
        struct DbDelete { void operator()(sqlite3* p) const noexcept { if (p) sqlite3_close_v2(p); } };
        struct StmtDelete { void operator()(sqlite3_stmt* p) const noexcept { if (p) sqlite3_finalize(p); } };
        using Db = std::unique_ptr<sqlite3, DbDelete>;
        using Stmt = std::unique_ptr<sqlite3_stmt, StmtDelete>;

        Failure sqlite_error(int rc, Control c, bool uncertain = false) noexcept
        {
            Errc kind = Errc::sql;
            switch (rc & 255)
            {
                case SQLITE_BUSY: case SQLITE_LOCKED: kind = Errc::busy; break;
                case SQLITE_CONSTRAINT: kind = Errc::constraint; break;
                case SQLITE_INTERRUPT: kind = Errc::canceled; break;
                case SQLITE_TOOBIG: case SQLITE_NOMEM: kind = Errc::limit; break;
                case SQLITE_IOERR: case SQLITE_CORRUPT: case SQLITE_NOTADB: kind = Errc::connection_lost; break;
                case SQLITE_AUTH: case SQLITE_RANGE: case SQLITE_MISUSE: kind = Errc::invalid_argument; break;
                default: break;
            }
            // Не подменяем ошибку успешного COMMIT запоздалой отменой.
            if ((rc & 255) == SQLITE_BUSY || (rc & 255) == SQLITE_INTERRUPT || (rc & 255) == SQLITE_LOCKED)
                if (auto stop = check(c); !stop) { auto f = stop.error(); f.native_code = rc; f.possibly_applied = uncertain; return f; }
            return {make_error_code(kind), rc, {}, uncertain};
        }
        // Эти callbacks не выделяют память и не бросают исключения через C ABI.
        int progress(void* arg) noexcept { return check(*static_cast<Control*>(arg)) ? 0 : 1; }
        int busy(void* arg, int) noexcept
        {
            auto& c = *static_cast<Control*>(arg);
            if (!check(c)) return 0;
            sqlite3_sleep(5);
            return check(c) ? 1 : 0;
        }
        int authorize(void*, int action, const char*, const char*, const char*, const char*) noexcept
        {
            switch (action)
            {
                case SQLITE_TRANSACTION: case SQLITE_SAVEPOINT: case SQLITE_ATTACH: case SQLITE_DETACH:
                case SQLITE_PRAGMA: case SQLITE_CREATE_VTABLE: case SQLITE_DROP_VTABLE:
                case SQLITE_CREATE_TEMP_INDEX: case SQLITE_CREATE_TEMP_TABLE: case SQLITE_CREATE_TEMP_TRIGGER:
                case SQLITE_CREATE_TEMP_VIEW: case SQLITE_DROP_TEMP_INDEX: case SQLITE_DROP_TEMP_TABLE:
                case SQLITE_DROP_TEMP_TRIGGER: case SQLITE_DROP_TEMP_VIEW:
                    return SQLITE_DENY;
                default: return SQLITE_OK;
            }
        }
        // RAII: callbacks с адресом локального Control удаляются при любом
        // выходе, в том числе при std::bad_alloc при копировании строки.
        struct Hooks
        {
            sqlite3* db;
            bool ok = false;
            Hooks(sqlite3* d, Control& c, bool internal) : db(d)
            {
                sqlite3_progress_handler(db, 1000, progress, &c);
                ok = sqlite3_busy_handler(db, busy, &c)==SQLITE_OK &&
                    sqlite3_set_authorizer(db, internal ? nullptr : authorize, nullptr)==SQLITE_OK;
            }
            ~Hooks()
            {
                sqlite3_progress_handler(db, 0, nullptr, nullptr);
                sqlite3_busy_handler(db, nullptr, nullptr);
                sqlite3_set_authorizer(db, nullptr, nullptr);
            }
        };
        class SqliteDriver final : public Driver
        {
        public:
            SqliteDriver(Db d, Limits l, bool file) : Driver(l), db_(std::move(d)), file_(file) {}
            bool file_backed_sqlite() const noexcept override { return file_; }
            Backend backend() const noexcept override { return Backend::sqlite; }
            Tx status() const noexcept override
            { return !db_ ? Tx::unknown : (sqlite3_get_autocommit(db_.get()) ? Tx::idle : Tx::active); }
            void poison() noexcept override { db_.reset(); }
            Outcome<void> reset(Control c) override
            { if (!db_ || status()!=Tx::idle) return std::unexpected(fail(Errc::transaction_state)); return check(c); }
            Outcome<Rows> run(std::string_view sql, const Parameters& p, Control c, bool internal, bool read_only = false) override
            {
                if (!db_) return std::unexpected(fail(Errc::connection_lost));
                Hooks hooks(db_.get(), c, internal);
                if (!hooks.ok) return std::unexpected(fail(Errc::internal));
                sqlite3_stmt* raw = nullptr;
                const char* tail = nullptr;
                // Явная длина: embedded NUL в SQL уже отклонён общим слоем.
                int rc = sqlite3_prepare_v3(db_.get(), sql.data(), static_cast<int>(sql.size()), 0, &raw, &tail);
                Stmt stmt(raw);
                if (rc != SQLITE_OK) return std::unexpected(sqlite_error(rc,c));
                if (!stmt || !tail || std::any_of(tail, sql.data()+sql.size(), [](unsigned char ch){ return !std::isspace(ch); }))
                    return std::unexpected(fail(Errc::invalid_argument));
                if (sqlite3_bind_parameter_count(stmt.get()) != static_cast<int>(p.size()))
                    return std::unexpected(fail(Errc::invalid_argument));
                for (std::size_t i=0; i<p.size(); ++i)
                {
                    const int index = static_cast<int>(i+1);
                    rc = std::visit([&](const auto& value) {
                        using T = std::decay_t<decltype(value)>;
                        if constexpr (std::is_same_v<T,std::nullptr_t>) return sqlite3_bind_null(stmt.get(),index);
                        else if constexpr (std::is_same_v<T,std::int64_t>) return sqlite3_bind_int64(stmt.get(),index,value);
                        else if constexpr (std::is_same_v<T,double>) return sqlite3_bind_double(stmt.get(),index,value);
                        else if constexpr (std::is_same_v<T,std::string>)
                            return sqlite3_bind_text64(stmt.get(),index,value.data(),value.size(),SQLITE_TRANSIENT,SQLITE_UTF8);
                        else return sqlite3_bind_blob64(stmt.get(),index,value.empty()?static_cast<const void*>(""):value.data(),value.size(),SQLITE_TRANSIENT);
                    }, p[i]);
                    if (rc != SQLITE_OK) return std::unexpected(sqlite_error(rc,c));
                }
                const bool write = !sqlite3_stmt_readonly(stmt.get());
                if (read_only && write) return std::unexpected(fail(Errc::transaction_state));
                const auto before = sqlite3_total_changes64(db_.get());
                Rows result;
                std::size_t left = limits_.result_bytes;
                const int columns = sqlite3_column_count(stmt.get());
                if (columns < 0 || static_cast<std::size_t>(columns)>limits_.columns)
                    return std::unexpected(fail(Errc::limit));
                for (int i=0; i<columns; ++i)
                {
                    const char* name = sqlite3_column_name(stmt.get(),i);
                    if (!name || !charge(left,sizeof(std::string)+std::strlen(name))) return std::unexpected(fail(Errc::limit));
                    result.columns.emplace_back(name);
                }
                bool stepped = false;
                for (;;)
                {
                    if (auto v=check(c); !v) { auto f=v.error(); f.possibly_applied=write&&stepped; return std::unexpected(f); }
                    stepped = true;
                    rc = sqlite3_step(stmt.get());
                    if (rc==SQLITE_DONE) break;
                    if (rc!=SQLITE_ROW) return std::unexpected(sqlite_error(rc,c,write));
                    if (result.values.size()>=limits_.rows || !charge(left,sizeof(Row)+static_cast<std::size_t>(columns)*sizeof(Value)))
                        return std::unexpected(fail(Errc::limit,write));
                    Row row;
                    row.reserve(static_cast<std::size_t>(columns));
                    for (int i=0; i<columns; ++i)
                    {
                        switch (sqlite3_column_type(stmt.get(),i))
                        {
                            case SQLITE_NULL: row.emplace_back(nullptr); break;
                            case SQLITE_INTEGER: row.emplace_back(static_cast<std::int64_t>(sqlite3_column_int64(stmt.get(),i))); break;
                            case SQLITE_FLOAT: row.emplace_back(sqlite3_column_double(stmt.get(),i)); break;
                            case SQLITE_TEXT:
                            {
                                const auto* ptr = sqlite3_column_text(stmt.get(),i);
                                const int n = sqlite3_column_bytes(stmt.get(),i);
                                if (!ptr || n<0 || !charge(left,static_cast<std::size_t>(n))) return std::unexpected(fail(Errc::limit,write));
                                row.emplace_back(std::string(reinterpret_cast<const char*>(ptr),static_cast<std::size_t>(n)));
                                break;
                            }
                            case SQLITE_BLOB:
                            {
                                const auto* ptr = static_cast<const std::byte*>(sqlite3_column_blob(stmt.get(),i));
                                const int n = sqlite3_column_bytes(stmt.get(),i);
                                if (n<0 || (!ptr&&n) || !charge(left,static_cast<std::size_t>(n))) return std::unexpected(fail(Errc::limit,write));
                                Blob bytes;
                                if (n) bytes.assign(ptr,ptr+n);
                                row.emplace_back(std::move(bytes)); break;
                            }
                            default: return std::unexpected(fail(Errc::internal,write));
                        }
                    }
                    result.values.push_back(std::move(row));
                }
                // total_changes64 включает триггеры. Возвращаем именно delta,
                // а не устаревшее sqlite3_changes от предыдущего DML/DDL.
                const auto after = sqlite3_total_changes64(db_.get());
                if (before<0 || after<before) return std::unexpected(fail(Errc::internal,write));
                result.affected = static_cast<std::uint64_t>(after)-static_cast<std::uint64_t>(before);
                // sqlite3_finalize также может сообщить ошибку исполнения.
                rc = sqlite3_finalize(stmt.release());
                if (rc != SQLITE_OK) return std::unexpected(sqlite_error(rc,c,write));
                return result;
            }
        private:
            Db db_;
            const bool file_;
        };
        // Не открываем существующий файл ради fstat: закрытие лишнего fd
        // к тому же inode может освободить POSIX locks другого SQLite handle
        // этого процесса. lstat безопасен для блокировок. Родительский
        // каталог принадлежит приложению; произвольный путь не принимается.
        bool private_path(const std::string& path, bool create)
        {
            const std::filesystem::path p(path);
            if (p.filename().empty() || p.lexically_normal()!=p) return false;
            struct stat st{};
            const auto parent=p.parent_path();
            if (::lstat(parent.c_str(),&st)!=0 || !S_ISDIR(st.st_mode) || st.st_uid!=::geteuid() || (st.st_mode&0777)!=0700)
                return false;
            for (const auto* suffix : {"","-wal","-shm","-journal"})
            {
                const std::string name=path+suffix;
                if (::lstat(name.c_str(),&st)!=0)
                {
                    if (errno!=ENOENT || (!*suffix && !create)) return false;
                    continue;
                }
                if (!S_ISREG(st.st_mode) || st.st_uid!=::geteuid() || st.st_nlink!=1 || (st.st_mode&0022)!=0)
                    return false;
            }
            return true;
        }
    }

    Outcome<Session> open_sqlite(const SqliteOptions& o, Control c)
    {
        using namespace detail;
        if (auto v=check(c); !v) return std::unexpected(v.error());
        if (!valid_limits(o.limits) || o.path.empty() || nul(o.path) || (o.path!=":memory:" && o.path.front()!='/') || !sqlite3_threadsafe() || sqlite3_libversion_number()<3037000)
            return std::unexpected(fail(Errc::invalid_argument));
        try
        {
            if (o.path!=":memory:" && !private_path(o.path,o.create)) return std::unexpected(fail(Errc::invalid_argument));
            sqlite3* raw = nullptr;
            const int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW | (o.create?SQLITE_OPEN_CREATE:0);
            const int rc = sqlite3_open_v2(o.path.c_str(), &raw, flags, nullptr);
            Db db(raw);
            if (rc != SQLITE_OK) return std::unexpected(sqlite_error(rc,c));
            if (sqlite3_db_readonly(db.get(),"main")!=0) return std::unexpected(fail(Errc::connect));
            if (sqlite3_extended_result_codes(db.get(),1)!=SQLITE_OK ||
                sqlite3_db_config(db.get(),SQLITE_DBCONFIG_DEFENSIVE,1,nullptr)!=SQLITE_OK ||
                sqlite3_db_config(db.get(),SQLITE_DBCONFIG_TRUSTED_SCHEMA,0,nullptr)!=SQLITE_OK ||
                sqlite3_db_config(db.get(),SQLITE_DBCONFIG_ENABLE_LOAD_EXTENSION,0,nullptr)!=SQLITE_OK ||
                sqlite3_db_config(db.get(),SQLITE_DBCONFIG_DQS_DML,0,nullptr)!=SQLITE_OK ||
                sqlite3_db_config(db.get(),SQLITE_DBCONFIG_DQS_DDL,0,nullptr)!=SQLITE_OK)
                return std::unexpected(fail(Errc::connect));
            sqlite3_limit(db.get(),SQLITE_LIMIT_LENGTH,static_cast<int>(std::max(o.limits.parameter_bytes,o.limits.result_bytes)));
            sqlite3_limit(db.get(),SQLITE_LIMIT_SQL_LENGTH,static_cast<int>(o.limits.sql_bytes));
            sqlite3_limit(db.get(),SQLITE_LIMIT_VARIABLE_NUMBER,static_cast<int>(o.limits.parameters));
            auto d = std::make_unique<SqliteDriver>(std::move(db),o.limits,o.path!=":memory:");
            // Проверяем фактический journal_mode, а не только код возврата.
            auto wal = d->run("PRAGMA journal_mode=WAL",{},c,true);
            const std::string expected = o.path==":memory:"?"memory":"wal";
            if (!wal) return std::unexpected(wal.error());
            if (wal->values.size()!=1 || wal->values[0].size()!=1 || wal->values[0][0]!=Value(expected))
                return std::unexpected(fail(Errc::connect));
            for (auto sql : {"PRAGMA synchronous=FULL","PRAGMA foreign_keys=ON","PRAGMA temp_store=MEMORY"})
                if (auto r=d->run(sql,{},c,true); !r) return std::unexpected(r.error());
            for (const auto& [sql,want] : {std::pair{"PRAGMA synchronous",2LL},std::pair{"PRAGMA foreign_keys",1LL}})
            {
                auto r=d->run(sql,{},c,true);
                if (!r) return std::unexpected(r.error());
                if (r->values.size()!=1 || r->values[0].size()!=1 || r->values[0][0]!=Value(static_cast<std::int64_t>(want)))
                    return std::unexpected(fail(Errc::connect));
            }
            return detail_session(std::move(d));
        }
        catch (...) { return std::unexpected(fail(Errc::internal)); }
    }
}
