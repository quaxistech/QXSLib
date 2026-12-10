#include "internal.hpp"
#include <openssl/rand.h>

namespace qxs::crypto
{
    using namespace detail;
    namespace
    {
        bool sizes(ByteView key,ByteView data,ByteView aad) noexcept
        { return key.size()==32 && data.size()<=max_message_bytes && aad.size()<=max_message_bytes; }
    }
    Result<Sealed> aes256gcm_seal(ByteView key,ByteView plaintext,ByteView aad)
    {
        ErrorScope errors;
        if (!sizes(key,plaintext,aad)) return invalid();
        Sealed sealed;
        if (RAND_bytes(ptr(sealed.nonce.data()),static_cast<int>(sealed.nonce.size()))!=1) return fail();
        Handle<EVP_CIPHER,EVP_CIPHER_free> cipher(EVP_CIPHER_fetch(nullptr,"AES-256-GCM",nullptr),EVP_CIPHER_free);
        CipherCtx ctx(EVP_CIPHER_CTX_new(),EVP_CIPHER_CTX_free);
        if (!cipher || !ctx || EVP_EncryptInit_ex2(ctx.get(),cipher.get(),nullptr,nullptr,nullptr)!=1 ||
            EVP_CIPHER_CTX_ctrl(ctx.get(),EVP_CTRL_AEAD_SET_IVLEN,static_cast<int>(sealed.nonce.size()),nullptr)!=1 ||
            EVP_EncryptInit_ex2(ctx.get(),nullptr,ptr(key),ptr(sealed.nonce.data()),nullptr)!=1) return fail();
        int n=0;
        if (!aad.empty() && EVP_EncryptUpdate(ctx.get(),nullptr,&n,ptr(aad),static_cast<int>(aad.size()))!=1) return fail();
        // EVP update допускает буфер input + block size. GCM имеет
        // фактическую длину ciphertext == plaintext; проверяем контракт.
        sealed.ciphertext.resize(plaintext.size()+16);
        if (EVP_EncryptUpdate(ctx.get(),ptr(sealed.ciphertext.data()),&n,ptr(plaintext),static_cast<int>(plaintext.size()))!=1 ||
            n<0 || static_cast<std::size_t>(n)!=plaintext.size()) return fail();
        int tail=0;
        if (EVP_EncryptFinal_ex(ctx.get(),ptr(sealed.ciphertext.data()+n),&tail)!=1 || tail!=0 ||
            EVP_CIPHER_CTX_ctrl(ctx.get(),EVP_CTRL_AEAD_GET_TAG,static_cast<int>(sealed.tag.size()),sealed.tag.data())!=1) return fail();
        sealed.ciphertext.resize(plaintext.size());
        return sealed;
    }
    Result<Secret> aes256gcm_open(ByteView key,const Sealed& sealed,ByteView aad)
    {
        ErrorScope errors;
        if (!sizes(key,sealed.ciphertext,aad)) return invalid();
        Handle<EVP_CIPHER,EVP_CIPHER_free> cipher(EVP_CIPHER_fetch(nullptr,"AES-256-GCM",nullptr),EVP_CIPHER_free);
        CipherCtx ctx(EVP_CIPHER_CTX_new(),EVP_CIPHER_CTX_free);
        if (!cipher || !ctx || EVP_DecryptInit_ex2(ctx.get(),cipher.get(),nullptr,nullptr,nullptr)!=1 ||
            EVP_CIPHER_CTX_ctrl(ctx.get(),EVP_CTRL_AEAD_SET_IVLEN,static_cast<int>(sealed.nonce.size()),nullptr)!=1 ||
            EVP_DecryptInit_ex2(ctx.get(),nullptr,ptr(key),ptr(sealed.nonce),nullptr)!=1) return fail();
        int n=0;
        if (!aad.empty() && EVP_DecryptUpdate(ctx.get(),nullptr,&n,ptr(aad),static_cast<int>(aad.size()))!=1) return fail();
        Secret plaintext(sealed.ciphertext.size()+16);
        if (EVP_DecryptUpdate(ctx.get(),ptr(plaintext.data_.data()),&n,ptr(sealed.ciphertext),static_cast<int>(sealed.ciphertext.size()))!=1 ||
            n<0 || static_cast<std::size_t>(n)!=sealed.ciphertext.size()) return fail();
        // OpenSSL C API принимает void*, хотя tag — входное значение.
        // Передаём локальную копию вместо const_cast пользовательских данных.
        auto tag=sealed.tag;
        if (EVP_CIPHER_CTX_ctrl(ctx.get(),EVP_CTRL_AEAD_SET_TAG,static_cast<int>(tag.size()),tag.data())!=1) return fail();
        int tail=0;
        if (EVP_DecryptFinal_ex(ctx.get(),ptr(plaintext.data_.data()+n),&tail)!=1)
            return fail(Errc::authentication_failed);
        if (tail!=0) return fail();
        // Не возвращаем 16 резервных байтов. Очищаем их до resize,
        // а все реальные plaintext bytes очистит destructor Secret.
        detail::wipe(plaintext.data_.data()+n,16);
        plaintext.data_.resize(sealed.ciphertext.size());
        return plaintext;
    }
}
