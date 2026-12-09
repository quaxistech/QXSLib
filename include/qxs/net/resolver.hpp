#pragma once

#include <qxs/net/control.hpp>
#include <qxs/net/endpoint.hpp>

#include <boost/asio/any_io_executor.hpp>

#include <functional>
#include <memory>

namespace qxs::net
{
    namespace detail
    {
        struct DnsState;
    }

    // ========================================================
    // Асинхронный системный DNS resolver.
    //
    // Не владеет io_context.
    // Не запускает собственных рабочих потоков приложения.
    //
    // Использует executor, предоставленный потребителем.
    //
    // Копии DnsResolver разделяют общий admission limit.
    //
    // Каждая операция имеет отдельный resolver и strand,
    // поэтому отмена одного DNS-запроса не отменяет другие.
    // ========================================================

    class DnsResolver final
    {
    public:

        // std::move_only_function появился в C++23.
        //
        // В отличие от std::function он допускает callbacks,
        // которые владеют некопируемыми объектами.
        //
        // Например, lambda может захватить unique_ptr.
        //
        // Мы не требуем копируемости completion handler,
        // поскольку передаём его во владение одной операции.
        using Handler =
            std::move_only_function<
                void(Result<ResolvedEndpoint>)
            >;

        [[nodiscard]]
        static Result<DnsResolver> create(
            boost::asio::any_io_executor executor,
            std::size_t max_inflight = 64
        );

        DnsResolver(const DnsResolver&) = default;

        DnsResolver& operator=(const DnsResolver&) = default;

        // ====================================================
        // Запуск асинхронной операции.
        //
        // Возвращаемый Result<void> относится к admission.
        //
        // Успех:
        // операция принята, результат поступит в handler.
        //
        // Ошибка:
        // операция не принята, handler не вызывается.
        //
        // Handler выполняется на strand операции.
        //
        // Он не вызывается непосредственно на стеке
        // вызывающего async_resolve потока.
        //
        // Разные операции могут завершаться параллельно.
        //
        // Executor и его execution_context должны
        // существовать до полного завершения операций.
        // ====================================================

        [[nodiscard]]
        Result<void> async_resolve(
            const Url& url,
            const EndpointPolicy& policy,
            Deadline deadline,
            std::stop_token stop,
            Handler handler
        ) const;

        // Количество занятых слотов admission.
        //
        // Включает операции, логически отменённые,
        // но ещё не освободившие фоновые ресурсы.
        [[nodiscard]]
        std::size_t inflight() const noexcept;

    private:

        explicit DnsResolver(
            std::shared_ptr<detail::DnsState> state
        ) noexcept;

        std::shared_ptr<detail::DnsState> state_;
    };
}
