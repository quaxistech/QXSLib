#include <qxs/crypto.hpp>
#include "math_test_support.hpp"
#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

using namespace qxs::crypto;
using qxs_test::take;
using qxs_test::require;
namespace
{
    ByteView bytes(std::string_view s) { return std::as_bytes(std::span(s.data(),s.size())); }
    // Test-only decoder для заранее опубликованных hex vectors.
    // Не связываем QXS::crypto с QXS::encoding даже в этом тесте.
    Bytes hex(std::string_view s)
    {
        auto n=[](char c)->unsigned
        {
            if(c>='0'&&c<='9') return static_cast<unsigned>(c-'0');
            if(c>='a'&&c<='f') return static_cast<unsigned>(c-'a'+10);
            throw std::runtime_error("invalid test vector");
        };
        require(s.size()%2==0,"hex vector length");
        Bytes b(s.size()/2);
        for(std::size_t i=0;i<b.size();++i) b[i]=static_cast<std::byte>((n(s[2*i])<<4)|n(s[2*i+1]));
        return b;
    }
    void hashes()
    {
        const auto sha256=hex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        require(take(hash(Digest::sha256,bytes("abc")),"SHA256")==sha256,"SHA256 vector");
        require(take(hash(Digest::sha512,bytes("abc")),"SHA512")==hex(
            "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
            "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f"),"SHA512 vector");
        require(take(hash(Digest::sha3_256,bytes("abc")),"SHA3")==hex("3a985da74fe225b2045c172d6bd390bd855f086e3e9d525b46bfe24511431532"),"SHA3 vector");
        require(take(hash(Digest::sha256,{}),"empty hash")==hex("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"),"empty SHA256");
        require(!hash(static_cast<Digest>(99),{}),"invalid digest");
        auto h=take(Hash::create(Digest::sha256),"stream create");
        take(h.update(bytes("a")),"stream a"); take(h.update({}),"stream empty");
        auto h2=std::move(h); require(!h.update(bytes("b")) && !h.finish(),"moved hash state");
        take(h2.update(bytes("bc")),"stream bc");
        require(take(h2.finish(),"stream finish")==sha256,"incremental digest");
        require(!h2.finish() && !h2.update({}),"finalized hash state");
        auto large=Bytes(max_message_bytes+1);
        require(!hash(Digest::sha256,large),"one shot hash limit");
        auto hh=take(Hash::create(Digest::sha256),"large stream");
        require(!hh.update(large),"chunk limit");
        take(hh.update(bytes("abc")),"hash state after admission error");
        require(take(hh.finish(),"hash after bound")==sha256,"hash bound unchanged");
        // RFC 4231 test case 1. HMAC key is 20 repetitions of 0x0b.
        const Bytes key(20,std::byte{0x0b});
        require(take(hmac(Mac::hmac_sha256,key,bytes("Hi There")),"HMAC256")==hex(
            "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"),"HMAC256 vector");
        require(take(hmac(Mac::hmac_sha512,key,bytes("Hi There")),"HMAC512")==hex(
            "87aa7cdea5ef619d4ff0b4241a1d6cb02379f4e2ce4ec2787ad0b30545e17cde"
            "daa833b7d6b8a702038b274eaea3f4e4be9d914eeb61f1702e696c203a126854"),"HMAC512 vector");
        auto mac=take(hmac(Mac::hmac_sha256,key,bytes("Hi There")),"mac verify fixture");
        require(take(verify_hmac(Mac::hmac_sha256,key,bytes("Hi There"),mac),"valid HMAC") &&
            !take(verify_hmac(Mac::hmac_sha256,key,bytes("changed"),mac),"invalid HMAC") &&
            !take(verify_hmac(Mac::hmac_sha256,key,bytes("Hi There"),ByteView(mac).first(16)),"truncated HMAC"),"MAC verification");
        require(!hmac(Mac::hmac_sha256,{},bytes("x")) && !hmac(Mac::hmac_sha256,Bytes(max_key_bytes+1),{}),"HMAC key policy");
        require(!hmac(static_cast<Mac>(99),key,{}) && !hmac(Mac::hmac_sha512,key,large),"HMAC limits");
        require(constant_time_equal({}, {}) && constant_time_equal(bytes("abc"),bytes("abc")) &&
            !constant_time_equal(bytes("abc"),bytes("abd")) && !constant_time_equal(bytes("a"),bytes("ab")),"constant time equality");
    }
    void secrets()
    {
        auto a=take(Secret::copy(bytes("binary\0secret")),"copy secret");
        require(a.size()==6,"explicit view length test");
        auto b=take(Secret::copy(bytes(std::string_view("binary\0secret",13))),"binary secret");
        require(b.size()==13 && constant_time_equal(b.view(),bytes(std::string_view("binary\0secret",13))),"binary secret length");
        a=std::move(b); require(b.size()==0 && a.size()==13,"move secret");
        auto random=take(random_bytes(32),"random bytes");
        auto secret=take(random_secret(32),"random secret");
        require(random.size()==32 && secret.size()==32,"random length");
        require(take(random_bytes(0),"empty random").empty() && take(random_secret(0),"empty secret").size()==0,"empty random");
        require(!random_bytes(max_message_bytes+1) && !random_secret(max_message_bytes+1),"random limits");
    }
    void ed25519()
    {
        // RFC 8032 section 7.1, TEST 1. Это публичный TEST seed,
        // никогда не использовать его в реальном приложении.
        const auto seed=hex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60");
        const auto pub=hex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
        const auto sig=hex("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
            "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b");
        auto key=take(Key::ed25519_private(seed),"Ed private");
        auto public_key=take(Key::ed25519_public(pub),"Ed public");
        require(key.kind()==KeyKind::ed25519 && key.has_private() && !public_key.has_private(),"key kinds");
        require(take(key.sign(Signature::ed25519,{}),"Ed signature")==sig,"Ed25519 RFC vector");
        require(take(public_key.verify(Signature::ed25519,{},sig),"Ed verify"),"Ed valid signature");
        auto bad=sig; bad[0]^=std::byte{1};
        require(!take(public_key.verify(Signature::ed25519,{},bad),"Ed bad verify") &&
            !take(public_key.verify(Signature::ed25519,bytes("x"),sig),"Ed bad message"),"Ed negative verification");
        require(!take(public_key.verify(Signature::ed25519,{},ByteView(sig).first(63)),"short signature"),"Ed signature size");
        require(!public_key.sign(Signature::ed25519,{}) && !key.sign(Signature::rsa_pkcs1_sha256,{}),"wrong key usage");
        require(!Key::ed25519_private(ByteView(seed).first(31)) && !Key::ed25519_public({}),"raw length");
        auto pem=take(key.export_public_pem(),"Ed export public");
        auto restored=take(Key::public_pem(pem),"Ed import public");
        require(take(restored.verify(Signature::ed25519,{},sig),"Ed PEM verify"),"Ed PEM roundtrip");
        require(!Key::public_pem(pem+pem) && !Key::public_pem("junk\n"+pem),"one PEM block");
        auto moved=std::move(key);
        require(!key.kind() && !key.sign(Signature::ed25519,{}) && !key.export_public_pem(),"moved key state");
        const auto msg=bytes(std::string_view("a\0b",3));
        const auto binary=take(moved.sign(Signature::ed25519,msg),"binary signature");
        require(take(public_key.verify(Signature::ed25519,msg,binary),"binary verify"),"binary message");
        // Отдельный context на каждом потоке, один неизменяемый EVP_PKEY.
        std::atomic<int> failures{0};
        std::vector<std::jthread> workers;
        for(int i=0;i<4;++i) workers.emplace_back([&]
        {
            for(int j=0;j<20;++j)
            {
                auto s=moved.sign(Signature::ed25519,msg);
                if(!s) { ++failures; continue; }
                auto v=public_key.verify(Signature::ed25519,msg,*s);
                if(!v || !*v) ++failures;
            }
        });
        workers.clear();
        require(failures.load()==0,"concurrent signatures");
    }
    void aead()
    {
        // AES-256-GCM known-answer: all-zero key/IV, one zero block.
        // В production seal всегда генерирует случайный nonce. Для
        // known-answer decrypt явно подаём опубликованный тестовый вектор.
        const Bytes key(32,std::byte{0});
        Sealed vector;
        vector.ciphertext=hex("cea7403d4d606b6e074ec5d3baf39d18");
        auto tag=hex("d0d1c8a799996bf0265b98b5d48ab919");
        std::copy(tag.begin(),tag.end(),vector.tag.begin());
        const auto decrypted=take(aes256gcm_open(key,vector),"NIST AES GCM vector");
        require(constant_time_equal(decrypted.view(),Bytes(16,std::byte{0})),"known plaintext");
        const auto input=bytes(std::string_view("payload\0binary",14)), aad=bytes("version:1");
        auto sealed=take(aes256gcm_seal(key,input,aad),"seal");
        require(sealed.ciphertext.size()==input.size(),"ciphertext length");
        auto open=take(aes256gcm_open(key,sealed,aad),"open");
        require(constant_time_equal(input,open.view()),"GCM binary roundtrip");
        auto bad=sealed; bad.tag[0]^=std::byte{1};
        qxs_test::error(aes256gcm_open(key,bad,aad),make_error_code(Errc::authentication_failed),"tag tamper");
        bad=sealed; bad.ciphertext[0]^=std::byte{1};
        qxs_test::error(aes256gcm_open(key,bad,aad),make_error_code(Errc::authentication_failed),"ciphertext tamper");
        bad=sealed; bad.nonce[0]^=std::byte{1};
        qxs_test::error(aes256gcm_open(key,bad,aad),make_error_code(Errc::authentication_failed),"nonce tamper");
        qxs_test::error(aes256gcm_open(key,sealed,bytes("version:2")),make_error_code(Errc::authentication_failed),"AAD tamper");
        qxs_test::error(aes256gcm_open(Bytes(32,std::byte{1}),sealed,aad),make_error_code(Errc::authentication_failed),"wrong key");
        require(!aes256gcm_seal(ByteView(key).first(31),input) && !aes256gcm_open({},sealed),"invalid GCM key");
        require(!aes256gcm_seal(key,Bytes(max_message_bytes+1)) && !aes256gcm_seal(key,{},Bytes(max_message_bytes+1)),"GCM bounds");
        auto empty=take(aes256gcm_seal(key,{},aad),"empty seal");
        require(take(aes256gcm_open(key,empty,aad),"empty open").size()==0,"empty plaintext");
        // Случайные 96-bit nonces: вероятность совпадения двух вызовов
        // ~2^-96. Это smoke check CSPRNG plumbing, не тест энтропии.
        require(empty.nonce!=sealed.nonce,"new nonce per seal");
    }
    std::string read(const std::filesystem::path& path)
    {
        std::ifstream file(path,std::ios::binary);
        require(bool(file),"open test fixture file");
        return {std::istreambuf_iterator<char>(file),std::istreambuf_iterator<char>()};
    }
    void write(const std::filesystem::path& path,ByteView data)
    {
        std::ofstream file(path,std::ios::binary|std::ios::trunc);
        file.write(reinterpret_cast<const char*>(data.data()),static_cast<std::streamsize>(data.size()));
        require(bool(file),"write test signature");
    }
    void rsa(const std::filesystem::path& dir)
    {
        const auto private_pem=read(dir/"private.pem"), public_pem=read(dir/"public.pem"), encrypted=read(dir/"encrypted.pem");
        auto key=take(Key::private_pem(private_pem),"RSA import private");
        auto pub=take(Key::public_pem(public_pem),"RSA import public");
        require(key.kind()==KeyKind::rsa && pub.kind()==KeyKind::rsa && key.has_private() && !pub.has_private(),"RSA kinds");
        require(!Key::private_pem(encrypted) && !Key::private_pem(encrypted,bytes("wrong password")),"no interactive password fallback");
        auto decrypted=take(Key::private_pem(encrypted,bytes("qxs-test-only")),"encrypted PKCS8");
        require(!Key::private_pem(read(dir/"weak.pem")) && !Key::private_pem(read(dir/"ec.pem")),"weak/unsupported key rejected");
        require(!Key::private_pem(private_pem+private_pem) && !Key::private_pem(public_pem) && !Key::public_pem(private_pem),"strict key import");
        require(!Key::public_pem(public_pem+"not whitespace") && !Key::private_pem("garbage\n"+private_pem),"no ignored data");
        auto exported=take(key.export_public_pem(),"RSA export public");
        auto exported_key=take(Key::public_pem(exported),"RSA reimport public");
        const auto message=read(dir/"message.bin");
        const auto pkcs=read(dir/"cli-pkcs.sig"), pss=read(dir/"cli-pss.sig");
        require(take(pub.verify(Signature::rsa_pkcs1_sha256,bytes(message),bytes(pkcs)),"CLI PKCS verify"),"CLI PKCS interoperability");
        require(take(pub.verify(Signature::rsa_pss_sha256,bytes(message),bytes(pss)),"CLI PSS verify"),"CLI PSS interoperability");
        auto ours=take(key.sign(Signature::rsa_pkcs1_sha256,bytes(message)),"RSA sign");
        require(constant_time_equal(ours,bytes(pkcs)),"PKCS1 deterministic equality");
        require(take(decrypted.sign(Signature::rsa_pkcs1_sha256,bytes(message)),"encrypted sign")==ours,"encrypted private correct");
        require(take(exported_key.verify(Signature::rsa_pkcs1_sha256,bytes(message),ours),"exported verify"),"public roundtrip");
        require(!take(pub.verify(Signature::rsa_pkcs1_sha256,bytes("wrong"),ours),"wrong message"),"wrong message rejected");
        require(!take(pub.verify(Signature::rsa_pss_sha256,bytes(message),ours),"wrong padding"),"wrong padding rejected");
        require(!pub.sign(Signature::rsa_pkcs1_sha256,bytes(message)) && !key.sign(Signature::ed25519,bytes(message)),"wrong algorithm/key usage");
        write(dir/"qxs-pkcs.sig",ours);
        auto ours_pss=take(key.sign(Signature::rsa_pss_sha256,bytes(message)),"RSA PSS sign");
        require(take(pub.verify(Signature::rsa_pss_sha256,bytes(message),ours_pss),"RSA PSS verify"),"PSS roundtrip");
        write(dir/"qxs-pss.sig",ours_pss);
    }
}
int main(int argc,char** argv)
{
    if(argc==3 && std::string_view(argv[1])=="--rsa") return qxs_test::run("RSA",[&]{rsa(argv[2]);});
    return qxs_test::run("Crypto",[]{hashes(); secrets(); ed25519(); aead();});
}
