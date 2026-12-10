#pragma once
#include <qxs/db/db.hpp>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <cstdlib>
#include <utility>
#include <unistd.h>

namespace test
{
    using namespace qxs::db;
    inline void require(bool yes, const char* why)
    { if (!yes) throw std::runtime_error(why); }
    // В Release assert отключён; эти проверки всегда выполняются.
    template<class T> T must(Outcome<T> r, const char* why)
    {
        if (!r)
        {
            std::cerr << why << ": " << r.error().code.message() << "; native=" << r.error().native_code
                << "; sqlstate=" << r.error().sqlstate.data() << '\n';
            throw std::runtime_error(why);
        }
        return std::move(*r);
    }
    inline void must(Outcome<void> r,const char* why)
    {
        if (!r) { std::cerr << why << ": " << r.error().code.message() << '\n'; throw std::runtime_error(why); }
    }
    template<class T> bool is_error(const Outcome<T>& r,Errc e)
    { return !r && r.error().code==make_error_code(e); }
    inline Control within(std::chrono::milliseconds timeout,std::stop_token stop={})
    { return {Control::Clock::now()+timeout,stop}; }
    inline const Value& scalar(const Rows& r)
    { require(r.values.size()==1 && r.values[0].size()==1,"scalar shape"); return r.values[0][0]; }
    struct TempDir
    {
        std::string path;
        TempDir()
        {
            char name[]="/tmp/qxslib-db-XXXXXX";
            const char* result=::mkdtemp(name); require(result!=nullptr,"mkdtemp"); path=result;
        }
        ~TempDir() { std::error_code e; std::filesystem::remove_all(path,e); }
        TempDir(const TempDir&)=delete;
        TempDir& operator=(const TempDir&)=delete;
    };
}
