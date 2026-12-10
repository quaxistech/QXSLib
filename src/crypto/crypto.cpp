#include "internal.hpp"
#include <openssl/rand.h>
#include <algorithm>
#include <utility>

namespace qxs::crypto
{
    using namespace detail;
    namespace
    {
        class Category final : public std::error_category
        {
        public:
            const char* name() const noexcept override { return "qxs.crypto"; }
            std::string message(int code) const override
            {
                switch (static_cast<Errc>(code))
                {
                    case Errc::provider_failure: return "Cryptographic provider failure";
                    case Errc::invalid_key: return "Invalid cryptographic key";
                    case Errc::wrong_key_type: return "Wrong key type";
                    case Errc::authentication_failed: return "Authentication failed";
                    case Errc::invalid_state: return "Invalid cryptographic object state";
                }
                return "Unknown crypto error";
            }
        };
        struct DigestInfo { const char* name; std::size_t size; };
        std::optional<DigestInfo> digest_info(Digest d) noexcept
        {
            switch(d)
            {
                case Digest::sha256: return DigestInfo{"SHA256",32};
                case Digest::sha512: return DigestInfo{"SHA512",64};
                case Digest::sha3_256: return DigestInfo{"SHA3-256",32};
            }
            return {};
        }
    }
    std::error_code make_error_code(Errc e) noexcept { static const Category category; return {static_cast<int>(e),category}; }
    void Secret::wipe() noexcept { detail::wipe(data_.data(),data_.size()); }
    Secret::~Secret() { wipe(); }
    Secret::Secret(Secret&& b) noexcept : data_(std::move(b.data_))
    { b.wipe(); b.data_.clear(); }
    Secret& Secret::operator=(Secret&& b) noexcept
    {
        if (this!=&b) { wipe(); data_=std::move(b.data_); b.wipe(); b.data_.clear(); }
        return *this;
    }
    Result<Secret> Secret::copy(ByteView b)
    {
        if (b.size()>max_message_bytes) return too_large();
        Secret s(b.size());
        std::copy(b.begin(),b.end(),s.data_.begin());
        return s;
    }
    struct Hash::Impl
    {
        // RAII: ctx уничтожится раньше md (обратный порядок declaration).
        Handle<EVP_MD,EVP_MD_free> md{nullptr,EVP_MD_free};
        MdCtx ctx{nullptr,EVP_MD_CTX_free};
        std::uint64_t total=0;
        std::size_t size=0;
    };
    Hash::Hash(std::unique_ptr<Impl> p) noexcept : impl_(std::move(p)) {}
    Hash::Hash(Hash&&) noexcept = default;
    Hash& Hash::operator=(Hash&&) noexcept = default;
    Hash::~Hash() = default;
    Result<Hash> Hash::create(Digest d)
    {
        ErrorScope errors;
        auto info=digest_info(d);
        if (!info) return invalid();
        auto p=std::make_unique<Impl>();
        p->md.reset(EVP_MD_fetch(nullptr,info->name,nullptr));
        p->ctx.reset(EVP_MD_CTX_new());
        if (!p->md || !p->ctx || EVP_MD_get_size(p->md.get())!=static_cast<int>(info->size) ||
            EVP_DigestInit_ex2(p->ctx.get(),p->md.get(),nullptr)!=1) return fail();
        p->size=info->size;
        return Hash(std::move(p));
    }
    Result<void> Hash::update(ByteView data)
    {
        ErrorScope errors;
        if (!impl_) return fail(Errc::invalid_state);
        if (data.size()>max_message_bytes || data.size()>max_total_bytes-impl_->total) return too_large();
        if (EVP_DigestUpdate(impl_->ctx.get(),ptr(data),data.size())!=1) { impl_.reset(); return fail(); }
        impl_->total+=data.size();
        return {};
    }
    Result<Bytes> Hash::finish()
    {
        ErrorScope errors;
        if (!impl_) return fail(Errc::invalid_state);
        // Уничтожаем context после первой попытки finish (даже при ошибке).
        auto p=std::move(impl_);
        std::array<unsigned char,EVP_MAX_MD_SIZE> output{};
        unsigned int n=0;
        if (EVP_DigestFinal_ex(p->ctx.get(),output.data(),&n)!=1 || n!=p->size) return fail();
        Bytes b(n);
        for (std::size_t i=0;i<b.size();++i) b[i]=static_cast<std::byte>(output[i]);
        return b;
    }
    Result<Bytes> hash(Digest d,ByteView message)
    {
        auto h=Hash::create(d); if (!h) return std::unexpected(h.error());
        auto r=h->update(message); if (!r) return std::unexpected(r.error());
        return h->finish();
    }
    Result<Bytes> hmac(Mac alg,ByteView key,ByteView message)
    {
        ErrorScope errors;
        const char* digest=nullptr;
        std::size_t n=0;
        switch (alg)
        {
            case Mac::hmac_sha256: digest="SHA256"; n=32; break;
            case Mac::hmac_sha512: digest="SHA512"; n=64; break;
            default: return invalid();
        }
        if (key.empty()) return fail(Errc::invalid_key);
        if (key.size()>max_key_bytes || message.size()>max_message_bytes) return too_large();
        Bytes output(n);
        std::size_t written=0;
        // EVP_Q_mac — OpenSSL 3 one-shot API. Не реализуем HMAC сами,
        // не используем deprecated HMAC_CTX и не копируем secret key.
        if (!EVP_Q_mac(nullptr,"HMAC",nullptr,digest,nullptr,key.data(),key.size(),ptr(message),message.size(),
            ptr(output.data()),output.size(),&written) || written!=n)
        { detail::wipe(output.data(),output.size()); return fail(); }
        return output;
    }
    Result<bool> verify_hmac(Mac alg,ByteView key,ByteView message,ByteView expected)
    {
        auto actual=hmac(alg,key,message);
        if (!actual) return std::unexpected(actual.error());
        const bool same=constant_time_equal(*actual,expected);
        detail::wipe(actual->data(),actual->size());
        return same;
    }
    bool constant_time_equal(ByteView a,ByteView b) noexcept
    { return a.size()==b.size() && (a.empty() || CRYPTO_memcmp(a.data(),b.data(),a.size())==0); }
    Result<Bytes> random_bytes(std::size_t n)
    {
        ErrorScope errors;
        if (n>max_message_bytes) return too_large();
        Bytes out(n);
        if (n!=0 && RAND_bytes(ptr(out.data()),static_cast<int>(n))!=1)
        { detail::wipe(out.data(),out.size()); return fail(); }
        return out;
    }
    Result<Secret> random_secret(std::size_t n)
    {
        ErrorScope errors;
        if (n>max_message_bytes) return too_large();
        Secret out(n);
        if (n!=0 && RAND_priv_bytes(ptr(out.data_.data()),static_cast<int>(n))!=1) return fail();
        return out;
    }
}
