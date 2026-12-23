#pragma once

/**
 * @file qbuem/crypto/crypto.hpp
 * @brief All of the cryptography in qbuem-stack.
 * @ingroup qbuem_crypto
 *
 * | Header | What | Standard |
 * |---|---|---|
 * | secretbox.hpp | encryption and password hashes without anything to get wrong | |
 * | jwt.hpp | tokens signed with HS256 | RFC 7515, 7519 |
 * | random.hpp | random bytes from the kernel | |
 * | sha256.hpp, sha512.hpp | SHA-224, -256, -384, -512, -512/224, -512/256 | FIPS 180-4 |
 * | hmac.hpp | HMAC-SHA-256, HMAC-SHA-512 | RFC 2104 |
 * | hkdf.hpp, pbkdf2.hpp | keys from keys, keys from passwords | RFC 5869, RFC 8018 |
 * | aes_gcm.hpp | AES-128-GCM, AES-256-GCM; needs a processor with AES instructions | SP 800-38D |
 * | chacha20_poly1305.hpp | ChaCha20-Poly1305, on every processor | RFC 8439 |
 * | rsa.hpp | checks RSA signatures (PKCS#1 v1.5, SHA-256) | RFC 8017 |
 * | base64.hpp | Base64 and Base64url | RFC 4648 |
 * | siphash.hpp | a keyed 64-bit hash for tables | |
 *
 * Nothing here needs another library. The instructions for AES, SHA-2 and carry-less
 * multiplication are used where the processor has them, which is found out when the program
 * runs. There is no AES without them: tables of it can be read out through the cache.
 *
 * Not in here: TLS (put a proxy in front of the server), elliptic curves, and making RSA
 * signatures. This code has been compared with OpenSSL, but nobody has certified it.
 */

#include <qbuem/crypto/aes_gcm.hpp>
#include <qbuem/crypto/base64.hpp>
#include <qbuem/crypto/chacha20.hpp>
#include <qbuem/crypto/chacha20_poly1305.hpp>
#include <qbuem/crypto/hkdf.hpp>
#include <qbuem/crypto/hmac.hpp>
#include <qbuem/crypto/jwt.hpp>
#include <qbuem/crypto/pbkdf2.hpp>
#include <qbuem/crypto/poly1305.hpp>
#include <qbuem/crypto/random.hpp>
#include <qbuem/crypto/rsa.hpp>
#include <qbuem/crypto/secretbox.hpp>
#include <qbuem/crypto/secure_zero.hpp>
#include <qbuem/crypto/sha256.hpp>
#include <qbuem/crypto/sha512.hpp>
#include <qbuem/crypto/siphash.hpp>
