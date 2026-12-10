#include <qxs/encoding.hpp>
int main()
{
    // Encoding — независимый byte codec, не криптографический API.
    auto encoded=qxs::encoding::base64_encode(qxs::encoding::bytes("foo"));
    if (!encoded || *encoded!="Zm9v") return 1;
    auto decoded=qxs::encoding::base64_decode(*encoded);
    return decoded && decoded->size()==3 && decoded->front()==std::byte{0x66} ? 0 : 1;
}
