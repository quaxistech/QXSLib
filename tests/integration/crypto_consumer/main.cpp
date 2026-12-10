#include <qxs/crypto.hpp>
#include <string_view>
int main()
{
    // Не включаем заголовки OpenSSL и не линкуем libcrypto вручную.
    std::string_view message="abc";
    auto digest=qxs::crypto::hash(qxs::crypto::Digest::sha256,std::as_bytes(std::span(message.data(),message.size())));
    return digest && digest->size()==32 && digest->front()==std::byte{0xba} ? 0 : 1;
}
