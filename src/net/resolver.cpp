#include <qxs/net/resolver.hpp>
#include <qxs/net/error.hpp>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/error.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/strand.hpp>
#include <boost/system/system_error.hpp>

#include <atomic>
#include <array>
#include <new>
#include <optional>
#include <utility>

namespace qxs::net
{
    namespace asio = boost::asio;

    using Resolver = asio::ip::tcp::resolver;

    namespace detail
    {
        // ====================================================
        // Общее состояние resolver.
        //
        // Не содержит изменяемой таблицы всех операций.
        //
        // Каждая операция самостоятельно владеет своим
        // временем жизни через shared_ptr.
        // ====================================================

        struct DnsState
        {
            DnsState(
                asio::any_io_executor ex,
                std::size_t maximum
            )
                : executor(std::move(ex)),
                  limit(maximum)
            {
            }

            const asio::any_io_executor executor;

            const std::size_t limit;

            std::atomic<std::size_t> active{0};
        };
    }

    namespace
    {
        using detail::DnsState;

        using ResolveResult =
            Result<ResolvedEndpoint>;

        std::error_code err(std::errc code) noexcept
        {
            return std::make_error_code(code);
        }

        // ====================================================
        // RAII-резервация слота.
        //
        // Слот необходимо получить ДО вызова asio::post().
        //
        // Иначе при остановленном или перегруженном executor
        // можно было бы разместить неограниченное количество
        // ожидающих задач запуска DNS.
        // ====================================================

        class Admission final
        {
        public:

            explicit Admission(
                std::shared_ptr<DnsState> state
            ) noexcept
                : state_(std::move(state))
            {
                auto count = state_->active.load(
                    std::memory_order_relaxed
                );

                while (count < state_->limit)
                {
                    // compare_exchange_weak:
                    //
                    // Если значение active всё ещё равно count,
                    // увеличиваем его на единицу атомарно.
                    //
                    // Если другой поток изменил active,
                    // count получает актуальное значение.
                    //
                    // Цикл повторяет попытку, если свободный
                    // слот ещё существует.
                    if (state_->active.compare_exchange_weak(
                            count,
                            count + 1,
                            std::memory_order_relaxed))
                    {
                        held_ = true;

                        break;
                    }
                }
            }

            Admission(const Admission&) = delete;

            // Передаём владение слотом другому объекту.
            //
            // std::exchange одновременно получает старое
            // значение и устанавливает новое.
            //
            // После перемещения старый объект больше
            // не должен освобождать слот.
            Admission(Admission&& other) noexcept
                : state_(std::move(other.state_)),
                  held_(std::exchange(other.held_, false))
            {
            }

            ~Admission()
            {
                if (held_)
                {
                    state_->active.fetch_sub(
                        1,
                        std::memory_order_relaxed
                    );
                }
            }

            [[nodiscard]]
            bool held() const noexcept
            {
                return held_;
            }

        private:

            std::shared_ptr<DnsState> state_;

            bool held_ = false;
        };

        // ====================================================
        // Преобразование активного исключения.
        //
        // Вызывать только из catch-блока.
        //
        // Boost.System предоставляет преобразование
        // в std::error_code с сохранением категории.
        //
        // Не включаем exception.what() в ошибки или логи.
        // ====================================================

        std::error_code exception_code() noexcept
        {
            try
            {
                throw;
            }
            catch (const std::bad_alloc&)
            {
                return err(std::errc::not_enough_memory);
            }
            catch (const boost::system::system_error& e)
            {
                return static_cast<std::error_code>(
                    e.code()
                );
            }
            catch (const std::system_error& e)
            {
                return e.code();
            }
            catch (...)
            {
                return err(std::errc::io_error);
            }
        }

        // Предварительное объявление Job необходимо,
        // поскольку StopPost использует weak_ptr<Job>.
        struct Job;

        struct StopPost
        {
            std::weak_ptr<Job> job;

            void operator()() const noexcept;
        };

        // ====================================================
        // Одна асинхронная DNS-операция.
        //
        // enable_shared_from_this позволяет получить
        // shared_ptr на текущий объект, уже управляемый
        // существующим shared_ptr.
        //
        // Запрещено создавать shared_ptr<Job>(this):
        // это создало бы независимый control block
        // и привело к повторному удалению объекта.
        // ====================================================

