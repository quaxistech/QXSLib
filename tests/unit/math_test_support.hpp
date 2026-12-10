#pragma once
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <expected>

namespace qxs_test
{
    // В отличие от assert, проверка выполняется и в Release/NDEBUG.
    inline void require(bool ok,std::string_view label)
    { if (!ok) throw std::runtime_error(std::string(label)); }
    template<class T,class E>
    T take(std::expected<T,E> result,std::string_view label)
    {
        if (!result) throw std::runtime_error(std::string(label)+": "+result.error().message());
        return std::move(*result);
    }
    template<class E>
    void take(std::expected<void,E> result,std::string_view label)
    { if (!result) throw std::runtime_error(std::string(label)+": "+result.error().message()); }
    template<class T,class E>
    void error(const std::expected<T,E>& result,E expected,std::string_view label)
    { require(!result && result.error()==expected,label); }
    template<class F>
    int run(std::string_view name,F&& test)
    {
        try { test(); std::cout << name << ": OK\n"; return 0; }
        catch (const std::exception& e) { std::cerr << name << " failed: " << e.what() << '\n'; return 1; }
    }
}
