<!-- cpp-all:
using namespace qbuem::crypto;
using namespace qbuem::middleware;
inline std::string load_secret() { return std::string(32, 'x'); }
inline std::string load_jwks() { return "{}"; }
struct Job { std::string token; int amount; };
-->
# Cryptography and access

> The code is checked against the test vectors of the standards, against OpenSSL with random inputs, and
> with fuzzing. **Nobody outside this project has audited it.** Where a certified or audited
> implementation is required, use one.
> There is no key exchange here and no signing with RSA or elliptic curves.

## What to use

| For | Use |
| :-- | :-- |
| passwords of users | `password_hash()`, `verify_password()` |
| encrypting data | `seal_easy()`, `open_easy()` |
| random keys, tokens | `random_bytes<32>()`, `csrf_token()` |
| proof that a message is from somebody with the key | `HmacSha256`, `verify_hmac_sha256()` |
| several keys from one | `hkdf_sha256()` |
| checksums, file names | `sha256()`. Never for passwords |

These are in `qbuem::crypto`.

```cpp
Result<void> secrets() {
  auto key = random_bytes<32>();
  if (!key) return unexpected(key.error());

  auto box = seal_easy(*key, "for your eyes only");
  if (!box) return unexpected(box.error());
  auto text = open_easy(*key, *box); // an error if somebody has changed it

  auto stored = password_hash("hunter2"); // salt and cost are in it
  if (!stored) return unexpected(stored.error());
  const bool ok = verify_password("hunter2", *stored);
  return ok && text ? Result<void>{} : unexpected(std::make_error_code(std::errc::permission_denied));
}
```

`password_hash()` is meant to be slow: tens of milliseconds. Run it in an
[`OffloadPool`](02-core-and-async.md#work-that-blocks), or the other connections of the thread wait. It is
PBKDF2, which costs an attacker with graphics cards less than Argon2 would.

## AES or ChaCha20

`AesGcm256` needs the AES instructions of the processor, which nearly every machine has: `create()` gives
an error without them. ChaCha20-Poly1305 runs everywhere. Where both do, AES-GCM is several times as fast.
With either, **a nonce must never be used twice with one key**. `seal_easy()` takes care of that; if you call
`seal()` yourself, you have to.

## Tokens

```cpp
int main() {
  App app;
  auto verifier = std::make_shared<Hs256JwtVerifier>(load_secret()); // at least 32 bytes
  verifier->expect_issuer("https://login.example.com").expect_audience("orders").require_expiry();
  app.use(bearer_auth(verifier));
  app.get("/me", [](const Request &req, Response &res) { res.body(req.attribute("X-Auth-Sub")); });
  return app.listen(8080) ? 0 : 1;
}
```

```mermaid
%% title: A request with a token. The second time the signature need not be checked
sequenceDiagram
  participant C as Client
  participant B as bearer_auth
  participant K as CachingTokenVerifier
  participant V as Rs256JwtVerifier
  participant H as Handler
  C->>B: Authorization: Bearer ...
  B->>K: verify
  opt not known yet
    K->>V: signature, issuer, audience, expiry
    V-->>K: claims
  end
  K-->>B: claims
  B->>H: request with X-Auth-Sub and others
```

```mermaid
%% title: Verifiers. For another kind of token derive from ITokenVerifier
classDiagram
  class ITokenVerifier {
    <<interface>>
    +verify(token)
  }
  class CachingTokenVerifier {
    +keeps results until they expire
  }
  class Rs256JwtVerifier {
    +set_keys(keys)
  }
  class HmacJwtVerifier {
    +also named Hs256JwtVerifier
  }
  ITokenVerifier <|-- HmacJwtVerifier
  ITokenVerifier <|-- Rs256JwtVerifier
  ITokenVerifier <|-- CachingTokenVerifier
```

- Claims are *attributes* of the request, not headers: a client cannot send them.
- With `HS256` everybody who can check a token can also make one. For tokens of an identity provider use
  `Rs256JwtVerifier` with its keys, and `CachingTokenVerifier` around it: checking a signature takes some
  35 µs, looking it up far less. A token that is revoked stays valid in the cache until it expires, as it
  does without a cache.

```cpp
void with_provider(App &app) {
  auto v = std::make_shared<Rs256JwtVerifier>(parse_jwks(load_jwks()));
  v->expect_issuer("https://idp.example.com/").expect_audience("my-api").require_expiry();
  app.use(bearer_auth(std::make_shared<CachingTokenVerifier>(v)));
  // later, from any thread: v->set_keys(parse_jwks(...))
}
```

Fetching the keys is up to you: [with `fetch()`](04-http-and-server.md), which needs a TLS library of your choice for https.

In a pipeline: `require_token<Job>(verifier, &Job::token)`.