        struct Job final
            : std::enable_shared_from_this<Job>
        {
            Job(
                Admission slot,
                asio::any_io_executor executor,
                const Url& input,
                const EndpointPolicy& rules,
                Deadline end,
                std::stop_token token,
                DnsResolver::Handler completion
            )
                : admission(std::move(slot)),
                  strand(asio::make_strand(executor)),
                  resolver(strand),
                  timer(strand),
                  url(input),
                  policy(rules),
                  deadline(end),
                  stop(token),
                  handler(std::move(completion))
            {
            }

            // =================================================
            // Порядок объявления членов имеет значение.
            //
            // C++ уничтожает члены класса в порядке,
            // обратном порядку их объявления.
            //
            // Admission объявлен первым, поэтому освобождается
            // последним — после уничтожения ресурсов Job.
            // =================================================

            Admission admission;

            asio::strand<asio::any_io_executor> strand;

            Resolver resolver;

            asio::steady_timer timer;

            // Собственные копии данных.
            //
            // После возврата async_resolve вызывающий код
            // может уничтожить исходный URL и policy.
            const Url url;

            const EndpointPolicy policy;

            const Deadline deadline;

            const std::stop_token stop;

            DnsResolver::Handler handler;

            // std::stop_callback нельзя копировать
            // или перемещать.
            //
            // optional позволяет создать регистрацию
            // непосредственно внутри уже существующего Job.
            std::optional<
                std::stop_callback<StopPost>
            > registration;

            // Все обращения к done выполняются на strand.
            //
            // Поэтому atomic для этого флага не нужен.
            bool done = false;

            // =================================================
            // Единственная точка логического завершения.
            //
            // Может быть вызвана:
            //
            // - результатом DNS;
            // - истечением дедлайна;
            // - явной отменой;
            // - ошибкой инициализации;
            // - быстрым путём IP literal.
            //
            // Повторные вызовы ничего не делают.
            // =================================================

            void finish(ResolveResult result)
            {
                if (done)
                {
                    return;
                }

                done = true;

                // stop_callback может быть вызван на другом
                // потоке.
                //
                // Сначала снимаем регистрацию, затем
                // отменяем фоновые операции.
                registration.reset();

                // cancel() не уничтожает handler уже начатой
                // асинхронной операции.
                //
                // Захваченный shared_ptr удерживает Job
                // до фактического завершения обработчика.
                try
                {
                    resolver.cancel();
                }
                catch (...)
                {
                    if (result)
                    {
                        result = std::unexpected(
                            exception_code()
                        );
                    }
                }

                try
                {
                    static_cast<void>(timer.cancel());
                }
                catch (...)
                {
                    if (result)
                    {
                        result = std::unexpected(
                            exception_code()
                        );
                    }
                }

                // После перемещения Job больше не владеет
                // исходным пользовательским callback.
                auto completion = std::move(handler);

                // Намеренно выполняется вне try/catch
                // подготовки результата.
                //
                // Исключение пользовательского handler
                // нельзя ошибочно классифицировать
                // как сетевую ошибку DNS.
                completion(std::move(result));
            }

            // =================================================
            // Обработчик монотонного таймера.
            // =================================================

            void on_timer(
                const boost::system::error_code& error
            )
            {
                if (done ||
                    error == asio::error::operation_aborted)
                {
                    return;
                }

                if (stop.stop_requested())
                {
                    finish(
                        std::unexpected(
                            err(std::errc::operation_canceled)
                        )
                    );
                }
                else if (error)
                {
                    finish(
                        std::unexpected(
                            static_cast<std::error_code>(error)
                        )
                    );
                }
                else
                {
                    finish(
                        std::unexpected(
                            err(std::errc::timed_out)
                        )
                    );
                }
            }

            // =================================================
            // Проверка результата DNS.
            //
            // Ограничиваем число сырых записей,
            // а не только число уникальных IP.
            // =================================================

            ResolveResult validate_results(
                const Resolver::results_type& results
            )
            {
                if (results.size() >
                    max_resolved_endpoints)
                {
                    return std::unexpected(
                        make_error_code(
                            Errc::too_many_endpoints
                        )
                    );
                }

                // std::array имеет фиксированную ёмкость.
                //
                // Мы не создаём динамический буфер,
                // размер которого определяется
                // произвольным DNS-ответом.
                std::array<
                    TcpEndpoint,
                    max_resolved_endpoints
                > candidates{};

                std::size_t count = 0;

                for (const auto& entry : results)
                {
                    candidates[count++] = entry.endpoint();
                }

                // std::span содержит только используемую
                // часть фиксированного массива.
                return approve_endpoints(
                    url,
                    policy,
                    std::span(candidates.data(), count)
                );
            }

            // =================================================
            // Обработчик завершения системного resolver.
            // =================================================

            void on_resolve(
                const boost::system::error_code& error,
                const Resolver::results_type& results
            )
            {
                if (done)
                {
                    // Логическая отмена или тайм-аут
                    // могли завершить операцию раньше.
                    return;
                }

                ResolveResult result =
                    std::unexpected(
                        err(std::errc::io_error)
                    );

                try
                {
                    if (
                        auto checked =
                            check_operation(deadline, stop);
                        !checked
                    )
                    {
                        result = std::unexpected(
                            checked.error()
                        );
                    }
                    else if (error)
                    {
                        result = std::unexpected(
                            static_cast<std::error_code>(
                                error
                            )
                        );
                    }
                    else
                    {
                        result = validate_results(results);
                    }
                }
                catch (...)
                {
                    result = std::unexpected(
                        exception_code()
                    );
                }

                // Повторно проверяем дедлайн и отмену
                // после подготовки результата.
                //
                // Даже если DNS завершился успешно,
                // операция могла превысить общий дедлайн.
                if (
                    auto checked =
                        check_operation(deadline, stop);
                    !checked
                )
                {
                    result = std::unexpected(
                        checked.error()
                    );
                }

                finish(std::move(result));
            }

            // =================================================
            // Запуск Job на его strand.
            // =================================================

            void start()
            {
                // optional<expected<...>> здесь имеет
                // две независимые семантики.
                //
                // nullopt:
                // асинхронная операция запущена.
                //
                // expected со значением:
                // результат готов немедленно.
                //
                // expected с ошибкой:
                // операция завершилась ошибкой
                // ещё до запуска DNS.
                std::optional<ResolveResult> immediate;

                try
                {
                    immediate = begin();
                }
                catch (...)
                {
                    immediate = ResolveResult(
                        std::unexpected(
                            exception_code()
                        )
                    );
                }

                if (immediate)
                {
                    finish(std::move(*immediate));
                }
            }

            std::optional<ResolveResult> begin()
            {
                // Проверяем состояние до обращения
                // к системному resolver.
                if (
                    auto checked =
                        check_operation(deadline, stop);
                    !checked
                )
                {
                    return ResolveResult(
                        std::unexpected(
                            checked.error()
                        )
                    );
                }

                if (auto checked = policy.check_url(url);
                    !checked)
                {
                    return ResolveResult(
                        std::unexpected(
                            checked.error()
                        )
                    );
                }

                // =============================================
                // Быстрый путь IP literal.
                //
                // Никакого DNS lookup.
                // Но общая политика IP и порта сохраняется.
                // =============================================

                if (url.literal())
                {
                    const std::array candidates
                    {
                        TcpEndpoint(
                            *url.literal(),
                            url.port()
                        )
                    };

                    auto result = approve_endpoints(
                        url,
                        policy,
                        candidates
                    );

                    if (
                        auto checked =
                            check_operation(deadline, stop);
                        !checked
                    )
                    {
                        return ResolveResult(
                            std::unexpected(
                                checked.error()
                            )
                        );
                    }

                    return result;
                }

                // =============================================
                // Регистрация отмены.
                //
                // weak_ptr не создаёт цикл владения:
                //
                // Job -> stop_callback -> Job.
                //
                // Если token уже отменён, callback может
                // выполниться прямо внутри emplace().
                //
                // Но StopPost только отправляет задачу
                // на strand через post(), не выполняя
                // finish() непосредственно.
                // =============================================

                registration.emplace(
                    stop,
                    StopPost{weak_from_this()}
                );

                // Используем общий абсолютный дедлайн.
                // Не запускаем новый относительный timeout.
                timer.expires_at(
                    deadline.time_point()
                );

                timer.async_wait(
                    asio::bind_executor(
                        strand,
                        [self = shared_from_this()](
                            auto error
                        )
                        {
                            self->on_timer(error);
                        }
                    )
                );

                // =============================================
                // Подготовка DNS query.
                //
                // Завершающая точка подавляет добавление
                // search suffix из resolv.conf.
                //
                // Для localhost используем стандартное имя
                // NSS/hosts.
                //
                // numeric_service запрещает поиск имени
                // сервиса через /etc/services.
                // =============================================

                const auto host =
                    url.host() == "localhost"
                        ? url.host()
                        : url.host() + ".";

                const auto service =
                    std::to_string(url.port());

                resolver.async_resolve(
                    host,
                    service,
                    Resolver::numeric_service,

                    asio::bind_executor(
                        strand,

                        [self = shared_from_this()](
                            auto error,
                            auto results
                        )
                        {
                            self->on_resolve(
                                error,
                                results
                            );
                        }
                    )
                );

                // DNS и deadline timer запущены.
                //
                // Результат будет обработан позднее.
                return std::nullopt;
            }
        };

