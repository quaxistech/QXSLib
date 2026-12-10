#include <qxs/encoding.hpp>
#include "math_test_support.hpp"
#include <array>
#include <random>

using namespace qxs::encoding;
using qxs_test::take;
using qxs_test::require;
namespace
{
    void test()
    {
        constexpr std::array<std::string_view,7> plain{"","f","fo","foo","foob","fooba","foobar"};
        constexpr std::array<std::string_view,7> encoded{"","Zg==","Zm8=","Zm9v","Zm9vYg==","Zm9vYmE=","Zm9vYmFy"};
        for(std::size_t i=0;i<plain.size();++i)
        {
            const auto view=bytes(plain[i]);
            require(take(base64_encode(view),"RFC4648 encode")==encoded[i],"RFC4648 known vector");
            require(take(base64_decode(encoded[i]),"RFC4648 decode")==Bytes(view.begin(),view.end()),"RFC4648 decode");
        }
        const Bytes binary{std::byte{0xfb},std::byte{0xff},std::byte{0},std::byte{0x41}};
        require(take(hex_encode(binary),"hex lower")=="fbff0041","hex lowercase");
        require(take(hex_encode(binary,HexCase::upper),"hex upper")=="FBFF0041","hex uppercase");
        require(take(hex_decode("fBfF0041"),"hex both")==binary,"hex decode");
        require(take(base64_encode(binary),"base64 binary")=="+/8AQQ==","base64 alphabet");
        require(take(base64_encode(binary,Base64::url_unpadded),"base64url binary")=="-_8AQQ","url alphabet");
        require(take(base64_decode("-_8AQQ",Base64::url_unpadded),"base64url decode")==binary,"url decode");
        for(const std::string_view s : {"Zg","Zg=","Zg===","Zh==","Zm9=","A===","====","Zg==Zg==","Zg==\n","Z g=","-_8AQQ==","Zg\t="})
            require(!base64_decode(s),"strict standard base64");
        for(const std::string_view s : {"A","Zh","Zm9","Zg==","+/8AQQ","Z g","Zg\n","_"})
            require(!base64_decode(s,Base64::url_unpadded),"strict URL base64");
        for(const std::string_view s : {"0","0x41","gg","ab cd","41\n","-1"}) require(!hex_decode(s),"strict hex");
        require(!hex_decode(std::string_view("a\0",2)),"hex NUL");
        require(!base64_decode("Zm9v",Base64::standard_padded,2) && !hex_decode("abcd",1),"decode limits");
        require(!base64_encode({},static_cast<Base64>(99)) && !hex_encode({},static_cast<HexCase>(99)),"invalid profiles");
        const auto query=bytes(std::string_view("A-Z_09.~ +/&=%\0",15));
        const auto percent=take(percent_encode(query),"percent encode");
        require(percent=="A-Z_09.~%20%2B%2F%26%3D%25%00","percent known bytes");
        require(take(percent_decode(percent),"percent decode")==Bytes(query.begin(),query.end()),"percent roundtrip");
        require(take(percent_decode("a+b%20c%2f"),"plus literal")==Bytes(bytes("a+b c/").begin(),bytes("a+b c/").end()),"percent not form encoding");
        for(const std::string_view s : {"%","%1","%g1","%zz","%+1","%%1"}) require(!percent_decode(s),"invalid percent");
        require(!percent_decode("ab",1) && !percent_decode("%20%20",1),"percent limit");
        require(take(percent_decode("",0),"empty percent").empty() && take(base64_decode("",Base64::standard_padded,0),"empty b64").empty(),"empty at limit");
        // Все 256 byte values и случайные длины (включая разные pad).
        Bytes all(256); for(std::size_t i=0;i<all.size();++i) all[i]=static_cast<std::byte>(i);
        std::mt19937 rng(173);
        for(std::size_t n=0;n<1024;++n)
        {
            Bytes sample(n);
            for(auto& b:sample) b=static_cast<std::byte>(rng()&255U);
            if(n==256) sample=all;
            require(take(hex_decode(take(hex_encode(sample),"hex")),"unhex")==sample,"hex roundtrip");
            require(take(base64_decode(take(base64_encode(sample),"base64")),"unbase64")==sample,"base64 roundtrip");
            require(take(base64_decode(take(base64_encode(sample,Base64::url_unpadded),"url64"),Base64::url_unpadded),"unurl64")==sample,"url64 roundtrip");
            require(take(percent_decode(take(percent_encode(sample),"percent")),"unpercent")==sample,"percent roundtrip");
        }
        Bytes large(max_bytes+1);
        require(!hex_encode(large) && !base64_encode(large) && !percent_encode(large),"global limit");
        require(!hex_decode("",max_bytes+1) && !base64_decode("",Base64::standard_padded,max_bytes+1) && !percent_decode("",max_bytes+1),"invalid caller limit");
    }
}
int main() { return qxs_test::run("Encoding",test); }
