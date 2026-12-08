#include <qxs/error.hpp>
#include <qxs/filesystem.hpp>
#include <qxs/result.hpp>
#include <qxs/secrets.hpp>
#include <qxs/time.hpp>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
    namespace fs = std::filesystem;
    using namespace std::chrono;

    // В отличие от assert, проверка работает и при NDEBUG (Release).
    void check(bool condition, std::string_view message)
    {
        if (!condition)
        {
            throw std::runtime_error(std::string{message});
        }
    }

    // mkdtemp атомарно создаёт приватный каталог 0700.
    // Удаляем только собственные fixtures даже при исключении в тесте.
    class Fixture
    {
    public:
        Fixture()
        {
            char pattern[] = "/tmp/qxslib-test-XXXXXX";
            const char* created = ::mkdtemp(pattern);
            check(created != nullptr, "mkdtemp failed");
            path = created;
        }

        ~Fixture()
        {
            std::error_code ignored;
            fs::remove_all(path, ignored);
        }

        Fixture(const Fixture&) = delete;
        Fixture& operator=(const Fixture&) = delete;
        fs::path path;
    };

    void test_error()
    {
        const std::error_code code = qxs::Errc::unsafe_file;
        check(code == qxs::make_error_code(qxs::Errc::unsafe_file), "error conversion");
        check(code != qxs::make_error_code(qxs::Errc::invalid_timestamp), "distinct errors");
        check(std::string_view{code.category().name()} == "qxs.core", "error category");
        check(!code.message().empty(), "error message");
        check(code != std::make_error_code(std::errc::no_such_file_or_directory), "category collision");

        qxs::Result<int> ok{42};
        qxs::Result<void> failure{std::unexpected(code)};
        check(ok && *ok == 42 && !failure && failure.error() == code, "expected semantics");
    }

    void test_time()
    {
        const auto parsed = qxs::parse_utc_timestamp("2024-02-29T01:02:03.12+02:00");
        check(parsed.has_value(), "valid leap day");
        const auto formatted = qxs::format_utc_timestamp(*parsed);
        check(formatted && *formatted == "2024-02-28T23:02:03.120000Z", "offset conversion");

        const auto before_epoch = qxs::parse_utc_timestamp("1969-12-31T23:59:59.999999Z");
        check(before_epoch && before_epoch->time_since_epoch() == microseconds{-1}, "negative epoch");

        for (const auto* text : {"0001-01-01T00:00:00.000000Z", "9999-12-31T23:59:59.999999Z",
                                 "1969-12-31T23:59:59.999999Z"})
        {
            const auto time = qxs::parse_utc_timestamp(text);
            check(time.has_value(), "boundary parse");
            const auto roundtrip = qxs::format_utc_timestamp(*time);
            check(roundtrip && *roundtrip == text, "boundary roundtrip");
        }

        const auto lower = qxs::parse_utc_timestamp("1970-01-01t00:00:00z");
        check(lower && lower->time_since_epoch() == microseconds{0}, "lowercase RFC3339");

        const auto negative = qxs::parse_utc_timestamp("1970-01-01T00:00:00-01:30");
        check(negative && negative->time_since_epoch() == minutes{90}, "negative offset");

        for (const auto* text : {"", "2023-02-29T00:00:00Z", "2024-04-31T00:00:00Z",
            "2024-01-01T24:00:00Z", "2024-01-01T00:60:00Z", "2024-01-01T00:00:60Z",
            "2024-01-01T00:00:00", "2024-01-01T00:00:00-00:00", "2024-01-01T00:00:00+24:00",
            "2024-01-01T00:00:00+00:60", "2024-01-01T00:00:00.Z",
            "2024-01-01T00:00:00.1234567Z", "2024-01-01T00:00:00Z ",
            "0000-01-01T00:00:00Z", "0001-01-01T00:00:00+00:01",
            "9999-12-31T23:59:59-00:01"})
        {
            const auto bad = qxs::parse_utc_timestamp(text);
            check(!bad && bad.error() == qxs::Errc::invalid_timestamp, "reject invalid timestamp");
        }

        check(!qxs::format_utc_timestamp(qxs::UtcTime::max()), "format overflow");
        check(!qxs::checked_shift(qxs::UtcTime::max(), microseconds{1}), "positive overflow");
        check(!qxs::checked_shift(qxs::UtcTime::min(), microseconds{-1}), "negative overflow");

        const auto shifted = qxs::checked_shift(qxs::UtcTime{}, microseconds{-1});
        check(shifted && *shifted == *before_epoch, "valid shift");
    }

    void test_files()
    {
        Fixture fixture;
        const auto file = fixture.path / "data";

        const std::string payload{"a\0b", 3};
        check(qxs::atomic_write_file(file, payload).has_value(), "atomic create");

        const auto bytes = qxs::read_file(file, 3);
        check(bytes && *bytes == payload, "binary roundtrip");

        const auto small = qxs::read_file(file, 2);
        check(!small && small.error() == qxs::Errc::size_limit_exceeded, "size limit");

        check(qxs::atomic_write_file(file, "").has_value(), "atomic empty replacement");
        const auto empty = qxs::read_file(file, 0);
        check(empty && empty->empty(), "empty file");

        const std::string large(70000, 'x');
        check(qxs::atomic_write_file(file, large).has_value(), "multi-chunk write");
        const auto full = qxs::read_file(file, large.size());
        check(full && *full == large, "multi-chunk read");

        const auto missing = qxs::read_file(fixture.path / "missing", 10);
        check(!missing && missing.error() == std::errc::no_such_file_or_directory, "missing file");

        check(!qxs::read_file(fixture.path, 10), "directory rejected");
        check(!qxs::read_file(fs::path{std::string{"a\0b", 3}}, 10), "NUL path rejected");

        const auto link = fixture.path / "link";
        fs::create_symlink(file, link);
        check(!qxs::read_file(link, large.size()), "symlink rejected");

        check(qxs::atomic_write_file(link, "new").has_value(), "replace link without following");
        check(!fs::is_symlink(link), "link replaced");
        check(fs::file_size(file) == large.size(), "original target untouched");

        const auto fifo = fixture.path / "fifo";
        check(::mkfifo(fifo.c_str(), 0600) == 0, "mkfifo");
        check(!qxs::read_file(fifo, 10), "FIFO rejected without waiting");

        const auto target_dir = fixture.path / "directory";
        fs::create_directory(target_dir);
        check(!qxs::atomic_write_file(target_dir, "bad"), "cannot replace directory");
        check(fs::is_directory(target_dir), "directory preserved");

        constexpr auto foreign = fs::perms::group_all | fs::perms::others_all;
        check((fs::status(file).permissions() & foreign) == fs::perms::none, "private write mode");

        for (const auto& entry : fs::directory_iterator(fixture.path))
        {
            check(!entry.path().filename().string().starts_with(".qxs-"), "temporary leak");
        }
    }

    void test_secrets()
    {
        Fixture fixture;
        const auto file = fixture.path / "credential";

        check(qxs::atomic_write_file(file, "fake-key\n").has_value(), "secret fixture");
        check(::chmod(file.c_str(), 0400) == 0, "chmod private");

        const auto secret = qxs::read_secret_file(file);
        check(secret && *secret == "fake-key\n", "secret read without trim");

        check(!qxs::read_secret_file(file, 3), "secret limit");
        check(!qxs::read_secret_file("credential"), "relative path rejected");
        check(!qxs::read_secret_file(fixture.path / "." / "credential"), "dot path rejected");

        check(::chmod(file.c_str(), 0644) == 0, "chmod public");
        const auto public_file = qxs::read_secret_file(file);
        check(!public_file && public_file.error() == qxs::Errc::unsafe_file, "public secret rejected");

        check(::chmod(file.c_str(), 0600) == 0, "restore mode");

        const auto hard = fixture.path / "hard";
        fs::create_hard_link(file, hard);
        check(!qxs::read_secret_file(file), "hardlink rejected");
        fs::remove(hard);

        fs::create_symlink(file, fixture.path / "link");
        check(!qxs::read_secret_file(fixture.path / "link"), "secret symlink rejected");

        // Создаём вложенный каталог для проверки безопасного чтения.
        const auto nested = fixture.path / "nested";

        fs::create_directory(nested);

        // Явно устанавливаем приватные разрешения каталога.
        // Результат теста не должен зависеть от системного umask.
        check(
            ::chmod(nested.c_str(), 0700) == 0,
            "chmod nested private directory"
        );

        // Создаём тестовый файл секрета внутри приватного каталога.
        check(
            qxs::atomic_write_file(nested / "key", "fake").has_value(),
            "nested fixture"
        );

        // Проверяем чтение секрета и содержимое полученного результата.
        const auto nested_secret = qxs::read_secret_file(nested / "key");

        check(
            nested_secret.has_value(),
            "nested private path"
        );

        check(
            *nested_secret == "fake",
            "nested secret content"
        );

        fs::create_directory_symlink(fixture.path / "nested", fixture.path / "alias");
        check(!qxs::read_secret_file(fixture.path / "alias" / "key"), "parent symlink rejected");

        // Проверяем запрет записи в родительский каталог для группы.
        check(
            ::chmod(nested.c_str(), 0775) == 0,
            "chmod group writable directory"
        );

        const auto group_writable = qxs::read_secret_file(nested / "key");

        check(
            !group_writable &&
            group_writable.error() == qxs::Errc::unsafe_file,
            "group writable directory rejected"
        );

        // Проверяем запрет записи для остальных пользователей.
        check(
            ::chmod(nested.c_str(), 0757) == 0,
            "chmod world writable directory"
        );

        const auto world_writable = qxs::read_secret_file(nested / "key");

        check(
            !world_writable &&
            world_writable.error() == qxs::Errc::unsafe_file,
            "world writable directory rejected"
        );

        // Восстанавливаем безопасные разрешения.
        check(
            ::chmod(nested.c_str(), 0700) == 0,
            "restore private directory mode"
        );

        // Убеждаемся, что после восстановления разрешений
        // чтение секрета снова становится доступным.
        const auto restored_secret = qxs::read_secret_file(nested / "key");

        check(
            restored_secret && *restored_secret == "fake",
            "restored private directory"
        );

        if (::geteuid() == 0)
        {
            check(::chown(file.c_str(), 65534, 65534) == 0, "chown fixture");
            check(!qxs::read_secret_file(file), "foreign owner rejected");
        }
    }
}

int main()
{
    try
    {
        test_error();
        test_time();
        test_files();
        test_secrets();

        std::cout << "QXSLib foundation tests passed\n";
        return EXIT_SUCCESS;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
