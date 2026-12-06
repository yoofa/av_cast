/*
 * airplay_pairing.h
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#ifndef AV_CAST_AIRPLAY_AUTH_AIRPLAY_PAIRING_H_
#define AV_CAST_AIRPLAY_AUTH_AIRPLAY_PAIRING_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "av_cast/airplay/auth/airplay_crypto.h"
#include "base/errors.h"

namespace ave {
namespace cast {
namespace airplay {

constexpr size_t kFairPlayEkeySize = 72;
constexpr size_t kFairPlaySetupReqSize = 16;
constexpr size_t kFairPlaySetupRespSize = 142;
constexpr size_t kFairPlayHandshakeReqSize = 164;
constexpr size_t kFairPlayHandshakeRespSize = 32;

// Per-session AirPlay pairing & FairPlay SAP v3 state machine:
//   - POST /pair-setup  (32B client Ed25519 PK -> 32B server Ed25519 PK)
//   - POST /pair-verify step 1 (68B: [1,0,0,0][client X25519][client Ed25519]
//                                -> 96B: [server X25519][AES-CTR(Ed25519 sig)])
//   - POST /pair-verify step 2 (68B: [0,0,0,0][AES-CTR(client Ed25519 sig)]
//                                -> 0B 200 OK)
//   - POST /fp-setup stage 1 (16B FPLY -> 142B FPLY)
//   - POST /fp-setup stage 2 (164B FPLY -> 32B FPLY)
//   - FairPlayDecryptKey (72B ekey -> 16B AES key via playfair)
class AirPlayPairing {
 public:
  // `server_identity` must outlive this AirPlayPairing instance.
  explicit AirPlayPairing(const Ed25519KeyPair* server_identity);
  ~AirPlayPairing() = default;

  AirPlayPairing(const AirPlayPairing&) = delete;
  AirPlayPairing& operator=(const AirPlayPairing&) = delete;

  status_t HandlePairSetup(const uint8_t* req,
                           size_t req_len,
                           std::vector<uint8_t>* resp);

  status_t HandlePairVerify(const uint8_t* req,
                            size_t req_len,
                            std::vector<uint8_t>* resp);

  status_t HandleFpSetup(const uint8_t* req,
                         size_t req_len,
                         std::vector<uint8_t>* resp);

  status_t DecryptFairPlayKey(const uint8_t* ekey,
                              size_t ekey_len,
                              Aes128Key* out_key) const;

  bool is_verified() const { return verified_; }
  bool has_ecdh_secret() const { return has_ecdh_secret_; }
  const X25519Key& ecdh_secret() const { return ecdh_secret_; }
  bool has_fairplay_keymsg() const { return has_fp_keymsg_; }

 private:
  void DerivePairVerifyAesKeyAndIv(Aes128Key* key, Aes128Key* iv) const;

  const Ed25519KeyPair* server_identity_ = nullptr;

  bool setup_done_ = false;
  bool handshake_done_ = false;
  bool verified_ = false;
  bool has_ecdh_secret_ = false;

  X25519KeyPair server_ecdh_;
  X25519Key client_ecdh_pub_{};
  Ed25519Key client_ed_pub_{};
  X25519Key ecdh_secret_{};

  bool has_fp_keymsg_ = false;
  std::array<uint8_t, kFairPlayHandshakeReqSize> fp_keymsg_{};
};

}  // namespace airplay
}  // namespace cast
}  // namespace ave

#endif  // AV_CAST_AIRPLAY_AUTH_AIRPLAY_PAIRING_H_
