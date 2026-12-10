#include <qxs/metrics.hpp>
#include <algorithm>
#include <functional>
#include <limits>
#include <mutex>
#include <string_view>

namespace qxs::metrics
{
    namespace detail
    {
        struct State
        {
            explicit State(Options o) : options(o) { samples.reserve(o.series); }
            const Options options;
            mutable std::mutex mutex;
            std::vector<Sample> samples;
        };
    }
    namespace
    {
        auto ec(std::errc e) noexcept { return std::make_error_code(e); }
        bool name(std::string_view s, bool label)
        {
            if (s.empty() || s.size() > 96 || s.starts_with("__")) return false;
            for (std::size_t i = 0; i < s.size(); ++i)
            {
                const char c = s[i];
                if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' ||
                    (!label && c == ':') || (i > 0 && c >= '0' && c <= '9'))) return false;
            }
            return true;
        }
        // Строгий ASCII профиль: не выдаём некорректный UTF-8/контрольные
        // символы. Перевод строки допускается и экранируется по Prometheus.
        bool text(std::string_view s, std::size_t limit)
        {
            return s.size() <= limit && std::all_of(s.begin(), s.end(), [](char c){ return c == '\n' || (c >= ' ' && c <= '~'); });
        }
        bool valid(Definition& d)
        {
            if (!name(d.name, false) || !text(d.help, 256) || d.help.empty() || d.labels.size() > 8 ||
                d.name.ends_with("_bucket") || d.name.ends_with("_sum") || d.name.ends_with("_count")) return false;
            if (d.kind == Kind::counter && !d.name.ends_with("_total")) return false;
            if (d.kind != Kind::counter && d.kind != Kind::gauge && d.kind != Kind::histogram) return false;
            if (d.kind == Kind::histogram)
            {
                if (d.buckets.empty() || d.buckets.size() > 32 ||
                    std::adjacent_find(d.buckets.begin(), d.buckets.end(), std::greater_equal<>{}) != d.buckets.end()) return false;
            }
            else if (!d.buckets.empty()) return false;
            std::sort(d.labels.begin(), d.labels.end());
            std::string_view previous;
            for (const auto& [key, value] : d.labels)
            {
                if (!name(key, true) || key == "le" || key == "quantile" || key == previous || !text(value, 128)) return false;
                previous = key;
            }
            return true;
        }
        bool schema(const Definition& a, const Definition& b)
        {
            if (a.kind != b.kind || a.help != b.help || a.buckets != b.buckets || a.labels.size() != b.labels.size()) return false;
            for (std::size_t i = 0; i < a.labels.size(); ++i) if (a.labels[i].first != b.labels[i].first) return false;
            return true;
        }
        std::string escape(std::string_view s, bool quote)
        {
            std::string out;
            for (char c : s)
            {
                if (c == '\n') out += "\\n";
                else { if (c == '\\' || (quote && c == '"')) out += '\\'; out += c; }
            }
            return out;
        }
        std::string labels(const Definition& d, std::string_view le = {})
        {
            if (d.labels.empty() && le.empty()) return {};
            std::string out = "{";
            for (const auto& [k, v] : d.labels)
            {
                if (out.size() > 1) out += ',';
                out += k; out += "=\""; out += escape(v, true); out += '"';
            }
            if (!le.empty()) { if (out.size() > 1) out += ','; out += "le=\""; out += le; out += '"'; }
            out += '}'; return out;
        }
    }
    Metric::Metric(std::shared_ptr<detail::State> s, std::size_t id) noexcept : state_(std::move(s)), id_(id) {}
    Result<void> Metric::increment(std::uint64_t n) const
    {
        if (!state_) return std::unexpected(ec(std::errc::invalid_argument));
        std::lock_guard lock(state_->mutex); auto& s = state_->samples[id_];
        if (s.definition.kind != Kind::counter) return std::unexpected(ec(std::errc::invalid_argument));
        if (n > UINT64_MAX - s.counter) return std::unexpected(ec(std::errc::value_too_large));
        s.counter += n; return {};
    }
    Result<void> Metric::set(std::int64_t n) const
    {
        if (!state_) return std::unexpected(ec(std::errc::invalid_argument));
        std::lock_guard lock(state_->mutex); auto& s = state_->samples[id_];
        if (s.definition.kind != Kind::gauge) return std::unexpected(ec(std::errc::invalid_argument));
        s.gauge = n; return {};
    }
    Result<void> Metric::add(std::int64_t n) const
    {
        if (!state_) return std::unexpected(ec(std::errc::invalid_argument));
        std::lock_guard lock(state_->mutex); auto& s = state_->samples[id_];
        if (s.definition.kind != Kind::gauge) return std::unexpected(ec(std::errc::invalid_argument));
        if ((n > 0 && s.gauge > INT64_MAX - n) || (n < 0 && s.gauge < INT64_MIN - n))
            return std::unexpected(ec(std::errc::value_too_large));
        s.gauge += n; return {};
    }
    Result<void> Metric::observe(std::uint64_t n) const
    {
        if (!state_) return std::unexpected(ec(std::errc::invalid_argument));
        std::lock_guard lock(state_->mutex); auto& s = state_->samples[id_];
        if (s.definition.kind != Kind::histogram) return std::unexpected(ec(std::errc::invalid_argument));
        if (s.count == UINT64_MAX || n > UINT64_MAX - s.sum) return std::unexpected(ec(std::errc::value_too_large));
        // Cumulative buckets <= count. Проверки count достаточно для
        // отсутствия переполнения каждого из buckets. Обновление атомарно.
        ++s.count; s.sum += n;
        for (std::size_t i = 0; i < s.cumulative.size(); ++i)
            if (n <= s.definition.buckets[i]) ++s.cumulative[i];
        return {};
    }
    Registry::Registry(std::shared_ptr<detail::State> s) noexcept : state_(std::move(s)) {}
    Result<std::unique_ptr<Registry>> Registry::create(Options o)
    {
        if (o.series == 0 || o.series > 4096 || o.exposition_bytes == 0 || o.exposition_bytes > 64 * 1024 * 1024)
            return std::unexpected(ec(std::errc::invalid_argument));
        try { return std::unique_ptr<Registry>(new Registry(std::make_shared<detail::State>(o))); }
        catch (const std::bad_alloc&) { return std::unexpected(ec(std::errc::not_enough_memory)); }
    }
    Result<Metric> Registry::add(Definition d)
    {
        if (!valid(d)) return std::unexpected(ec(std::errc::invalid_argument));
        try
        {
            std::lock_guard lock(state_->mutex);
            for (std::size_t i = 0; i < state_->samples.size(); ++i)
            {
                const auto& existing = state_->samples[i].definition;
                if (existing.name != d.name) continue;
                if (!schema(existing, d)) return std::unexpected(ec(std::errc::invalid_argument));
                if (existing.labels == d.labels) return Metric(state_, i);
            }
            if (state_->samples.size() >= state_->options.series) return std::unexpected(ec(std::errc::no_buffer_space));
            Sample s; s.cumulative.resize(d.buckets.size()); s.definition = std::move(d);
            const auto id = state_->samples.size(); state_->samples.push_back(std::move(s)); return Metric(state_, id);
        }
        catch (const std::bad_alloc&) { return std::unexpected(ec(std::errc::not_enough_memory)); }
    }
    Result<std::vector<Sample>> Registry::snapshot() const
    {
        try { std::lock_guard lock(state_->mutex); return state_->samples; }
        catch (const std::bad_alloc&) { return std::unexpected(ec(std::errc::not_enough_memory)); }
    }
    Result<std::string> Registry::prometheus() const
    {
        auto snap = snapshot(); if (!snap) return std::unexpected(snap.error());
        try
        {
            std::sort(snap->begin(), snap->end(), [](const Sample& a, const Sample& b){
                if (a.definition.name != b.definition.name) return a.definition.name < b.definition.name;
                return a.definition.labels < b.definition.labels;
            });
            std::string out;
            auto append = [&](const std::string& line) {
                if (line.size() > state_->options.exposition_bytes - out.size()) return false;
                out += line; return true;
            };
            const auto limit = std::unexpected(ec(std::errc::no_buffer_space));
            std::string_view previous;
            for (const auto& s : *snap)
            {
                const auto& d = s.definition;
                if (d.name != previous)
                {
                    const char* type = d.kind == Kind::counter ? "counter" : d.kind == Kind::gauge ? "gauge" : "histogram";
                    if (!append("# HELP " + d.name + " " + escape(d.help, false) + "\n") ||
                        !append("# TYPE " + d.name + " " + type + "\n")) return limit;
                    previous = d.name;
                }
                const auto l = labels(d);
                auto line = [&](std::string_view suffix, const std::string& ls, auto value) {
                    return append(d.name + std::string(suffix) + ls + " " + std::to_string(value) + "\n");
                };
                if (d.kind == Kind::counter) { if (!line("", l, s.counter)) return limit; }
                else if (d.kind == Kind::gauge) { if (!line("", l, s.gauge)) return limit; }
                else
                {
                    for (std::size_t i = 0; i < s.cumulative.size(); ++i)
                        if (!line("_bucket", labels(d, std::to_string(d.buckets[i])), s.cumulative[i])) return limit;
                    if (!line("_bucket", labels(d, "+Inf"), s.count) || !line("_sum", l, s.sum) || !line("_count", l, s.count)) return limit;
                }
            }
            return out;
        }
        catch (const std::bad_alloc&) { return std::unexpected(ec(std::errc::not_enough_memory)); }
    }
}
