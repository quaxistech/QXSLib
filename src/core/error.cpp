#include <qxs/error.hpp>

#include <string>

namespace qxs
{
    namespace
    {
        // Категория отличает наши коды от численно совпадающих errno.
        class CoreCategory final : public std::error_category
        {
        public:
            const char* name() const noexcept override
            {
                return "qxs.core";
            }

            std::string message(int value) const override
            {
                switch (static_cast<Errc>(value))
                {
                    case Errc::invalid_timestamp:
                        return "Invalid RFC 3339 timestamp";
                    case Errc::unsafe_file:
                        return "Unsafe file or directory";
                    case Errc::size_limit_exceeded:
                        return "File size limit exceeded";
                    case Errc::durability_uncertain:
                        return "File replaced but directory synchronization failed";
                }
                return "Unknown QXSLib error";
            }
        };
    }

    std::error_code make_error_code(Errc error) noexcept
    {
        // Один объект категории на весь срок работы библиотеки.
        static const CoreCategory category;
        return {static_cast<int>(error), category};
    }
}
