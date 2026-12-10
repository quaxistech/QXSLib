#pragma once

#include <qxs/result.hpp>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace qxs::crypto
{
    using Bytes = std::vector<std::byte>;
    using ByteView = std::span<const std::byte>;
    inline constexpr std::size_t max_message_bytes = 16*1024*1024;
    inline constexpr std::size_t max_key_bytes = 64*1024;
    enum class Errc { provider_failure = 1, invalid_key, wrong_key_type, authentication_failed, invalid_state };
    [[nodiscard]] std::error_code make_error_code(Errc) noexcept;

    // Владение секретными байтами. Не копируется неявно, при уничтожении
    // и замене обнуляет свой буфер через OPENSSL_cleanse. Это НЕ mlock,
    // не secure heap и не гарантия очистки всех копий ключа (caller,
    // провайдер OpenSSL, OS swap/core dump). View не продлевает lifetime.
    class Secret final
    {
    public:
        [[nodiscard]] static Result<Secret> copy(ByteView);
        Secret(Secret&&) noexcept;
        Secret& operator=(Secret&&) noexcept;
        ~Secret();
        Secret(const Secret&) = delete;
        Secret& operator=(const Secret&) = delete;
        [[nodiscard]] ByteView view() const noexcept { return data_; }
        [[nodiscard]] std::size_t size() const noexcept { return data_.size(); }
    private:
        explicit Secret(std::size_t size) : data_(size) {}
        void wipe() noexcept;
        friend Result<Secret> random_secret(std::size_t);
        friend Result<Secret> aes256gcm_open(ByteView,const struct Sealed&,ByteView);
        Bytes data_;
    };

    // SHA3-256 — стандартизованный SHA-3, НЕ Ethereum Keccak-256.
    enum class Digest { sha256, sha512, sha3_256 };
    // Инкрементальное хеширование файлов/потоков. Состояние EVP скрыто
    // за PImpl. Один владелец, update/finish нельзя вызывать конкурентно.
    // finish() однократен; moved-from/finalized объект непригоден для update.
    class Hash final
    {
    public:
        static constexpr std::uint64_t max_total_bytes = 1ULL<<40;
        [[nodiscard]] static Result<Hash> create(Digest);
        Hash(Hash&&) noexcept;
        Hash& operator=(Hash&&) noexcept;
        ~Hash();
        Hash(const Hash&) = delete;
        Hash& operator=(const Hash&) = delete;
        [[nodiscard]] Result<void> update(ByteView);
        [[nodiscard]] Result<Bytes> finish();
    private:
        struct Impl;
        explicit Hash(std::unique_ptr<Impl>) noexcept;
        std::unique_ptr<Impl> impl_;
    };
    [[nodiscard]] Result<Bytes> hash(Digest,ByteView);
    enum class Mac { hmac_sha256, hmac_sha512 };
    // HMAC над точными байтами. Секрет должен быть непустым. Выбор
    // алфавита представления результата (HEX/Base64) — отдельная операция.
    [[nodiscard]] Result<Bytes> hmac(Mac,ByteView key,ByteView message);
    [[nodiscard]] Result<bool> verify_hmac(Mac,ByteView key,ByteView message,ByteView expected);
    // CRYPTO_memcmp: время сравнения не зависит от содержимого при равной
    // длине. Длина не скрывается. Не сравнивает префиксы/сокращённые MAC.
    [[nodiscard]] bool constant_time_equal(ByteView,ByteView) noexcept;
    [[nodiscard]] Result<Bytes> random_bytes(std::size_t);
    [[nodiscard]] Result<Secret> random_secret(std::size_t);

    enum class KeyKind { rsa, ed25519 };
    enum class Signature { rsa_pkcs1_sha256, rsa_pss_sha256, ed25519 };
    // RSA 2048..8192 bit, Ed25519. Однократный PEM object (PKCS#8,
    // encrypted PKCS#8 либо traditional RSA private; SPKI public).
    // Никаких интерактивных запросов пароля. PEM и passphrase получены
    // из доверенного источника, например read_secret_file. Не логируются.
    // OpenSSL key не экспортируется наружу; private export не реализуем.
    class Key final
    {
    public:
        [[nodiscard]] static Result<Key> private_pem(std::string_view pem,ByteView passphrase = {});
        [[nodiscard]] static Result<Key> public_pem(std::string_view pem);
        [[nodiscard]] static Result<Key> ed25519_private(ByteView seed);
        [[nodiscard]] static Result<Key> ed25519_public(ByteView public_key);
        Key(Key&&) noexcept;
        Key& operator=(Key&&) noexcept;
        ~Key();
        Key(const Key&) = delete;
        Key& operator=(const Key&) = delete;
        [[nodiscard]] std::optional<KeyKind> kind() const noexcept;
        [[nodiscard]] bool has_private() const noexcept;
        [[nodiscard]] Result<std::string> export_public_pem() const;
        // Подписывается message, а не уже вычисленный digest. RSA-PSS:
        // SHA-256, MGF1 SHA-256, salt length 32. Ed25519 — PureEdDSA.
        [[nodiscard]] Result<Bytes> sign(Signature,ByteView message) const;
        // false — некорректная подпись; unexpected — ошибка конфигурации
        // или provider. Key неизменяем; каждый вызов создаёт свой EVP_CTX.
        [[nodiscard]] Result<bool> verify(Signature,ByteView message,ByteView signature) const;
    private:
        struct Impl;
        explicit Key(std::unique_ptr<Impl>) noexcept;
        std::unique_ptr<Impl> impl_;
    };

    // AES-256-GCM: 32-byte key, случайный 96-bit nonce, 128-bit tag.
    // Associated data аутентифицируется, но не шифруется. Sealed не является
    // wire format: приложение обязано версионировать и сохранять все поля.
    // Нельзя повторно использовать nonce с одним key. seal генерирует nonce
    // CSPRNG; caller обязан ограничивать объём использования и ротировать key.
    struct Sealed
    {
        std::array<std::byte,12> nonce{};
        Bytes ciphertext;
        std::array<std::byte,16> tag{};
    };
    [[nodiscard]] Result<Sealed> aes256gcm_seal(ByteView key,ByteView plaintext,ByteView aad = {});
    // Никакой plaintext не возвращается до успешной проверки tag. При
    // ошибке временный Secret очищается в destructor.
    [[nodiscard]] Result<Secret> aes256gcm_open(ByteView key,const Sealed&,ByteView aad = {});
}
namespace std
{
    template<> struct is_error_code_enum<qxs::crypto::Errc> : true_type {};
}
