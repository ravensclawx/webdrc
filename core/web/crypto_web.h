#pragma once
#include <cstddef>
#include <cstdint>

namespace web_crypto {

void Sha1(const uint8_t* data, size_t len, uint8_t out[20]);
void HmacSha1(const uint8_t* key, size_t keyLen, const uint8_t* msg, size_t msgLen, uint8_t out[20]);
void Pbkdf2HmacSha1(const uint8_t* pass, size_t passLen,
                    const uint8_t* salt, size_t saltLen,
                    uint32_t iterations, uint8_t* out, size_t outLen);
void Aes128EncryptBlock(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
void Aes128DecryptBlock(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]);
void Aes128CbcDecrypt(const uint8_t key[16], const uint8_t iv[16], const uint8_t* in, uint8_t* out, size_t len);

} // namespace web_crypto
