#include "http_dns_fixture.hpp"

#include <dlfcn.h>
#include <netdb.h>

#include <condition_variable>
#include <cstring>
#include <mutex>

namespace
{
    // Interposition действует только внутри тестового executable Linux.
    // Никаких LD_PRELOAD, изменения /etc/hosts или DNS сервера пользователя.
    // POSIX dlsym позволяет получить адрес следующего getaddrinfo в libc.
    using Lookup = int (*)(const char*, const char*, const addrinfo*, addrinfo**);
    Lookup system_lookup() noexcept
    {
        static const auto real = reinterpret_cast<Lookup>(dlsym(RTLD_NEXT, "getaddrinfo"));
        return real;
    }

    struct State
    {
        std::mutex mutex;
        std::condition_variable cv;
        qxs::test::dns::Answer answer = qxs::test::dns::Answer::first;
        bool entered = false;
    };

    State& state()
    {
        static State value;
        return value;
    }
}

namespace qxs::test::dns
{
    void set(Answer answer)
    {
        auto& s = state();
        {
            std::lock_guard lock(s.mutex);
            s.answer = answer;
            s.entered = false;
        }
        s.cv.notify_all();
    }

    bool wait_blocked(std::chrono::milliseconds timeout)
    {
        auto& s = state();
        std::unique_lock lock(s.mutex);
        return s.cv.wait_for(lock, timeout, [&] { return s.entered; });
    }

    void release() { set(Answer::first); }
}

// Net::DnsResolver использует системный getaddrinfo через Boost.Asio.
// Для одного тестового DNS-имени возвращаем контролируемые ответы.
// Все остальные имена, в том числе localhost в TLS tests и числовые
// CONNECT_TO targets, идут в настоящую libc без изменений.
extern "C" int getaddrinfo(const char* node, const char* service,
                           const addrinfo* hints, addrinfo** result)
{
    const auto real = system_lookup();
    if (!real) return EAI_FAIL;
    if (!node || (std::strcmp(node, "qxs-fixture.example") != 0 &&
                  std::strcmp(node, "qxs-fixture.example.") != 0))
        return real(node, service, hints, result);

    try
    {
        using qxs::test::dns::Answer;
        auto& s = state();
        Answer answer;
        {
            std::unique_lock lock(s.mutex);
            if (s.answer == Answer::blocked)
            {
                s.entered = true;
                s.cv.notify_all();
                // Имитируем физически незавершившийся системный lookup.
                // Логическая отмена Net/HTTP не должна ждать этого CV.
                s.cv.wait(lock, [&] { return s.answer != Answer::blocked; });
            }
            answer = s.answer;
        }
        addrinfo numeric{};
        if (hints) numeric = *hints;
        numeric.ai_flags |= AI_NUMERICHOST;
        numeric.ai_flags &= ~AI_CANONNAME;
        const auto first = answer == Answer::second ? "127.0.0.2" : "127.0.0.1";
        const auto rc = real(first, service, &numeric, result);
        if (rc != 0 || answer != Answer::mixed) return rc;
        addrinfo* second = nullptr;
        const auto second_rc = real("127.0.0.2", service, &numeric, &second);
        if (second_rc != 0)
        {
            freeaddrinfo(*result);
            *result = nullptr;
            return second_rc;
        }
        // В Linux/glibc freeaddrinfo освобождает каждую запись цепочки.
        // Обе цепочки выделены тем же настоящим getaddrinfo. Не смешиваем
        // собственный malloc/new с механизмом освобождения libc.
        auto* tail = *result;
        while (tail->ai_next) tail = tail->ai_next;
        tail->ai_next = second;
        return 0;
    }
    catch (...) { return EAI_MEMORY; }
}
