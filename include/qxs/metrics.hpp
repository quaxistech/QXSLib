#pragma once

#include <qxs/result.hpp>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace qxs::metrics
{
    enum class Kind { counter, gauge, histogram };
    using Labels = std::vector<std::pair<std::string, std::string>>;
    struct Definition
    {
        std::string name;
        std::string help;
        Kind kind = Kind::counter;
        Labels labels;
        // Целые неотрицательные величины, в единицах имени метрики.
        // Например duration_microseconds: 100, 1000, 10000. +Inf implicit.
        std::vector<std::uint64_t> buckets;
    };
    struct Sample
    {
        Definition definition;
        std::uint64_t counter = 0;
        std::int64_t gauge = 0;
        std::uint64_t count = 0, sum = 0;
        std::vector<std::uint64_t> cumulative;
    };
    namespace detail { struct State; }
    // Handle сохраняет State даже после уничтожения Registry. Метрики не
    // удаляются и не переиспользуют id; cardinality контролируется при add.
    class Metric final
    {
    public:
        [[nodiscard]] Result<void> increment(std::uint64_t = 1) const;
        [[nodiscard]] Result<void> set(std::int64_t) const;
        [[nodiscard]] Result<void> add(std::int64_t) const;
        [[nodiscard]] Result<void> observe(std::uint64_t) const;
    private:
        friend class Registry;
        Metric(std::shared_ptr<detail::State>, std::size_t) noexcept;
        std::shared_ptr<detail::State> state_;
        std::size_t id_;
    };
    struct Options
    {
        std::size_t series = 256;
        std::size_t exposition_bytes = 16 * 1024 * 1024;
    };
    class Registry final
    {
    public:
        [[nodiscard]] static Result<std::unique_ptr<Registry>> create(Options = {});
        Registry(const Registry&) = delete;
        Registry& operator=(const Registry&) = delete;
        // Одна family имеет один kind, help, schema labels и buckets.
        // Повторная идентичная регистрация возвращает существующий handle.
        [[nodiscard]] Result<Metric> add(Definition);
        [[nodiscard]] Result<std::vector<Sample>> snapshot() const;
        // Prometheus text 0.0.4. Согласованный snapshot, форматирование
        // вне mutex. Ошибка размера не возвращает частичный exposition.
        [[nodiscard]] Result<std::string> prometheus() const;
    private:
        explicit Registry(std::shared_ptr<detail::State>) noexcept;
        std::shared_ptr<detail::State> state_;
    };
}
