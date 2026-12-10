#pragma once
#include <qxs/result.hpp>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace test
{
    inline void check(bool ok, const char* message)
    {
        // assert отключён в Release; тесты должны быть одинаково строгими.
        if (!ok) throw std::runtime_error(message);
    }
    template<class T> T take(qxs::Result<T> r, const char* message)
    {
        if (!r) throw std::runtime_error(std::string(message) + ": " + r.error().message());
        return std::move(*r);
    }
    inline void ok(qxs::Result<void> r, const char* message)
    {
        if (!r) throw std::runtime_error(std::string(message) + ": " + r.error().message());
    }
    template<class Predicate> void until(Predicate predicate, const char* message)
    {
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!predicate())
        {
            if (std::chrono::steady_clock::now() >= limit) throw std::runtime_error(message);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    template<class F> int run(F f)
    {
        try { f(); return 0; }
        catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    }
}
