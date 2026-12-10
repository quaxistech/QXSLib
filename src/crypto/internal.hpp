#pragma once
#include <qxs/crypto.hpp>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/crypto.h>

namespace qxs::crypto::detail
{
    // Не передаём сырой OpenSSL error stack приложению: в ошибках импорта
    // могут быть детали ключа/пути/конфигурации. Публичный контракт сообщает
    // категорию и код. Функции владеют error queue текущего потока на
    // время вызова; чужой код должен извлечь свои ошибки до вызова QXS.
    struct ErrorScope
    {
        ErrorScope() noexcept { ERR_clear_error(); }
        ~ErrorScope() { ERR_clear_error(); }
        ErrorScope(const ErrorScope&) = delete;
        ErrorScope& operator=(const ErrorScope&) = delete;
    };
    template<class T,void(*Free)(T*)>
    using Handle = std::unique_ptr<T,decltype(Free)>;
    using MdCtx = Handle<EVP_MD_CTX,EVP_MD_CTX_free>;
    using Pkey = Handle<EVP_PKEY,EVP_PKEY_free>;
    using PkeyCtx = Handle<EVP_PKEY_CTX,EVP_PKEY_CTX_free>;
    using CipherCtx = Handle<EVP_CIPHER_CTX,EVP_CIPHER_CTX_free>;
    inline auto fail(Errc e = Errc::provider_failure) noexcept
    { return std::unexpected(make_error_code(e)); }
    inline auto invalid() noexcept
    { return std::unexpected(std::make_error_code(std::errc::invalid_argument)); }
    inline auto too_large() noexcept
    { return std::unexpected(std::make_error_code(std::errc::value_too_large)); }
    // Некоторые EVP API ожидают non-null pointer даже при len=0. Статический
    // байт не является частью message: длина остаётся строго нулевой.
    inline const unsigned char* ptr(ByteView b) noexcept
    {
        static constexpr unsigned char empty=0;
        return b.empty()?&empty:reinterpret_cast<const unsigned char*>(b.data());
    }
    inline unsigned char* ptr(std::byte* p) noexcept
    { return reinterpret_cast<unsigned char*>(p); }
    inline void wipe(std::byte* p,std::size_t size) noexcept
    { if (size!=0) OPENSSL_cleanse(p,size); }
}
