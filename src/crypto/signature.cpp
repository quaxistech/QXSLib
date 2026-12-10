#include "internal.hpp"
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <cstring>
#include <utility>

namespace qxs::crypto
{
    using namespace detail;
    namespace
    {
        // BIO_free возвращает int, а не void; unique_ptr deleter может
        // игнорировать возвращаемое значение функции.
        using Bio=std::unique_ptr<BIO,decltype(&BIO_free)>;
        constexpr std::size_t max_passphrase_bytes=1024;
        bool whitespace(char c) noexcept { return c==' ' || c=='\r' || c=='\n' || c=='\t'; }
        std::string_view trim(std::string_view s) noexcept
        {
            while (!s.empty() && whitespace(s.front())) s.remove_prefix(1);
            while (!s.empty() && whitespace(s.back())) s.remove_suffix(1);
            return s;
        }
        // PEM_read_bio_* может искать подходящий block среди других
        // объектов. Наш контракт строже: ровно один подходящий PEM block,
        // без посторонних данных и без второго ключа в конце.
        bool single_pem(std::string_view s,bool is_private) noexcept
        {
            struct Marker { std::string_view begin,end; };
            constexpr Marker private_markers[] = {
                {"-----BEGIN PRIVATE KEY-----","-----END PRIVATE KEY-----"},
                {"-----BEGIN ENCRYPTED PRIVATE KEY-----","-----END ENCRYPTED PRIVATE KEY-----"},
                {"-----BEGIN RSA PRIVATE KEY-----","-----END RSA PRIVATE KEY-----"}
            };
            constexpr Marker public_markers[] = {{"-----BEGIN PUBLIC KEY-----","-----END PUBLIC KEY-----"}};
            const auto markers=is_private?std::span<const Marker>(private_markers):std::span<const Marker>(public_markers);
            s=trim(s);
            if (s.find('\0')!=std::string_view::npos) return false;
            for (const auto& marker:markers)
            {
                if (s.size()<=marker.begin.size()+marker.end.size() ||
                    !s.starts_with(marker.begin) || !s.ends_with(marker.end)) continue;
                const auto body=s.substr(marker.begin.size(),s.size()-marker.begin.size()-marker.end.size());
                // В base64 body и traditional encryption headers нет других
                // PEM markers. OpenSSL отвечает за ASN.1/BASE64 parsing.
                return !body.empty() && (body.front()=='\r' || body.front()=='\n') && body.back()=='\n' &&
                    body.find("-----BEGIN ")==std::string_view::npos &&
                    body.find("-----END ")==std::string_view::npos;
            }
            return false;
        }
        int password(char* buf,int size,int,void* context) noexcept
        {
            // callback не может бросать C++ exception через C ABI. Не
            // обращаемся к терминалу и не используем default PEM callback.
            const auto& pass=*static_cast<const ByteView*>(context);
            if (size<=0 || pass.empty() || pass.size()>static_cast<std::size_t>(size)) return 0;
            std::memcpy(buf,pass.data(),pass.size());
            return static_cast<int>(pass.size());
        }
        Result<KeyKind> validate(EVP_PKEY* key,bool is_private)
        {
            if (!key) return fail(Errc::invalid_key);
            KeyKind kind;
            if (EVP_PKEY_is_a(key,"RSA")==1 && EVP_PKEY_is_a(key,"RSA-PSS")!=1)
            {
                const auto bits=EVP_PKEY_get_bits(key);
                if (bits<2048 || bits>8192) return fail(Errc::invalid_key);
                kind=KeyKind::rsa;
            }
            else if (EVP_PKEY_is_a(key,"ED25519")==1) kind=KeyKind::ed25519;
            else return fail(Errc::wrong_key_type);
            PkeyCtx ctx(EVP_PKEY_CTX_new_from_pkey(nullptr,key,nullptr),EVP_PKEY_CTX_free);
            if (!ctx) return fail();
            if (EVP_PKEY_public_check(ctx.get())!=1 ||
                (is_private && EVP_PKEY_pairwise_check(ctx.get())!=1)) return fail(Errc::invalid_key);
            return kind;
        }
        bool valid(Signature s) noexcept
        { return s==Signature::rsa_pkcs1_sha256 || s==Signature::rsa_pss_sha256 || s==Signature::ed25519; }
        bool compatible(KeyKind kind,Signature s) noexcept
        { return (kind==KeyKind::ed25519)==(s==Signature::ed25519); }
        bool configure(EVP_PKEY_CTX* ctx,Signature alg) noexcept
        {
            if (alg==Signature::ed25519) return true;
            if (!ctx || EVP_PKEY_CTX_set_rsa_padding(ctx,alg==Signature::rsa_pss_sha256?RSA_PKCS1_PSS_PADDING:RSA_PKCS1_PADDING)<=0) return false;
            if (alg==Signature::rsa_pss_sha256)
                return EVP_PKEY_CTX_set_rsa_mgf1_md(ctx,EVP_sha256())>0 &&
                    EVP_PKEY_CTX_set_rsa_pss_saltlen(ctx,RSA_PSS_SALTLEN_DIGEST)>0;
            return true;
        }
    }
    struct Key::Impl
    {
        Pkey key;
        KeyKind kind;
        bool private_key;
        Impl(Pkey p,KeyKind k,bool secret) : key(std::move(p)),kind(k),private_key(secret) {}
    };
    Key::Key(std::unique_ptr<Impl> p) noexcept : impl_(std::move(p)) {}
    Key::Key(Key&&) noexcept = default;
    Key& Key::operator=(Key&&) noexcept = default;
    Key::~Key() = default;
    Result<Key> Key::private_pem(std::string_view pem,ByteView pass)
    {
        ErrorScope errors;
        if (pem.size()>max_key_bytes || pass.size()>max_passphrase_bytes) return too_large();
        if (!single_pem(pem,true)) return fail(Errc::invalid_key);
        pem=trim(pem);
        Bio bio(BIO_new_mem_buf(pem.data(),static_cast<int>(pem.size())),BIO_free);
        if (!bio) return fail();
        Pkey p(PEM_read_bio_PrivateKey(bio.get(),nullptr,password,&pass),EVP_PKEY_free);
        auto kind=validate(p.get(),true); if (!kind) return std::unexpected(kind.error());
        return Key(std::make_unique<Impl>(std::move(p),*kind,true));
    }
    Result<Key> Key::public_pem(std::string_view pem)
    {
        ErrorScope errors;
        if (pem.size()>max_key_bytes) return too_large();
        if (!single_pem(pem,false)) return fail(Errc::invalid_key);
        pem=trim(pem);
        Bio bio(BIO_new_mem_buf(pem.data(),static_cast<int>(pem.size())),BIO_free);
        if (!bio) return fail();
        ByteView empty;
        Pkey p(PEM_read_bio_PUBKEY(bio.get(),nullptr,password,&empty),EVP_PKEY_free);
        auto kind=validate(p.get(),false); if (!kind) return std::unexpected(kind.error());
        return Key(std::make_unique<Impl>(std::move(p),*kind,false));
    }
    Result<Key> Key::ed25519_private(ByteView seed)
    {
        ErrorScope errors;
        if (seed.size()!=32) return fail(Errc::invalid_key);
        Pkey p(EVP_PKEY_new_raw_private_key_ex(nullptr,"ED25519",nullptr,ptr(seed),seed.size()),EVP_PKEY_free);
        auto kind=validate(p.get(),true); if (!kind) return std::unexpected(kind.error());
        return Key(std::make_unique<Impl>(std::move(p),*kind,true));
    }
    Result<Key> Key::ed25519_public(ByteView pub)
    {
        ErrorScope errors;
        if (pub.size()!=32) return fail(Errc::invalid_key);
        Pkey p(EVP_PKEY_new_raw_public_key_ex(nullptr,"ED25519",nullptr,ptr(pub),pub.size()),EVP_PKEY_free);
        auto kind=validate(p.get(),false); if (!kind) return std::unexpected(kind.error());
        return Key(std::make_unique<Impl>(std::move(p),*kind,false));
    }
    std::optional<KeyKind> Key::kind() const noexcept { if (!impl_) return {}; return impl_->kind; }
    bool Key::has_private() const noexcept { return impl_ && impl_->private_key; }
    Result<std::string> Key::export_public_pem() const
    {
        ErrorScope errors;
        if (!impl_) return fail(Errc::invalid_state);
        Bio bio(BIO_new(BIO_s_mem()),BIO_free);
        if (!bio || PEM_write_bio_PUBKEY(bio.get(),impl_->key.get())!=1) return fail();
        char* p=nullptr;
        const auto n=BIO_get_mem_data(bio.get(),&p);
        if (n<=0 || static_cast<unsigned long>(n)>max_key_bytes || !p) return fail();
        return std::string(p,static_cast<std::size_t>(n));
    }
    Result<Bytes> Key::sign(Signature alg,ByteView message) const
    {
        ErrorScope errors;
        if (!impl_) return fail(Errc::invalid_state);
        if (!valid(alg)) return invalid();
        if (!has_private() || !compatible(impl_->kind,alg)) return fail(Errc::wrong_key_type);
        if (message.size()>max_message_bytes) return too_large();
        MdCtx ctx(EVP_MD_CTX_new(),EVP_MD_CTX_free);
        EVP_PKEY_CTX* pctx=nullptr; // Владеет EVP_MD_CTX, не освобождаем отдельно.
        const char* md=alg==Signature::ed25519?nullptr:"SHA256";
        if (!ctx || EVP_DigestSignInit_ex(ctx.get(),&pctx,md,nullptr,nullptr,impl_->key.get(),nullptr)!=1 ||
            !configure(pctx,alg)) return fail();
        std::size_t size=0;
        // Pure Ed25519 требует one-shot EVP_DigestSign, не Update/Final.
        if (EVP_DigestSign(ctx.get(),nullptr,&size,ptr(message),message.size())!=1 || size==0 || size>1024) return fail();
        Bytes sig(size);
        if (EVP_DigestSign(ctx.get(),ptr(sig.data()),&size,ptr(message),message.size())!=1 || size!=sig.size()) return fail();
        return sig;
    }
    Result<bool> Key::verify(Signature alg,ByteView message,ByteView sig) const
    {
        ErrorScope errors;
        if (!impl_) return fail(Errc::invalid_state);
        if (!valid(alg)) return invalid();
        if (!compatible(impl_->kind,alg)) return fail(Errc::wrong_key_type);
        if (message.size()>max_message_bytes) return too_large();
        const auto expected=EVP_PKEY_get_size(impl_->key.get());
        if (expected<=0) return fail();
        if (sig.size()!=static_cast<std::size_t>(expected)) return false;
        MdCtx ctx(EVP_MD_CTX_new(),EVP_MD_CTX_free);
        EVP_PKEY_CTX* pctx=nullptr;
        const char* md=alg==Signature::ed25519?nullptr:"SHA256";
        if (!ctx || EVP_DigestVerifyInit_ex(ctx.get(),&pctx,md,nullptr,nullptr,impl_->key.get(),nullptr)!=1 ||
            !configure(pctx,alg)) return fail();
        const auto r=EVP_DigestVerify(ctx.get(),ptr(sig),sig.size(),ptr(message),message.size());
        if (r<0) return fail();
        return r==1;
    }
}
