# Resolve the TLS backend cpp-httplib uses.
#
# Both modes produce one INTERFACE target named `tls` carrying the
# right link libraries AND the right CPPHTTPLIB_*_SUPPORT compile
# define, so cpp-httplib's header gates compile in.
#
# DEPS=LOCAL — OpenSSL. Universally available wherever cpp-httplib
#              is packaged, and the OpenSSL-specific cpp-httplib
#              API has been stable across versions. mbedTLS support
#              in distro cpp-httplib (e.g. Debian's 0.18.7) has API
#              gaps — methods like set_ca_cert_path were gated on
#              CPPHTTPLIB_OPENSSL_SUPPORT only until later versions.
# DEPS=FETCH — mbedTLS, pinned 3.6.8. We chose mbedTLS over OpenSSL
#              for the bundled build because it's smaller, simpler,
#              and avoids dragging an OpenSSL dep into self-
#              contained Windows / macOS bundles.

if(DEPS STREQUAL "LOCAL")
  find_package(OpenSSL REQUIRED)
  if(NOT TARGET tls)
    add_library(tls INTERFACE)
    target_link_libraries(tls INTERFACE OpenSSL::SSL OpenSSL::Crypto)
    target_compile_definitions(tls INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT)
  endif()
  return()
endif()

# FETCH path: build and use mbedTLS.
include(FetchContent)
fetch_content_bundled(mbedtls mbedtls)

set(ENABLE_PROGRAMS         OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING          OFF CACHE BOOL "" FORCE)
set(MBEDTLS_AS_SUBPROJECT   ON  CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS  OFF CACHE BOOL "" FORCE)
# Threading support (see the header for why). mbedTLS attaches this as
# a PUBLIC compile definition on its targets, so http_posix.cpp sees
# the same struct layouts through `tls` below. A mismatch would be a
# silent ABI break, which is why it's a cache variable rather than an
# edit under _deps.
set(MBEDTLS_USER_CONFIG_FILE
    "${CMAKE_CURRENT_LIST_DIR}/mbedtls_user_config.h"
    CACHE FILEPATH "" FORCE)
set(LINK_WITH_PTHREAD       ON  CACHE BOOL "" FORCE)

FetchContent_Declare(
  mbedtls
  URL      https://github.com/Mbed-TLS/mbedtls/releases/download/mbedtls-3.6.8/mbedtls-3.6.8.tar.bz2
  URL_HASH SHA256=bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b
)
FetchContent_MakeAvailable(mbedtls)

if(NOT TARGET tls)
  add_library(tls INTERFACE)
  target_link_libraries(tls INTERFACE mbedtls mbedx509 mbedcrypto)
  target_compile_definitions(tls INTERFACE CPPHTTPLIB_MBEDTLS_SUPPORT)
endif()