        // ====================================================
        // Мост между std::stop_token и Boost.Asio.
        // ====================================================

        void StopPost::operator()() const noexcept
        {
            // stop_source::request_stop() выполняет callbacks
            // синхронно на произвольном потоке.
            //
            // Нельзя напрямую вызывать resolver.cancel()
            // с этого потока: resolver принадлежит strand.
            //
            // post() переносит выполнение отмены
            // в правильный executor.
            if (const auto current = job.lock())
            {
                try
                {
                    asio::post(
                        current->strand,

                        [weak = job]
                        {
                            if (const auto active =
                                    weak.lock())
                            {
                                active->finish(
                                    std::unexpected(
                                        err(
                                            std::errc::
                                                operation_canceled
                                        )
                                    )
                                );
                            }
                        }
                    );
                }
                catch (...)
                {
                    // std::stop_callback не должен
                    // выбрасывать исключения.
                    //
                    // Если post() не смог выделить память,
                    // stop_token всё равно остаётся
                    // в отменённом состоянии.
                    //
                    // DNS handler или deadline timer
                    // обнаружит отмену при обработке.
                }
            }
        }
    }

    // ========================================================
    // Публичный интерфейс DnsResolver.
    // ========================================================

    DnsResolver::DnsResolver(
        std::shared_ptr<detail::DnsState> state
    ) noexcept
        : state_(std::move(state))
    {
    }

