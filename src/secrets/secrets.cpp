#include <qxs/secrets.hpp>
#include "../filesystem/posix_file.hpp"

#include <fcntl.h>

namespace qxs
{
    namespace
    {
        // Доверяем каталогам root или effective UID. Общедоступный каталог
        // допускается только при sticky bit и владельце root (пример: /tmp).
        bool trusted_directory(const struct stat& info, uid_t uid) noexcept
        {
            return S_ISDIR(info.st_mode) && (info.st_uid == 0 || info.st_uid == uid) &&
                ((info.st_mode & (S_IWGRP | S_IWOTH)) == 0 ||
                 (info.st_uid == 0 && (info.st_mode & S_ISVTX) != 0));
        }
    }

    Result<std::string> read_secret_file(const std::filesystem::path& path, std::size_t max_bytes)
    {
        using detail::FileDescriptor;
        using detail::last_error;

        const auto unsafe = std::unexpected(make_error_code(Errc::unsafe_file));
        if (!detail::valid_path(path) || !path.is_absolute() || !path.has_filename())
        {
            return std::unexpected(std::make_error_code(std::errc::invalid_argument));
        }
        const auto relative = path.relative_path();
        for (const auto& part : relative)
        {
            if (part.empty() || part == "." || part == "..")
            {
                return unsafe;
            }
        }

        // O_PATH открывает сам каталог, не требуя разрешения на чтение списка
        // имён. O_DIRECTORY и O_NOFOLLOW запрещают подмену каталога symlink.
        constexpr int directory_flags = O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        FileDescriptor directory{::open("/", directory_flags)};
        if (directory.get() < 0)
        {
            return std::unexpected(last_error());
        }
        const auto uid = ::geteuid();
        struct stat info{};
        if (::fstat(directory.get(), &info) != 0)
        {
            return std::unexpected(last_error());
        }
        if (!trusted_directory(info, uid))
        {
            return unsafe;
        }

        // Каждый каталог открывается относительно уже проверенного fd.
        // Мы не делаем stat(path) с последующим повторным open(path).
        for (const auto& part : relative.parent_path())
        {
            FileDescriptor next{::openat(directory.get(), part.c_str(), directory_flags)};
            if (next.get() < 0)
            {
                return std::unexpected(last_error());
            }
            if (::fstat(next.get(), &info) != 0)
            {
                return std::unexpected(last_error());
            }
            if (!trusted_directory(info, uid))
            {
                return unsafe;
            }
            directory = std::move(next);
        }
        const auto filename = relative.filename();
        FileDescriptor file{::openat(directory.get(), filename.c_str(),
            O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY)};
        if (file.get() < 0)
        {
            return std::unexpected(last_error());
        }
        if (::fstat(file.get(), &info) != 0)
        {
            return std::unexpected(last_error());
        }

        // Принимаем приватные файлы 0400/0600 (или более строгие права).
        constexpr mode_t forbidden = S_IRWXG | S_IRWXO | S_IXUSR | S_ISUID | S_ISGID | S_ISVTX;
        if (!S_ISREG(info.st_mode) || info.st_uid != uid || info.st_nlink != 1 ||
            (info.st_mode & forbidden) != 0)
        {
            return unsafe;
        }
        return detail::read_bounded(file.get(), info, max_bytes);
    }
}
