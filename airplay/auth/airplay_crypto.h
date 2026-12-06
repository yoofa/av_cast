/*
 * airplay_crypto.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AUTH_AIRPLAY_CRYPTO_H_
#define AV_CAST_AIRPLAY_AUTH_AIRPLAY_CRYPTO_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>

#include "base/errors.h"

namespace ave {
namespace cast {
namespace airplay {

constexpr size_t kEd25519KeySize = 32;
constexpr size_t kEd25519SigSize = 64;
constexpr size_t kX25519KeySize = 32;
constexpr size_t kAes128KeySize = 16;
constexpr size_t kAes128BlockSize = 16;
constexpr size_t kSha512DigestSize = 64;

using Ed25519Key = std::array<uint8_t, kEd25519KeySize>;
using Ed25519Signature = std::array<uint8_t, kEd25519SigSize>;
using X25519Key = std::array<uint8_t, kX25519KeySize>;
using Aes128Key = std::array<uint8_t, kAes128KeySize>;
using Sha512Digest = std::array<uint8_t, kSha512DigestSize>;

// Computes SHA-512 over a sequence of byte spans.
Sha512Digest Sha512(
    std::initializer_list<std::pair<const uint8_t*, size_t>> chunks);

// Derives the AirPlay session audio AES key: SHA-512(aes_key ||
// ecdh_secret)[0..16].
Aes128Key DeriveSessionAudioKey(const Aes128Key& fairplay_aes_key,
                                const X25519Key& ecdh_secret);

// Derives AirPlay video mirror stream AES-128-CTR key and IV:
//   key = SHA-512("AirPlayStreamKey" + stream_id + session_aes_key)[0..16]
//   iv  = SHA-512("AirPlayStreamIV"  + stream_id + session_aes_key)[0..16]
void DeriveMirrorStreamKeyAndIv(const Aes128Key& session_aes_key,
                                uint64_t stream_connection_id,
                                Aes128Key* out_key,
                                Aes128Key* out_iv);

// Ed25519 identity keypair backed by OpenSSL EVP.
class Ed25519KeyPair {
 public:
  Ed25519KeyPair();
  ~Ed25519KeyPair();

  Ed25519KeyPair(const Ed25519KeyPair&) = delete;
  Ed25519KeyPair& operator=(const Ed25519KeyPair&) = delete;
  Ed25519KeyPair(Ed25519KeyPair&&) noexcept;
  Ed25519KeyPair& operator=(Ed25519KeyPair&&) noexcept;

  static status_t Generate(Ed25519KeyPair* out);
  static status_t FromSeed(const Ed25519Key& seed, Ed25519KeyPair* out);

  bool is_valid() const { return impl_ != nullptr; }
  Ed25519Key PublicKey() const;
  status_t Sign(const uint8_t* data,
                size_t size,
                Ed25519Signature* sig_out) const;

  static bool Verify(const Ed25519Key& public_key,
                     const uint8_t* data,
                     size_t size,
                     const Ed25519Signature& signature);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Ephemeral X25519 ECDH keypair backed by OpenSSL EVP.
class X25519KeyPair {
 public:
  X25519KeyPair();
  ~X25519KeyPair();

  X25519KeyPair(const X25519KeyPair&) = delete;
  X25519KeyPair& operator=(const X25519KeyPair&) = delete;
  X25519KeyPair(X25519KeyPair&&) noexcept;
  X25519KeyPair& operator=(X25519KeyPair&&) noexcept;

  static status_t Generate(X25519KeyPair* out);
  static status_t FromPrivateKey(const X25519Key& private_key,
                                 X25519KeyPair* out);

  bool is_valid() const { return impl_ != nullptr; }
  X25519Key PublicKey() const;
  status_t DeriveSharedSecret(const X25519Key& peer_public_key,
                              X25519Key* secret_out) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Continuous streaming AES-128-CTR cipher (used for pair-verify signature
// encryption/decryption and AirPlay mirror video decryption).
class Aes128CtrCipher {
 public:
  Aes128CtrCipher();
  ~Aes128CtrCipher();

  Aes128CtrCipher(const Aes128CtrCipher&) = delete;
  Aes128CtrCipher& operator=(const Aes128CtrCipher&) = delete;
  Aes128CtrCipher(Aes128CtrCipher&&) noexcept;
  Aes128CtrCipher& operator=(Aes128CtrCipher&&) noexcept;

  status_t Init(const Aes128Key& key, const Aes128Key& iv);
  status_t Process(const uint8_t* input, uint8_t* output, size_t size);
  void Reset();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Per-packet AES-128-CBC decryptor for RAOP audio packets (resets IV on every
// packet; trailing bytes < 16 remain plaintext per RAOP specification).
class Aes128CbcDecryptor {
 public:
  Aes128CbcDecryptor();
  ~Aes128CbcDecryptor();

  Aes128CbcDecryptor(const Aes128CbcDecryptor&) = delete;
  Aes128CbcDecryptor& operator=(const Aes128CbcDecryptor&) = delete;
  Aes128CbcDecryptor(Aes128CbcDecryptor&&) noexcept;
  Aes128CbcDecryptor& operator=(Aes128CbcDecryptor&&) noexcept;

  status_t Init(const Aes128Key& key, const Aes128Key& iv);
  status_t DecryptPacket(const uint8_t* input, uint8_t* output, size_t size);
  status_t EncryptPacketForTesting(const uint8_t* input,
                                   uint8_t* output,
                                   size_t size);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// Hex helpers for mDNS TXT records and logging.
std::string BytesToHexLower(const uint8_t* data, size_t size);
std::string FormatMacColonUpper(const std::array<uint8_t, 6>& mac);
std::string FormatMacPlainUpper(const std::array<uint8_t, 6>& mac);

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AUTH_AIRPLAY_CRYPTO_H_
