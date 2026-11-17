# Install script for directory: /srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include

# Set the install prefix
if(NOT DEFINED CMAKE_INSTALL_PREFIX)
  set(CMAKE_INSTALL_PREFIX "/usr/local")
endif()
string(REGEX REPLACE "/$" "" CMAKE_INSTALL_PREFIX "${CMAKE_INSTALL_PREFIX}")

# Set the install configuration name.
if(NOT DEFINED CMAKE_INSTALL_CONFIG_NAME)
  if(BUILD_TYPE)
    string(REGEX REPLACE "^[^A-Za-z0-9_]+" ""
           CMAKE_INSTALL_CONFIG_NAME "${BUILD_TYPE}")
  else()
    set(CMAKE_INSTALL_CONFIG_NAME "")
  endif()
  message(STATUS "Install configuration: \"${CMAKE_INSTALL_CONFIG_NAME}\"")
endif()

# Set the component getting installed.
if(NOT CMAKE_INSTALL_COMPONENT)
  if(COMPONENT)
    message(STATUS "Install component: \"${COMPONENT}\"")
    set(CMAKE_INSTALL_COMPONENT "${COMPONENT}")
  else()
    set(CMAKE_INSTALL_COMPONENT)
  endif()
endif()

# Is this installation the result of a crosscompile?
if(NOT DEFINED CMAKE_CROSSCOMPILING)
  set(CMAKE_CROSSCOMPILING "TRUE")
endif()

# Set path to fallback-tool for dependency-resolution.
if(NOT DEFINED CMAKE_OBJDUMP)
  set(CMAKE_OBJDUMP "/srv/kouki-workspace/_scratch/esp-tools/tools/xtensa-esp-elf/esp-14.2.0_20241119/xtensa-esp-elf/bin/xtensa-esp32s3-elf-objdump")
endif()

if(CMAKE_INSTALL_COMPONENT STREQUAL "Unspecified" OR NOT CMAKE_INSTALL_COMPONENT)
  file(INSTALL DESTINATION "${CMAKE_INSTALL_PREFIX}/include/mbedtls" TYPE FILE PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ FILES
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/aes.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/aria.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/asn1.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/asn1write.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/base64.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/bignum.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/block_cipher.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/build_info.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/camellia.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ccm.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/chacha20.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/chachapoly.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/check_config.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/cipher.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/cmac.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/compat-2.x.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/config_adjust_legacy_crypto.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/config_adjust_legacy_from_psa.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/config_adjust_psa_from_legacy.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/config_adjust_psa_superset_legacy.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/config_adjust_ssl.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/config_adjust_x509.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/config_psa.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/constant_time.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ctr_drbg.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/debug.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/des.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/dhm.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ecdh.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ecdsa.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ecjpake.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ecp.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/entropy.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/error.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/gcm.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/hkdf.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/hmac_drbg.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/lms.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/mbedtls_config.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/md.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/md5.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/memory_buffer_alloc.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/net_sockets.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/nist_kw.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/oid.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/pem.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/pk.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/pkcs12.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/pkcs5.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/pkcs7.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/platform.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/platform_time.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/platform_util.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/poly1305.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/private_access.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/psa_util.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ripemd160.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/rsa.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/sha1.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/sha256.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/sha3.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/sha512.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ssl.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ssl_cache.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ssl_ciphersuites.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ssl_cookie.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/ssl_ticket.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/threading.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/timing.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/version.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/x509.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/x509_crl.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/x509_crt.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/mbedtls/x509_csr.h"
    )
endif()

if(CMAKE_INSTALL_COMPONENT STREQUAL "Unspecified" OR NOT CMAKE_INSTALL_COMPONENT)
  file(INSTALL DESTINATION "${CMAKE_INSTALL_PREFIX}/include/psa" TYPE FILE PERMISSIONS OWNER_READ OWNER_WRITE GROUP_READ WORLD_READ FILES
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/build_info.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_adjust_auto_enabled.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_adjust_config_dependencies.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_adjust_config_key_pair_types.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_adjust_config_synonyms.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_builtin_composites.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_builtin_key_derivation.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_builtin_primitives.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_compat.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_config.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_driver_common.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_driver_contexts_composites.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_driver_contexts_key_derivation.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_driver_contexts_primitives.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_extra.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_legacy.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_platform.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_se_driver.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_sizes.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_struct.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_types.h"
    "/srv/kouki-workspace/_scratch/esp-idf/components/mbedtls/mbedtls/include/psa/crypto_values.h"
    )
endif()

string(REPLACE ";" "\n" CMAKE_INSTALL_MANIFEST_CONTENT
       "${CMAKE_INSTALL_MANIFEST_FILES}")
if(CMAKE_INSTALL_LOCAL_ONLY)
  file(WRITE "/srv/kouki-workspace/kouki-station/firmware/_scratch/build-master/esp-idf/mbedtls/mbedtls/include/install_local_manifest.txt"
     "${CMAKE_INSTALL_MANIFEST_CONTENT}")
endif()
