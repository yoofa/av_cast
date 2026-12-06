/*
 * airplay_crypto.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/auth/airplay_crypto.h"

#include <openssl/evp.h>
#include <openssl/sha.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

namespace ave {
namespace cast {
namespace airplay {

Sha512Digest Sha512(
    std::initializer_list<std::pair<const uint8_t*, size_t>> chunks) {
  Sha512Digest digest{};
  SHA512_CTX ctx;
  SHA512_Init(&ctx);
  for (const auto& [ptr, len] : chunks) {
    if (ptr && len > 0) {
      SHA512_Update(&ctx, ptr, len);
    }
  }
  SHA512_Final(digest.data(), &ctx);
  return digest;
}

Aes128Key DeriveSessionAudioKey(const Aes128Key& fairplay_aes_key,
                                const X25519Key& ecdh_secret) {
  const Sha512Digest digest = Sha512({
      {fairplay_aes_key.data(), fairplay_aes_key.size()},
      {ecdh_secret.data(), ecdh_secret.size()},
  });
  Aes128Key out{};
  std::memcpy(out.data(), digest.data(), out.size());
  return out;
}

void DeriveMirrorStreamKeyAndIv(const Aes128Key& session_aes_key,
                                uint64_t stream_connection_id,
                                Aes128Key* out_key,
                                Aes128Key* out_iv) {
  const std::string key_prefix =
      "AirPlayStreamKey" + std::to_string(stream_connection_id);
  const std::string iv_prefix =
      "AirPlayStreamIV" + std::to_string(stream_connection_id);

  if (out_key) {
    const Sha512Digest key_hash = Sha512({
        {reinterpret_cast<const uint8_t*>(key_prefix.data()),
         key_prefix.size()},
        {session_aes_key.data(), session_aes_key.size()},
    });
    std::memcpy(out_key->data(), key_hash.data(), out_key->size());
  }
  if (out_iv) {
    const Sha512Digest iv_hash = Sha512({
        {reinterpret_cast<const uint8_t*>(iv_prefix.data()), iv_prefix.size()},
        {session_aes_key.data(), session_aes_key.size()},
    });
    std::memcpy(out_iv->data(), iv_hash.data(), out_iv->size());
  }
}

// =============================================================================
// Ed25519KeyPair
// =============================================================================

struct Ed25519KeyPair::Impl {
  EVP_PKEY* pkey = nullptr;
  ~Impl() {
    if (pkey) {
      EVP_PKEY_free(pkey);
    }
  }
};

Ed25519KeyPair::Ed25519KeyPair() = default;
Ed25519KeyPair::~Ed25519KeyPair() = default;
Ed25519KeyPair::Ed25519KeyPair(Ed25519KeyPair&&) noexcept = default;
Ed25519KeyPair& Ed25519KeyPair::operator=(Ed25519KeyPair&&) noexcept = default;

// static
status_t Ed25519KeyPair::Generate(Ed25519KeyPair* out) {
  if (!out) {
    return BAD_VALUE;
  }
  EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
  if (!pctx) {
    return NO_MEMORY;
  }
  EVP_PKEY* pkey = nullptr;
  const bool ok =
      EVP_PKEY_keygen_init(pctx) == 1 && EVP_PKEY_keygen(pctx, &pkey) == 1;
  EVP_PKEY_CTX_free(pctx);
  if (!ok || !pkey) {
    return UNKNOWN_ERROR;
  }
  auto impl = std::make_unique<Impl>();
  impl->pkey = pkey;
  out->impl_ = std::move(impl);
  return OK;
}

// static
status_t Ed25519KeyPair::FromSeed(const Ed25519Key& seed, Ed25519KeyPair* out) {
  if (!out) {
    return BAD_VALUE;
  }
  EVP_PKEY* pkey = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr,
                                                seed.data(), seed.size());
  if (!pkey) {
    return BAD_VALUE;
  }
  auto impl = std::make_unique<Impl>();
  impl->pkey = pkey;
  out->impl_ = std::move(impl);
  return OK;
}

Ed25519Key Ed25519KeyPair::PublicKey() const {
  Ed25519Key pub{};
  if (!impl_ || !impl_->pkey) {
    return pub;
  }
  size_t len = pub.size();
  EVP_PKEY_get_raw_public_key(impl_->pkey, pub.data(), &len);
  return pub;
}

status_t Ed25519KeyPair::Sign(const uint8_t* data,
                              size_t size,
                              Ed25519Signature* sig_out) const {
  if (!impl_ || !impl_->pkey || !data || !sig_out) {
    return BAD_VALUE;
  }
  EVP_MD_CTX* md_ctx = EVP_MD_CTX_new();
  if (!md_ctx) {
    return NO_MEMORY;
  }
  size_t sig_len = sig_out->size();
  const bool ok =
      EVP_DigestSignInit(md_ctx, nullptr, nullptr, nullptr, impl_->pkey) == 1 &&
      EVP_DigestSign(md_ctx, sig_out->data(), &sig_len, data, size) == 1 &&
      sig_len == sig_out->size();
  EVP_MD_CTX_free(md_ctx);
  return ok ? OK : UNKNOWN_ERROR;
}

// static
bool Ed25519KeyPair::Verify(const Ed25519Key& public_key,
                            const uint8_t* data,
                            size_t size,
                            const Ed25519Signature& signature) {
  if (!data) {
    return false;
  }
  EVP_PKEY* pkey = EVP_PKEY_new_raw_public_key(
      EVP_PKEY_ED25519, nullptr, public_key.data(), public_key.size());
  if (!pkey) {
    return false;
  }
  EVP_MD_CTX* md_ctx = EVP_MD_CTX_new();
  if (!md_ctx) {
    EVP_PKEY_free(pkey);
    return false;
  }
  const bool ok =
      EVP_DigestVerifyInit(md_ctx, nullptr, nullptr, nullptr, pkey) == 1 &&
      EVP_DigestVerify(md_ctx, signature.data(), signature.size(), data,
                       size) == 1;
  EVP_MD_CTX_free(md_ctx);
  EVP_PKEY_free(pkey);
  return ok;
}

// =============================================================================
// X25519KeyPair
// =============================================================================

struct X25519KeyPair::Impl {
  EVP_PKEY* pkey = nullptr;
  ~Impl() {
    if (pkey) {
      EVP_PKEY_free(pkey);
    }
  }
};

X25519KeyPair::X25519KeyPair() = default;
X25519KeyPair::~X25519KeyPair() = default;
X25519KeyPair::X25519KeyPair(X25519KeyPair&&) noexcept = default;
X25519KeyPair& X25519KeyPair::operator=(X25519KeyPair&&) noexcept = default;

// static
status_t X25519KeyPair::Generate(X25519KeyPair* out) {
  if (!out) {
    return BAD_VALUE;
  }
  EVP_PKEY_CTX* pctx = EVP_PKEY_CTX_new_id(EVP_PKEY_X25519, nullptr);
  if (!pctx) {
    return NO_MEMORY;
  }
  EVP_PKEY* pkey = nullptr;
  const bool ok =
      EVP_PKEY_keygen_init(pctx) == 1 && EVP_PKEY_keygen(pctx, &pkey) == 1;
  EVP_PKEY_CTX_free(pctx);
  if (!ok || !pkey) {
    return UNKNOWN_ERROR;
  }
  auto impl = std::make_unique<Impl>();
  impl->pkey = pkey;
  out->impl_ = std::move(impl);
  return OK;
}

// static
status_t X25519KeyPair::FromPrivateKey(const X25519Key& private_key,
                                       X25519KeyPair* out) {
  if (!out) {
    return BAD_VALUE;
  }
  EVP_PKEY* pkey = EVP_PKEY_new_raw_private_key(
      EVP_PKEY_X25519, nullptr, private_key.data(), private_key.size());
  if (!pkey) {
    return BAD_VALUE;
  }
  auto impl = std::make_unique<Impl>();
  impl->pkey = pkey;
  out->impl_ = std::move(impl);
  return OK;
}

X25519Key X25519KeyPair::PublicKey() const {
  X25519Key pub{};
  if (!impl_ || !impl_->pkey) {
    return pub;
  }
  size_t len = pub.size();
  EVP_PKEY_get_raw_public_key(impl_->pkey, pub.data(), &len);
  return pub;
}

status_t X25519KeyPair::DeriveSharedSecret(const X25519Key& peer_public_key,
                                           X25519Key* secret_out) const {
  if (!impl_ || !impl_->pkey || !secret_out) {
    return BAD_VALUE;
  }
  EVP_PKEY* peer = EVP_PKEY_new_raw_public_key(
      EVP_PKEY_X25519, nullptr, peer_public_key.data(), peer_public_key.size());
  if (!peer) {
    return BAD_VALUE;
  }
  EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new(impl_->pkey, nullptr);
  if (!ctx) {
    EVP_PKEY_free(peer);
    return NO_MEMORY;
  }
  size_t secret_len = secret_out->size();
  const bool ok = EVP_PKEY_derive_init(ctx) == 1 &&
                  EVP_PKEY_derive_set_peer(ctx, peer) == 1 &&
                  EVP_PKEY_derive(ctx, secret_out->data(), &secret_len) == 1 &&
                  secret_len == secret_out->size();
  EVP_PKEY_CTX_free(ctx);
  EVP_PKEY_free(peer);
  return ok ? OK : UNKNOWN_ERROR;
}

// =============================================================================
// Aes128CtrCipher
// =============================================================================

struct Aes128CtrCipher::Impl {
  EVP_CIPHER_CTX* ctx = nullptr;
  ~Impl() {
    if (ctx) {
      EVP_CIPHER_CTX_free(ctx);
    }
  }
};

Aes128CtrCipher::Aes128CtrCipher() = default;
Aes128CtrCipher::~Aes128CtrCipher() = default;
Aes128CtrCipher::Aes128CtrCipher(Aes128CtrCipher&&) noexcept = default;
Aes128CtrCipher& Aes128CtrCipher::operator=(Aes128CtrCipher&&) noexcept =
    default;

status_t Aes128CtrCipher::Init(const Aes128Key& key, const Aes128Key& iv) {
  auto impl = std::make_unique<Impl>();
  impl->ctx = EVP_CIPHER_CTX_new();
  if (!impl->ctx) {
    return NO_MEMORY;
  }
  if (EVP_EncryptInit_ex(impl->ctx, EVP_aes_128_ctr(), nullptr, key.data(),
                         iv.data()) != 1) {
    return UNKNOWN_ERROR;
  }
  EVP_CIPHER_CTX_set_padding(impl->ctx, 0);
  impl_ = std::move(impl);
  return OK;
}

status_t Aes128CtrCipher::Process(const uint8_t* input,
                                  uint8_t* output,
                                  size_t size) {
  if (!impl_ || !impl_->ctx) {
    return NO_INIT;
  }
  if (size == 0) {
    return OK;
  }
  if (!input || !output) {
    return BAD_VALUE;
  }
  int out_len = 0;
  if (EVP_EncryptUpdate(impl_->ctx, output, &out_len, input,
                        static_cast<int>(size)) != 1) {
    return UNKNOWN_ERROR;
  }
  return OK;
}

void Aes128CtrCipher::Reset() {
  impl_.reset();
}

// =============================================================================
// Aes128CbcDecryptor
// =============================================================================

struct Aes128CbcDecryptor::Impl {
  Aes128Key key{};
  Aes128Key iv{};
  EVP_CIPHER_CTX* ctx = nullptr;
  ~Impl() {
    if (ctx) {
      EVP_CIPHER_CTX_free(ctx);
    }
  }
};

Aes128CbcDecryptor::Aes128CbcDecryptor() = default;
Aes128CbcDecryptor::~Aes128CbcDecryptor() = default;
Aes128CbcDecryptor::Aes128CbcDecryptor(Aes128CbcDecryptor&&) noexcept = default;
Aes128CbcDecryptor& Aes128CbcDecryptor::operator=(
    Aes128CbcDecryptor&&) noexcept = default;

status_t Aes128CbcDecryptor::Init(const Aes128Key& key, const Aes128Key& iv) {
  auto impl = std::make_unique<Impl>();
  impl->key = key;
  impl->iv = iv;
  impl->ctx = EVP_CIPHER_CTX_new();
  if (!impl->ctx) {
    return NO_MEMORY;
  }
  impl_ = std::move(impl);
  return OK;
}

status_t Aes128CbcDecryptor::DecryptPacket(const uint8_t* input,
                                           uint8_t* output,
                                           size_t size) {
  if (!impl_ || !impl_->ctx) {
    return NO_INIT;
  }
  if (size == 0) {
    return OK;
  }
  if (!input || !output) {
    return BAD_VALUE;
  }
  const size_t encrypted_len = (size / kAes128BlockSize) * kAes128BlockSize;
  if (encrypted_len > 0) {
    if (EVP_DecryptInit_ex(impl_->ctx, EVP_aes_128_cbc(), nullptr,
                           impl_->key.data(), impl_->iv.data()) != 1) {
      return UNKNOWN_ERROR;
    }
    EVP_CIPHER_CTX_set_padding(impl_->ctx, 0);
    int out_len = 0;
    if (EVP_DecryptUpdate(impl_->ctx, output, &out_len, input,
                          static_cast<int>(encrypted_len)) != 1) {
      return UNKNOWN_ERROR;
    }
  }
  if (size > encrypted_len) {
    std::memcpy(output + encrypted_len, input + encrypted_len,
                size - encrypted_len);
  }
  return OK;
}

status_t Aes128CbcDecryptor::EncryptPacketForTesting(const uint8_t* input,
                                                     uint8_t* output,
                                                     size_t size) {
  if (!impl_ || !impl_->ctx) {
    return NO_INIT;
  }
  if (size == 0) {
    return OK;
  }
  if (!input || !output) {
    return BAD_VALUE;
  }
  const size_t encrypted_len = (size / kAes128BlockSize) * kAes128BlockSize;
  if (encrypted_len > 0) {
    if (EVP_EncryptInit_ex(impl_->ctx, EVP_aes_128_cbc(), nullptr,
                           impl_->key.data(), impl_->iv.data()) != 1) {
      return UNKNOWN_ERROR;
    }
    EVP_CIPHER_CTX_set_padding(impl_->ctx, 0);
    int out_len = 0;
    if (EVP_EncryptUpdate(impl_->ctx, output, &out_len, input,
                          static_cast<int>(encrypted_len)) != 1) {
      return UNKNOWN_ERROR;
    }
  }
  if (size > encrypted_len) {
    std::memcpy(output + encrypted_len, input + encrypted_len,
                size - encrypted_len);
  }
  return OK;
}

// =============================================================================
// Formatting helpers
// =============================================================================

std::string BytesToHexLower(const uint8_t* data, size_t size) {
  static constexpr const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(size * 2);
  for (size_t i = 0; i < size; ++i) {
    out.push_back(kHex[(data[i] >> 4) & 0x0F]);
    out.push_back(kHex[data[i] & 0x0F]);
  }
  return out;
}

std::string FormatMacColonUpper(const std::array<uint8_t, 6>& mac) {
  std::array<char, 18> buf{};
  std::snprintf(buf.data(), buf.size(), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0],
                mac[1], mac[2], mac[3], mac[4], mac[5]);
  return {buf.data()};
}

std::string FormatMacPlainUpper(const std::array<uint8_t, 6>& mac) {
  std::array<char, 13> buf{};
  std::snprintf(buf.data(), buf.size(), "%02X%02X%02X%02X%02X%02X", mac[0],
                mac[1], mac[2], mac[3], mac[4], mac[5]);
  return {buf.data()};
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
