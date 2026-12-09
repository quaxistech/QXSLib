#pragma once

#include <chrono>
#include <string_view>

namespace qxs::test::dns
{
    // Тестовая подмена только системного DNS для выделенного имени.
    // TCP, TLS, libcurl, Net::DnsResolver и EndpointPolicy остаются реальными.
    inline constexpr std::string_view hostname = "qxs-fixture.example";
    enum class Answer { first, second, mixed, blocked };
    void set(Answer answer);
    bool wait_blocked(std::chrono::milliseconds timeout);
    void release();
}
