#include "RequestContext.h"
#include <cstdlib>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <stdexcept>
namespace modelgate
{
namespace
{
std::string Hex(const unsigned char *b, std::size_t n)
{
    static const char h[] = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (std::size_t i = 0; i < n; ++i)
    {
        s += h[b[i] >> 4];
        s += h[b[i] & 15];
    }
    return s;
}
} // namespace
std::string RandomId()
{
    unsigned char b[24];
    if (RAND_bytes(b, sizeof b) != 1)
        throw std::runtime_error("RANDOM_FAILED");
    return Hex(b, sizeof b);
}
std::string Digest(const std::string &s)
{
    unsigned char b[EVP_MAX_MD_SIZE];
    unsigned n = 0;
    if (EVP_Digest(s.data(), s.size(), b, &n, EVP_sha256(), nullptr) != 1)
        throw std::runtime_error("DIGEST_FAILED");
    return Hex(b, n);
}
bool SecureEqual(const std::string &a, const std::string &b)
{
    return a.size() == b.size() && CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}
std::string Env(const std::string &n)
{
    const char *p = n.empty() ? nullptr : std::getenv(n.c_str());
    return p ? p : "";
}
long long UnixMillis()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
} // namespace modelgate
