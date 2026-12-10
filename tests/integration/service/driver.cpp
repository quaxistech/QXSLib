#include "service.hpp"
#include <array>
#include <charconv>
#include <iostream>
#include <string_view>

// Тестовый launcher без JSON/CLI/Log для TSan. Использует тот же service.cpp,
// не подменяет сетевые компоненты, DB, runtime или журнал заглушками.
int main(int argc,char** argv)
{
    try
    {
        if (argc!=4 && argc!=6) return 2;
        qxs::example::Settings s;
        s.journal_path=argv[1]; s.key_file=argv[2];
        if (argc==4) s.ledger_path=argv[3];
        else
        {
            s.postgres_socket=argv[3];
            const std::string_view port=argv[4]; unsigned p=0;
            const auto v=std::from_chars(port.data(),port.data()+port.size(),p);
            if (v.ec!=std::errc{} || v.ptr!=port.data()+port.size() || p==0 || p>65535) return 2;
            s.postgres_port=static_cast<std::uint16_t>(p); s.postgres_user=argv[5];
        }
        if (!qxs::example::validate(s)) return 2;
        auto key=qxs::example::load_key(s); if (!key) return 2;
        const std::array watched{qxs::process::Signal::interrupt,qxs::process::Signal::terminate};
        auto signals=qxs::process::Signals::create(watched); if (!signals) return 2;
        auto result=qxs::example::run(s,*key,**signals,[](std::uint16_t p){std::cout<<"PORT "<<p<<std::endl;});
        if (!result) { std::cerr<<"Integration service failed: "<<result.error().message()<<'\n';return 1; }
        return 0;
    }
    catch (...) { std::cerr<<"Integration driver failed\n";return 1; }
}
