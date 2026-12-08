#pragma once

#include <qxs/filesystem.hpp>

#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace qxs::detail
{
    // Внутренний RAII-владелец Linux-дескриптора. Копирование запрещено:
    // один ресурс должен закрываться ровно один раз.
    class FileDescriptor
    {
    public:
        explicit FileDescriptor(int fd) noexcept : fd_{fd}
        {
        }

        ~FileDescriptor()
        {
            if (fd_ >= 0)
            {
                // Linux освобождает номер fd даже при большинстве ошибок close.
                // Повторный close может закрыть уже другой дескриптор.
                (void)::close(fd_);
            }
        }

        FileDescriptor(const FileDescriptor&) = delete;
        FileDescriptor& operator=(const FileDescriptor&) = delete;

        FileDescriptor(FileDescriptor&& other) noexcept : fd_{other.release()}
        {
        }

        FileDescriptor& operator=(FileDescriptor&& other) noexcept
        {
            if (this != &other)
            {
                FileDescriptor old{std::exchange(fd_, other.release())};
            }
            return *this;
        }

        [[nodiscard]] int get() const noexcept
        {
            return fd_;
        }

        [[nodiscard]] int release() noexcept
        {
            return std::exchange(fd_, -1);
        }

    private:
        int fd_;
    };

    // Сохраняем errno непосредственно после неудачной системной операции.
    inline std::error_code last_error() noexcept
    {
        return {errno, std::generic_category()};
    }

    inline bool valid_path(const std::filesystem::path& path)
    {
        // POSIX принимает C-строку: встроенный NUL иначе обрежет путь.
        return !path.empty() && path.native().find('\0') == std::string::npos;
    }

    [[nodiscard]] Result<std::string> read_bounded(
        int fd, const struct stat& info, std::size_t max_bytes);
}
