#include <qxs/filesystem.hpp>
#include "posix_file.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fcntl.h>
#include <stdio.h>
#include <sys/random.h>

namespace qxs::detail
{
    Result<std::string> read_bounded(int fd, const struct stat& info, std::size_t max_bytes)
    {
        if (!S_ISREG(info.st_mode) || info.st_size < 0)
        {
            return std::unexpected(make_error_code(Errc::unsafe_file));
        }
        std::string result;
        if (static_cast<std::uintmax_t>(info.st_size) > max_bytes ||
            max_bytes > result.max_size())
        {
            return std::unexpected(make_error_code(Errc::size_limit_exceeded));
        }

        // st_size — лишь предварительная проверка. Файл может расти.
        std::array<char, 4096> buffer{};
        for (;;)
        {
            const auto remaining = max_bytes - result.size();
            const auto wanted = remaining == 0 ? 1 : std::min(buffer.size(), remaining);
            const auto n = ::read(fd, buffer.data(), wanted);
            if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return std::unexpected(last_error());
            }
            if (n == 0)
            {
                return result;
            }
            const auto count = static_cast<std::size_t>(n);
            if (count > remaining)
            {
                return std::unexpected(make_error_code(Errc::size_limit_exceeded));
            }
            result.append(buffer.data(), count);
        }
    }
}

namespace qxs
{
    namespace
    {
        using detail::FileDescriptor;
        using detail::last_error;

        Result<void> sync_fd(int fd)
        {
            while (::fsync(fd) != 0)
            {
                if (errno != EINTR)
                {
                    return std::unexpected(last_error());
                }
            }
            return {};
        }

        // Случайное имя временного файла. O_EXCL дополнительно гарантирует,
        // что мы не откроем существующий файл даже при совпадении имени.
        Result<std::array<char, 38>> temporary_name()
        {
            std::array<unsigned char, 16> random{};
            std::size_t done = 0;
            while (done < random.size())
            {
                const auto n = ::getrandom(random.data() + done, random.size() - done, 0);
                if (n < 0)
                {
                    if (errno == EINTR)
                    {
                        continue;
                    }
                    return std::unexpected(last_error());
                }
                if (n == 0)
                {
                    return std::unexpected(std::make_error_code(std::errc::io_error));
                }
                done += static_cast<std::size_t>(n);
            }
            std::array<char, 38> name{".qxs-"};
            constexpr char hex[] = "0123456789abcdef";
            for (std::size_t i = 0; i < random.size(); ++i)
            {
                name[5 + 2*i] = hex[random[i] >> 4];
                name[6 + 2*i] = hex[random[i] & 15];
            }
            return name;
        }

        // Удаляет временный файл при любом выходе до успешного rename.
        // Живёт меньше, чем дескриптор родительского каталога.
        struct TemporaryEntry
        {
            int directory;
            const char* name;
            bool active = true;

            ~TemporaryEntry()
            {
                if (active)
                {
                    (void)::unlinkat(directory, name, 0);
                }
            }
        };
    }

    Result<std::string> read_file(const std::filesystem::path& path, std::size_t max_bytes)
    {
        if (!detail::valid_path(path))
        {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }

        // NONBLOCK не позволяет зависнуть при случайном открытии FIFO.
        FileDescriptor file{::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW |
                                                  O_NONBLOCK | O_NOCTTY)};
        if (file.get() < 0)
        {
            return std::unexpected(last_error());
        }
        struct stat info{};
        if (::fstat(file.get(), &info) != 0)
        {
            return std::unexpected(last_error());
        }
        return detail::read_bounded(file.get(), info, max_bytes);
    }

    Result<void> atomic_write_file(const std::filesystem::path& path, std::string_view data)
    {
        if (!detail::valid_path(path) || !path.has_filename() ||
            path.filename() == "." || path.filename() == "..")
        {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        const auto name = path.filename();
        const auto parent = path.has_parent_path() ? path.parent_path() : std::filesystem::path{"."};

        // Открытый каталог закрепляет inode для всех последующих *at операций.
        FileDescriptor directory{::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC)};
        if (directory.get() < 0)
        {
            return std::unexpected(last_error());
        }
        auto temp = temporary_name();
        if (!temp)
        {
            return std::unexpected(temp.error());
        }
        FileDescriptor file{::openat(directory.get(), temp->data(),
            O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600)};
        if (file.get() < 0)
        {
            return std::unexpected(last_error());
        }
        TemporaryEntry cleanup{directory.get(), temp->data()};

        // write может записать лишь часть буфера: продолжаем с остатка.
        while (!data.empty())
        {
            const auto wanted = std::min(data.size(), std::size_t{65536});
            const auto n = ::write(file.get(), data.data(), wanted);
            if (n < 0)
            {
                if (errno == EINTR)
                {
                    continue;
                }
                return std::unexpected(last_error());
            }
            if (n == 0)
            {
                return std::unexpected(std::make_error_code(std::errc::io_error));
            }
            data.remove_prefix(static_cast<std::size_t>(n));
        }
        if (auto synced = sync_fd(file.get()); !synced)
        {
            return synced;
        }

        // Проверяем close перед публикацией. release отключает RAII-close.
        if (::close(file.release()) != 0)
        {
            return std::unexpected(last_error());
        }
        if (::renameat(directory.get(), temp->data(), directory.get(), name.c_str()) != 0)
        {
            return std::unexpected(last_error());
        }
        cleanup.active = false;
        if (!sync_fd(directory.get()))
        {
            // Новое имя уже видно; нельзя сообщать об обычной ошибке записи.
            return std::unexpected(make_error_code(Errc::durability_uncertain));
        }
        return {};
    }
}