    Result<DnsResolver> DnsResolver::create(
        asio::any_io_executor executor,
        std::size_t max_inflight
    )
    {
        if (!executor ||
            max_inflight == 0 ||
            max_inflight > 1024)
        {
            return std::unexpected(
                err(std::errc::invalid_argument)
            );
        }

        try
        {
            return DnsResolver(
                std::make_shared<detail::DnsState>(
                    std::move(executor),
                    max_inflight
                )
            );
        }
        catch (...)
        {
            return std::unexpected(
                exception_code()
            );
        }
    }

    Result<void> DnsResolver::async_resolve(
        const Url& url,
        const EndpointPolicy& policy,
        Deadline deadline,
        std::stop_token stop,
        Handler handler
    ) const
    {
        if (!handler)
        {
            return std::unexpected(
                err(std::errc::invalid_argument)
            );
        }

        // Резервируем слот до создания Job.
        Admission slot(state_);

        if (!slot.held())
        {
            return std::unexpected(
                err(std::errc::no_buffer_space)
            );
        }

        try
        {
            auto job = std::make_shared<Job>(
                std::move(slot),
                state_->executor,
                url,
                policy,
                deadline,
                stop,
                std::move(handler)
            );

            // post(), в отличие от dispatch(), не запускает
            // handler непосредственно на текущем стеке.
            asio::post(
                job->strand,

                [job]
                {
                    job->start();
                }
            );

            return {};
        }
        catch (...)
        {
            // Admission освобождается посредством RAII
            // при ошибке создания Job или post().
            return std::unexpected(
                exception_code()
            );
        }
    }

    std::size_t DnsResolver::inflight() const noexcept
    {
        return state_->active.load(
            std::memory_order_relaxed
        );
    }
}
