These PEM files are **public test fixtures**, never deployment credentials.

`ca.pem` signs `localhost.pem` (valid 2020–2040) and `expired.pem`
(expired in 2021). Both leaf certificates use the deliberately published
`localhost-key.pem` P-256 private key and contain SANs `localhost` and
`127.0.0.1`, with the serverAuth extended usage. The CA private key is not kept.

Tests explicitly load this CA. Do not install it into an operating-system trust
store or use these certificates to protect real traffic. A deployment needs its
own trusted certificate chain and private key.

`localhost-chain.pem` combines `localhost.pem` and `ca.pem` in that order so
the client verification callback test can check the peer-supplied DER chain.

`sni-ca.pem` is a separate public test CA. It signs `a.example.pem` and
`b.example.pem` (valid 2020–2040), each with its own deliberately published P-256
private key and only its matching DNS SAN. `a.example.pem` also has the IPv6 IP
SAN `::1` for transport-family and IP-identity verification tests. Both are
serverAuth leaf certificates. The CA private key is not kept. These fixtures
exercise independent SNI selection, application-supplied in-memory roots and
failure isolation; they are never deployment credentials.

`ocsp-ca.pem` is a third public test CA (valid 2026–2046). It signs the leaf in
`ocsp-localhost-chain.pem` (serial 1001, `localhost-key.pem`, SANs `localhost` and
`127.0.0.1`), which is followed by the CA in that file, and the three DER OCSP
responses, valid until 2046: `ocsp-good.der` reports the leaf as good,
`ocsp-revoked.der` reports it as revoked, and `ocsp-other.der` answers only for
serial 1002. They were made with `openssl ocsp -index`; the CA private key is not
kept.

`localhost-key-encrypted.pem` is `localhost-key.pem` as encrypted PKCS#8 (PBES2,
AES-256-CBC, HMAC-SHA256) with the published password `pace-test-password`.

`client-ca.pem` signs `client-ecdsa.pem`, `client-rsa-pss.pem` and
`client-ed25519.pem` for mutual TLS tests. The corresponding `-key.pem` files
are public test keys. Each leaf has the clientAuth extended usage and is valid
from 2020 to 2045. The CA private key is absent.

The `policy-*.pem` fixtures exercise the level 2 chain policy. The P-256
`policy-ca.pem` trust anchor has a SHA-1 self-signature. It signs a strong
leaf, a SHA-1 leaf, a SHA-1 intermediate and an RSA-1024 intermediate.
The two intermediate fixtures also contain their SHA-256-signed leaf.
The leaves use `localhost-key.pem` and allow both server and client
authentication. The issuing private keys are absent.
The `policy-ocsp-*.der` staples answer for the strong leaf. They embed a
delegated OCSP responder certificate signed with either SHA-256 or SHA-1.
Both responses are signed with SHA-256.

`platform-ca.pem` is a public test CA (valid 2019–2046) for the Apple platform
trust evaluation tests. It signs the leaf in `platform-localhost-chain.pem`
(serial 2001, `localhost-key.pem`, SANs `localhost` and `127.0.0.1`, serverAuth),
which is followed by the CA in that file. The leaf's validity starts on
2019-06-01, before Apple's 825-day limit for TLS server certificates took effect,
so the Security framework accepts it until 2046. `platform-ocsp-good.der` reports
the leaf as good until 2046. The CA private key is not kept.
