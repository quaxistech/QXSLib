#include "service.hpp"
#include <qxs/cli.hpp>
#include <qxs/config.hpp>
#include <qxs/log.hpp>
#include <qxs/version.hpp>
#include <CLI/CLI.hpp>
#include <array>
#include <iostream>

namespace
{
    // Весь config — данные, не программа. Строгий schema допускает только
    // перечисленные поля; вложенные неизвестные поля также не допускаются.
    qxs::Result<qxs::example::Settings> settings(const std::string& path)
    {
        auto o=qxs::load_config(path);
        if (!o) return std::unexpected(o.error());
        constexpr std::array rules{
            qxs::FieldRule{"port",qxs::FieldType::integer},
            qxs::FieldRule{"ledger_path",qxs::FieldType::string},
            qxs::FieldRule{"journal_path",qxs::FieldType::string},
            qxs::FieldRule{"key_file",qxs::FieldType::string},
            qxs::FieldRule{"postgres_socket",qxs::FieldType::string,false},
            qxs::FieldRule{"postgres_port",qxs::FieldType::integer,false},
            qxs::FieldRule{"postgres_database",qxs::FieldType::string,false},
            qxs::FieldRule{"postgres_user",qxs::FieldType::string,false}};
        auto valid=qxs::validate_fields(*o,rules);
        if (!valid) return std::unexpected(valid.error().code);
        qxs::example::Settings s;
        auto port=qxs::integer_as_uint64(o->at("port"),0,65535);
        if (!port) return std::unexpected(port.error());
        s.port=static_cast<std::uint16_t>(*port);
        auto copy=[&](const char* name,std::string& field){
            if (const auto* v=o->if_contains(name))
            { const auto& text=v->as_string();field.assign(text.data(),text.size()); }
        };
        copy("ledger_path",s.ledger_path);copy("journal_path",s.journal_path);copy("key_file",s.key_file);
        copy("postgres_socket",s.postgres_socket);copy("postgres_database",s.postgres_database);copy("postgres_user",s.postgres_user);
        if (const auto* v=o->if_contains("postgres_port"))
        {
            auto pp=qxs::integer_as_uint64(*v,1,65535);
            if (!pp) return std::unexpected(pp.error());
            s.postgres_port=static_cast<std::uint16_t>(*pp);
        }
        if (auto v=qxs::example::validate(s);!v) return std::unexpected(v.error());
        return s;
    }
}
int main(int argc,char** argv)
{
    try
    {
        CLI::App app{"QXSLib loopback integration example"};
        qxs::cli::ServiceOptions options;
        if (!qxs::cli::configure_service(app,options,"qxs-example-service",qxs::version())) return 1;
        const auto parsed=qxs::cli::parse(app,argc,argv,std::cout,std::cerr);
        if (!parsed.run) return parsed.exit_code;
        auto s=settings(options.config);
        if (!s) { std::cerr<<"Invalid configuration\n";return 1; }
        auto key=qxs::example::load_key(*s);
        if (!key) { std::cerr<<"Invalid secret file\n";return 1; }
        // Никаких DB open, migrations, threads, bind или записи при check.
        if (options.check_config) { std::cout<<"Configuration OK\n";return 0; }
        const std::array watched{qxs::process::Signal::interrupt,qxs::process::Signal::terminate};
        auto signals=qxs::process::Signals::create(watched);
        if (!signals) return 1;
        // Log может создавать свои worker threads, поэтому после Signals.
        auto context=qxs::LogContext::create();
        if (!context) return 1;
        auto logger=(*context)->create_logger("example.service");
        if (!logger) return 1;
        auto result=qxs::example::run(*s,*key,**signals,[&](std::uint16_t port){
            (void)logger->log(qxs::LogLevel::info,"service_started",qxs::PublicText("Loopback listener started"));
            std::cout<<"PORT "<<port<<std::endl;
        });
        (void)logger->log(result?qxs::LogLevel::info:qxs::LogLevel::error,"service_stopped",qxs::PublicText("Service lifecycle completed"));
        const auto stats=(*context)->shutdown();
        return result && stats.final_flush_errors==0 && stats.backend_errors==0 ? 0:1;
    }
    catch (...) { std::cerr<<"Service failure\n";return 1; }
}
