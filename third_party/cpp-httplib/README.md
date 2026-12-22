# cpp-httplib vendored pin

MIT, unmodified single header and license from official v0.72.0 release:
https://github.com/yhirose/cpp-httplib/releases/tag/v0.72.0

| File | SHA-256 | Git blob SHA-1 |
|---|---|---|
| httplib.h | f80415b523826eba32ce12cbcea998e90b0af70074216335baa1b61c677e5ed6 | 9d24c9e8011096b888082cfae5ba75899cfa3899 |
| LICENSE | 4b45cbe16d7b71b89ae6127e26e0d90a029198ca5e958ad8e3d0b8bbed364d8b | 3e5ed359a2bb16f52c383745c25f14bb7a81c9e4 |

Only the HTTP transport target includes this header, with explicit bounded
request-line/header/URI/backlog settings. No network fetch during build.
TLS, compression, WebSocket routes, file mounts and client mode are not used.
See LICENSE for original MIT terms.
