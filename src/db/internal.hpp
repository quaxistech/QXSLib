#pragma once
#include <qxs/db/db.hpp>
#include <algorithm>
#include <cmath>
#include <limits>

namespace qxs::db::detail
{
    inline Failure fail(Errc e, bool uncertain = false) noexcept
    { return {make_error_code(e), 0, {}, uncertain}; }
    enum class Tx { idle, active, failed, unknown };
    class Driver
    {
    public:
        explicit Driver(Limits limits) : limits_(limits) {}
        virtual ~Driver() = default;
        virtual Backend backend() const noexcept = 0;
        virtual bool file_backed_sqlite() const noexcept { return false; }
        virtual Tx status() const noexcept = 0;
        virtual void poison() noexcept = 0;
        virtual Outcome<Rows> run(std::string_view, const Parameters&, Control, bool internal, bool read_only = false) = 0;
        // PostgreSQL очищает session-local state при следующем checkout.
        // SQLite ограничивает изменение состояния authorizer-ом.
        virtual Outcome<void> reset(Control) = 0;
        const Limits limits_;
    };
    inline bool nul(std::string_view s) noexcept { return s.find('\0') != s.npos; }
    inline bool valid_limits(const Limits& l) noexcept
    {
        return l.sql_bytes && l.sql_bytes <= 16U*1024*1024 && l.parameters && l.parameters <= 32766 &&
            l.parameter_bytes && l.parameter_bytes <= 64U*1024*1024 && l.rows && l.rows <= 1000000 &&
            l.columns && l.columns <= 2000 && l.result_bytes && l.result_bytes <= 256U*1024*1024;
    }
    inline Outcome<void> validate(const Limits& l, std::string_view sql, const Parameters& p, Control c)
    {
        if (auto r = check(c); !r) return r;
        if (sql.empty() || nul(sql)) return std::unexpected(fail(Errc::invalid_argument));
        if (sql.size() > l.sql_bytes || p.size() > l.parameters) return std::unexpected(fail(Errc::limit));
        std::size_t left = l.parameter_bytes;
        for (const auto& v : p)
        {
            const auto size = std::visit([](const auto& x) -> std::size_t {
                using T = std::decay_t<decltype(x)>;
                if constexpr (std::is_same_v<T,std::string> || std::is_same_v<T,Blob>) return x.size();
                else return sizeof(T);
            }, v);
            if (size > left) return std::unexpected(fail(Errc::limit));
            left -= size;
            if (auto d = std::get_if<double>(&v); d && !std::isfinite(*d))
                return std::unexpected(fail(Errc::invalid_argument));
        }
        return {};
    }
    // Учитываем не только байты payload, но и элементы контейнеров.
    inline bool charge(std::size_t& left, std::size_t n) noexcept
    { if (n > left) return false; left -= n; return true; }
}
namespace qxs::db { Session detail_session(std::unique_ptr<detail::Driver>); }
