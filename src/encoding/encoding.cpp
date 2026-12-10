#include <qxs/encoding.hpp>
#include <cstdint>

namespace qxs::encoding
{
    namespace
    {
        constexpr std::string_view lower = "0123456789abcdef";
        constexpr std::string_view upper = "0123456789ABCDEF";
        constexpr std::string_view standard = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        constexpr std::string_view url = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
        auto invalid() { return std::unexpected(std::make_error_code(std::errc::invalid_argument)); }
        auto malformed() { return std::unexpected(std::make_error_code(std::errc::illegal_byte_sequence)); }
        auto too_large() { return std::unexpected(std::make_error_code(std::errc::value_too_large)); }
        unsigned octet(std::byte b) noexcept { return std::to_integer<unsigned>(b); }
        int nibble(char c) noexcept
        {
            if (c >= '0' && c <= '9') return c-'0';
            if (c >= 'A' && c <= 'F') return c-'A'+10;
            if (c >= 'a' && c <= 'f') return c-'a'+10;
            return -1;
        }
        bool unreserved(unsigned c) noexcept
        {
            return (c>='A'&&c<='Z') || (c>='a'&&c<='z') || (c>='0'&&c<='9') ||
                c=='-' || c=='.' || c=='_' || c=='~';
        }
        bool valid(Base64 profile) noexcept
        { return profile==Base64::standard_padded || profile==Base64::url_unpadded; }
        int sextet(char c,Base64 profile) noexcept
        {
            if (c>='A'&&c<='Z') return c-'A';
            if (c>='a'&&c<='z') return c-'a'+26;
            if (c>='0'&&c<='9') return c-'0'+52;
            if (c==(profile==Base64::standard_padded?'+':'-')) return 62;
            if (c==(profile==Base64::standard_padded?'/':'_')) return 63;
            return -1;
        }
    }
    Result<std::string> hex_encode(ByteView input,HexCase letter_case)
    {
        if (letter_case!=HexCase::lower && letter_case!=HexCase::upper) return invalid();
        if (input.size()>max_bytes) return too_large();
        const auto alphabet=letter_case==HexCase::lower?lower:upper;
        std::string out(input.size()*2,'\0');
        std::size_t i=0;
        for (auto b:input) { auto n=octet(b); out[i++]=alphabet[n>>4]; out[i++]=alphabet[n&15U]; }
        return out;
    }
    Result<Bytes> hex_decode(std::string_view input,std::size_t limit)
    {
        if (limit>max_bytes) return invalid();
        if (input.size()>limit*2) return too_large();
        if (input.size()%2!=0) return malformed();
        Bytes out(input.size()/2);
        for (std::size_t i=0;i<out.size();++i)
        {
            const int a=nibble(input[2*i]), b=nibble(input[2*i+1]);
            if (a<0 || b<0) return malformed();
            out[i]=static_cast<std::byte>((a<<4)|b);
        }
        return out;
    }
    Result<std::string> base64_encode(ByteView input,Base64 profile)
    {
        if (!valid(profile)) return invalid();
        if (input.size()>max_bytes) return too_large();
        const auto alphabet=profile==Base64::standard_padded?standard:url;
        // 3 octets -> 4 sextets. Держим в accumulator только остаточные
        // биты, поэтому даже длинный вход не переполняет unsigned.
        std::string out;
        out.reserve((input.size()+2)/3*4);
        unsigned accumulator=0, bits=0;
        for (const auto b:input)
        {
            accumulator=(accumulator<<8)|octet(b); bits+=8;
            while (bits>=6)
            {
                bits-=6; out.push_back(alphabet[(accumulator>>bits)&63U]);
            }
            accumulator &= (1U<<bits)-1U;
        }
        if (bits!=0) out.push_back(alphabet[(accumulator<<(6-bits))&63U]);
        if (profile==Base64::standard_padded) while (out.size()%4!=0) out.push_back('=');
        return out;
    }
    Result<Bytes> base64_decode(std::string_view input,Base64 profile,std::size_t limit)
    {
        if (!valid(profile) || limit>max_bytes) return invalid();
        // До любой аллокации ограничиваем encoded input. Точная длина
        // результата вычисляется после проверки допустимого padding.
        if (input.size()>(limit+2)/3*4) return too_large();
        std::size_t pad=0;
        if (profile==Base64::standard_padded)
        {
            if (input.size()%4!=0) return malformed();
            while (!input.empty() && input.back()=='=')
            {
                if (++pad>2) return malformed();
                input.remove_suffix(1);
            }
        }
        const auto remainder=input.size()%4;
        if (remainder==1) return malformed();
        if (profile==Base64::standard_padded && pad!=(4-remainder)%4) return malformed();
        const auto output_size=input.size()/4*3+(remainder==0?0:remainder-1);
        if (output_size>limit) return too_large();
        Bytes out;
        out.reserve(output_size);
        unsigned accumulator=0,bits=0;
        for (const char c:input)
        {
            const int n=sextet(c,profile);
            if (n<0) return malformed();
            accumulator=(accumulator<<6)|static_cast<unsigned>(n); bits+=6;
            if (bits>=8)
            {
                bits-=8; out.push_back(static_cast<std::byte>((accumulator>>bits)&255U));
            }
            accumulator &= (1U<<bits)-1U;
        }
        // Каноничность: 'Zh==' не является допустимым представлением 'f'
        // (вместо 'Zg=='), хотя permissive decoder может его принять.
        if (accumulator!=0 || out.size()!=output_size) return malformed();
        return out;
    }
    Result<std::string> percent_encode(ByteView input)
    {
        if (input.size()>max_bytes) return too_large();
        std::string out;
        std::size_t n=0;
        for (const auto b:input) n+=unreserved(octet(b))?1U:3U;
        out.reserve(n);
        for (const auto b:input)
        {
            const auto v=octet(b);
            if (unreserved(v)) out.push_back(static_cast<char>(v));
            else { out.push_back('%'); out.push_back(upper[v>>4]); out.push_back(upper[v&15U]); }
        }
        return out;
    }
    Result<Bytes> percent_decode(std::string_view input,std::size_t limit)
    {
        if (limit>max_bytes) return invalid();
        if (input.size()>limit*3) return too_large();
        // Первый проход проверяет синтаксис и точный размер до выделения
        // памяти. Второй выполняет decode. Не возвращаем частичный результат.
        std::size_t n=0;
        for (std::size_t i=0;i<input.size();++i)
        {
            if (input[i]=='%')
            {
                if (input.size()-i<3 || nibble(input[i+1])<0 || nibble(input[i+2])<0) return malformed();
                i+=2;
            }
            if (++n>limit) return too_large();
        }
        Bytes out;
        out.reserve(n);
        for (std::size_t i=0;i<input.size();++i)
        {
            if (input[i]=='%') { out.push_back(static_cast<std::byte>((nibble(input[i+1])<<4)|nibble(input[i+2]))); i+=2; }
            else out.push_back(static_cast<std::byte>(static_cast<unsigned char>(input[i])));
        }
        return out;
    }
}
