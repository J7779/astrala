# astrala_crypto: hashes, MACs, KDFs, AEAD, signatures, password hashes, TOTP.
# macOS: system libraries only (CommonCrypto in libSystem, Security.framework, CoreFoundation).
# Linux / Windows: OpenSSL 3 (hashes, HMAC, PBKDF2, AES, random, ECDSA/RSA) and ICU (Unicode lower case).
# Hand-written on every system: scrypt, GHASH, Ed25519, DER/PEM, TOTP, JWT.
set(_crypto_sources bytes.cpp codec.cpp hash.cpp kdf.cpp password.cpp aead.cpp export_envelope.cpp der.cpp signature.cpp ed25519.cpp totp.cpp)
set(_crypto_libs "")
if(ASTRALA_MACOS)
  list(APPEND _crypto_sources hash_apple.cpp signature_apple.cpp)
else()
  list(APPEND _crypto_sources hash_openssl.cpp signature_openssl.cpp)
  set(_crypto_libs astrala::openssl astrala::icu)
  if(ASTRALA_WINDOWS)
    list(APPEND _crypto_libs advapi32)   # private files: owner-only DACL (export_envelope.cpp)
  endif()
endif()
set(_crypto_tests
  ${CMAKE_SOURCE_DIR}/tests/crypto/main.cpp
  ${CMAKE_SOURCE_DIR}/tests/crypto/hash_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/crypto/kdf_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/crypto/aead_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/crypto/password_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/crypto/signature_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/crypto/ed25519_test.cpp
  ${CMAKE_SOURCE_DIR}/tests/crypto/totp_test.cpp)
set(_crypto_deps "")
# JWT and the update-feed check use astrala::Json: built when the base library is configured
# (ASTRALA_ONLY="base;crypto"); the rest of the library depends on nothing but result.hpp.
if(TARGET astrala_base)
  list(APPEND _crypto_sources jwt.cpp update_feed.cpp)
  list(APPEND _crypto_tests ${CMAKE_SOURCE_DIR}/tests/crypto/jwt_test.cpp)
  set(_crypto_deps base)
endif()
astrala_library(crypto SOURCES ${_crypto_sources} DEPS ${_crypto_deps} FRAMEWORKS Security CoreFoundation LIBS ${_crypto_libs})
# Always optimised: without it one password check (scrypt) takes over 8 seconds, longer than sign-in waits.
target_compile_options(astrala_crypto PRIVATE $<$<CONFIG:Debug>:-O2>)
astrala_test(crypto SOURCES ${_crypto_tests})
target_compile_definitions(test_crypto PRIVATE ASTRALA_CRYPTO_FIXTURES="${CMAKE_SOURCE_DIR}/tests/crypto/fixtures")

# The C++ -> Python direction of the cross-check (check_cpp_outputs.py) was replaced on 2026-12-10 by C++ tests
# against Python-made goldens: export containers re-sealed byte-identically, AES-GCM seals equal to Python's, and the
# C++-made password hashes / ECDSA signatures that Python verified once (fixtures/passwords_cpp.tsv, ecdsa_cpp.tsv).
