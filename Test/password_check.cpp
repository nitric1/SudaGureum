#include "Common.h"
#include "SCrypt.h"
#include "Utility.h"

int main() try
{
    using namespace SudaGureum;
    int assertion = 0;
    auto require = [&assertion](bool value) { ++assertion; if(!value) throw std::runtime_error(std::format("Password check {} failed", assertion)); };
    for(const auto &[bytes, encoded] : std::vector<std::pair<std::vector<uint8_t>, std::string>>{
        {{}, ""}, {{'f'}, "Zg=="}, {{'f', 'o'}, "Zm8="}, {{'f', 'o', 'o'}, "Zm9v"}})
        require(encodeBase64(bytes) == encoded);
    const std::string acceptInput = "dGhlIHNhbXBsZSBub25jZQ==258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    auto accept = hashSha1(std::vector<uint8_t>(acceptInput.begin(), acceptInput.end()));
    require(encodeBase64(accept) == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
    const std::string password = "a + space and Unicode \xEA\xB5\xAC\xEB\xA6\x84";
    auto hash = Scrypt::crypt(password);
    require(hash.starts_with("$s1$0e0801$"));
    require(Scrypt::check(password, hash));
    require(!Scrypt::check("wrong", hash));
    require(!Scrypt::check("", hash));
    require(Scrypt::check(password, hash.substr(0, hash.size() - 1)));
    require(Scrypt::crypt("").empty());
    // The existing s0 variant stores the first 32 bytes of the same derived key.
    auto delimiter = hash.rfind('$');
    auto key = decodeBase64(hash.substr(delimiter + 1));
    key.resize(32);
    auto encoded = encodeBase64(key);
    auto s0 = "$s0$e0801" + hash.substr(10, delimiter - 10 + 1) + encoded;
    require(Scrypt::check(password, s0));
    require(!Scrypt::check("wrong", s0));
    for(const auto &invalid : std::vector<std::string>{"", "$", "$s1$", hash + "$", "prefix" + hash,
        "$s2$" + hash.substr(4), "$s1$0e080x$" + hash.substr(11),
        "$s1$400801$" + hash.substr(11), "$s1$000801$" + hash.substr(11),
        "$s1$0e0001$" + hash.substr(11), "$s1$0e0800$" + hash.substr(11),
        "$s1$14ffff$" + hash.substr(11), "$s1$0e0801$$", hash.substr(0, hash.size() - 3),
        hash.substr(0, delimiter + 1), hash.substr(0, delimiter + 1) + "!" + hash.substr(delimiter + 2),
        hash.substr(0, hash.size() - 2) + "A="})
        require(!Scrypt::check(password, invalid));
    for(const auto &salt : {"A", "AA", "AAA", "AAAAA", "=AAA", "AA=A", "!!!!", "AAAA===="})
        require(!Scrypt::check(password, "$s1$0e0801$" + std::string(salt) + hash.substr(delimiter)));
    std::cout << "PASS: s1 and s0 passwords, wrong and empty passwords, malformed hashes and bounded parameters\n";
}
catch(const std::exception &error)
{
    std::cerr << error.what() << '\n';
    return 1;
}
