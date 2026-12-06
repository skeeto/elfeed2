/* Appended to mbedTLS's default configuration for the bundled
 * (DEPS=FETCH) build; see cmake/FetchTLS.cmake.
 *
 * Fetch workers, preview-image threads and the download thread each
 * run TLS handshakes concurrently. Even with no shared contexts, the
 * PSA key store and RNG behind every TLS 1.3 ClientHello are process
 * globals, and mbedTLS only locks them when built with threading
 * support. Without it, parallel handshakes derive wrong keys ("SSL
 * connection failed" during Fetch All) or crash in the DRBG.
 */
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_PTHREAD
