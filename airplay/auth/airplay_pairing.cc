/*
 * airplay_pairing.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include "av_cast/airplay/auth/airplay_pairing.h"

#include <cstring>
#include <string_view>

#include "base/logging.h"

extern "C" {
#include "playfair.h"
}

namespace ave {
namespace cast {
namespace airplay {

namespace {

constexpr std::string_view kPairVerifyKeySalt = "Pair-Verify-AES-Key";
constexpr std::string_view kPairVerifyIvSalt = "Pair-Verify-AES-IV";

// FairPlay SAP v3 stage 1 reply messages indexed by request mode byte req[14]
// (modes 0..3), matching UxPlay / RPiPlay playfair.
constexpr std::array<std::array<uint8_t, kFairPlaySetupRespSize>, 4>
    kFpV3SetupReply = {{
        {0x46, 0x50, 0x4c, 0x59, 0x03, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x82,
         0x02, 0x00, 0x0f, 0x9f, 0x3f, 0x9e, 0x0a, 0x25, 0x21, 0xdb, 0xdf, 0x31,
         0x2a, 0xb2, 0xbf, 0xb2, 0x9e, 0x8d, 0x23, 0x2b, 0x63, 0x76, 0xa8, 0xc8,
         0x18, 0x70, 0x1d, 0x22, 0xae, 0x93, 0xd8, 0x27, 0x37, 0xfe, 0xaf, 0x9d,
         0xb4, 0xfd, 0xf4, 0x1c, 0x2d, 0xba, 0x9d, 0x1f, 0x49, 0xca, 0xaa, 0xbf,
         0x65, 0x91, 0xac, 0x1f, 0x7b, 0xc6, 0xf7, 0xe0, 0x66, 0x3d, 0x21, 0xaf,
         0xe0, 0x15, 0x65, 0x95, 0x3e, 0xab, 0x81, 0xf4, 0x18, 0xce, 0xed, 0x09,
         0x5a, 0xdb, 0x7c, 0x3d, 0x0e, 0x25, 0x49, 0x09, 0xa7, 0x98, 0x31, 0xd4,
         0x9c, 0x39, 0x82, 0x97, 0x34, 0x34, 0xfa, 0xcb, 0x42, 0xc6, 0x3a, 0x1c,
         0xd9, 0x11, 0xa6, 0xfe, 0x94, 0x1a, 0x8a, 0x6d, 0x4a, 0x74, 0x3b, 0x46,
         0xc3, 0xa7, 0x64, 0x9e, 0x44, 0xc7, 0x89, 0x55, 0xe4, 0x9d, 0x81, 0x55,
         0x00, 0x95, 0x49, 0xc4, 0xe2, 0xf7, 0xa3, 0xf6, 0xd5, 0xba},
        {0x46, 0x50, 0x4c, 0x59, 0x03, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x82,
         0x02, 0x01, 0xcf, 0x32, 0xa2, 0x57, 0x14, 0xb2, 0x52, 0x4f, 0x8a, 0xa0,
         0xad, 0x7a, 0xf1, 0x64, 0xe3, 0x7b, 0xcf, 0x44, 0x24, 0xe2, 0x00, 0x04,
         0x7e, 0xfc, 0x0a, 0xd6, 0x7a, 0xfc, 0xd9, 0x5d, 0xed, 0x1c, 0x27, 0x30,
         0xbb, 0x59, 0x1b, 0x96, 0x2e, 0xd6, 0x3a, 0x9c, 0x4d, 0xed, 0x88, 0xba,
         0x8f, 0xc7, 0x8d, 0xe6, 0x4d, 0x91, 0xcc, 0xfd, 0x5c, 0x7b, 0x56, 0xda,
         0x88, 0xe3, 0x1f, 0x5c, 0xce, 0xaf, 0xc7, 0x43, 0x19, 0x95, 0xa0, 0x16,
         0x65, 0xa5, 0x4e, 0x19, 0x39, 0xd2, 0x5b, 0x94, 0xdb, 0x64, 0xb9, 0xe4,
         0x5d, 0x8d, 0x06, 0x3e, 0x1e, 0x6a, 0xf0, 0x7e, 0x96, 0x56, 0x16, 0x2b,
         0x0e, 0xfa, 0x40, 0x42, 0x75, 0xea, 0x5a, 0x44, 0xd9, 0x59, 0x1c, 0x72,
         0x56, 0xb9, 0xfb, 0xe6, 0x51, 0x38, 0x98, 0xb8, 0x02, 0x27, 0x72, 0x19,
         0x88, 0x57, 0x16, 0x50, 0x94, 0x2a, 0xd9, 0x46, 0x68, 0x8a},
        {0x46, 0x50, 0x4c, 0x59, 0x03, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x82,
         0x02, 0x02, 0xc1, 0x69, 0xa3, 0x52, 0xee, 0xed, 0x35, 0xb1, 0x8c, 0xdd,
         0x9c, 0x58, 0xd6, 0x4f, 0x16, 0xc1, 0x51, 0x9a, 0x89, 0xeb, 0x53, 0x17,
         0xbd, 0x0d, 0x43, 0x36, 0xcd, 0x68, 0xf6, 0x38, 0xff, 0x9d, 0x01, 0x6a,
         0x5b, 0x52, 0xb7, 0xfa, 0x92, 0x16, 0xb2, 0xb6, 0x54, 0x82, 0xc7, 0x84,
         0x44, 0x11, 0x81, 0x21, 0xa2, 0xc7, 0xfe, 0xd8, 0x3d, 0xb7, 0x11, 0x9e,
         0x91, 0x82, 0xaa, 0xd7, 0xd1, 0x8c, 0x70, 0x63, 0xe2, 0xa4, 0x57, 0x55,
         0x59, 0x10, 0xaf, 0x9e, 0x0e, 0xfc, 0x76, 0x34, 0x7d, 0x16, 0x40, 0x43,
         0x80, 0x7f, 0x58, 0x1e, 0xe4, 0xfb, 0xe4, 0x2c, 0xa9, 0xde, 0xdc, 0x1b,
         0x5e, 0xb2, 0xa3, 0xaa, 0x3d, 0x2e, 0xcd, 0x59, 0xe7, 0xee, 0xe7, 0x0b,
         0x36, 0x29, 0xf2, 0x2a, 0xfd, 0x16, 0x1d, 0x87, 0x73, 0x53, 0xdd, 0xb9,
         0x9a, 0xdc, 0x8e, 0x07, 0x00, 0x6e, 0x56, 0xf8, 0x50, 0xce},
        {0x46, 0x50, 0x4c, 0x59, 0x03, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x82,
         0x02, 0x03, 0x90, 0x01, 0xe1, 0x72, 0x7e, 0x0f, 0x57, 0xf9, 0xf5, 0x88,
         0x0d, 0xb1, 0x04, 0xa6, 0x25, 0x7a, 0x23, 0xf5, 0xcf, 0xff, 0x1a, 0xbb,
         0xe1, 0xe9, 0x30, 0x45, 0x25, 0x1a, 0xfb, 0x97, 0xeb, 0x9f, 0xc0, 0x01,
         0x1e, 0xbe, 0x0f, 0x3a, 0x81, 0xdf, 0x5b, 0x69, 0x1d, 0x76, 0xac, 0xb2,
         0xf7, 0xa5, 0xc7, 0x08, 0xe3, 0xd3, 0x28, 0xf5, 0x6b, 0xb3, 0x9d, 0xbd,
         0xe5, 0xf2, 0x9c, 0x8a, 0x17, 0xf4, 0x81, 0x48, 0x7e, 0x3a, 0xe8, 0x63,
         0xc6, 0x78, 0x32, 0x54, 0x22, 0xe6, 0xf7, 0x8e, 0x16, 0x6d, 0x18, 0xaa,
         0x7f, 0xd6, 0x36, 0x25, 0x8b, 0xce, 0x28, 0x72, 0x6f, 0x66, 0x1f, 0x73,
         0x88, 0x93, 0xce, 0x44, 0x31, 0x1e, 0x4b, 0xe6, 0xc0, 0x53, 0x51, 0x93,
         0xe5, 0xef, 0x72, 0xe8, 0x68, 0x62, 0x33, 0x72, 0x9c, 0x22, 0x7d, 0x82,
         0x0c, 0x99, 0x94, 0x45, 0xd8, 0x92, 0x46, 0xc8, 0xc3, 0x59},
    }};

constexpr std::array<uint8_t, 12> kFpV3HandshakeHeader = {
    0x46, 0x50, 0x4c, 0x59, 0x03, 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x14};

}  // namespace

AirPlayPairing::AirPlayPairing(const Ed25519KeyPair* server_identity)
    : server_identity_(server_identity) {}

void AirPlayPairing::DerivePairVerifyAesKeyAndIv(Aes128Key* key,
                                                 Aes128Key* iv) const {
  const Sha512Digest key_hash = Sha512({
      {reinterpret_cast<const uint8_t*>(kPairVerifyKeySalt.data()),
       kPairVerifyKeySalt.size()},
      {ecdh_secret_.data(), ecdh_secret_.size()},
  });
  const Sha512Digest iv_hash = Sha512({
      {reinterpret_cast<const uint8_t*>(kPairVerifyIvSalt.data()),
       kPairVerifyIvSalt.size()},
      {ecdh_secret_.data(), ecdh_secret_.size()},
  });
  std::memcpy(key->data(), key_hash.data(), key->size());
  std::memcpy(iv->data(), iv_hash.data(), iv->size());
}

status_t AirPlayPairing::HandlePairSetup(const uint8_t* req,
                                         size_t req_len,
                                         std::vector<uint8_t>* resp) {
  if (!server_identity_ || !server_identity_->is_valid() || !resp) {
    return NO_INIT;
  }
  if (!req || req_len != kEd25519KeySize) {
    AVE_LOG(LS_WARNING) << "AirPlayPairing: invalid /pair-setup length="
                        << req_len;
    return BAD_VALUE;
  }

  const Ed25519Key pub = server_identity_->PublicKey();
  resp->assign(pub.begin(), pub.end());
  setup_done_ = true;
  return OK;
}

status_t AirPlayPairing::HandlePairVerify(const uint8_t* req,
                                          size_t req_len,
                                          std::vector<uint8_t>* resp) {
  if (!server_identity_ || !server_identity_->is_valid() || !resp) {
    return NO_INIT;
  }
  if (!req || req_len < 4) {
    return BAD_VALUE;
  }

  const uint8_t step = req[0];
  if (step == 1) {
    if (req_len != 4 + kX25519KeySize + kEd25519KeySize) {
      AVE_LOG(LS_WARNING) << "AirPlayPairing: invalid /pair-verify step 1 len="
                          << req_len;
      return BAD_VALUE;
    }

    std::memcpy(client_ecdh_pub_.data(), req + 4, kX25519KeySize);
    std::memcpy(client_ed_pub_.data(), req + 4 + kX25519KeySize,
                kEd25519KeySize);

    status_t err = X25519KeyPair::Generate(&server_ecdh_);
    if (err != OK) {
      return err;
    }
    err = server_ecdh_.DeriveSharedSecret(client_ecdh_pub_, &ecdh_secret_);
    if (err != OK) {
      return err;
    }
    has_ecdh_secret_ = true;

    // Sign (server_ecdh_pub || client_ecdh_pub) with server Ed25519 identity.
    const X25519Key server_pub = server_ecdh_.PublicKey();
    std::array<uint8_t, kX25519KeySize * 2> sig_msg{};
    std::memcpy(sig_msg.data(), server_pub.data(), kX25519KeySize);
    std::memcpy(sig_msg.data() + kX25519KeySize, client_ecdh_pub_.data(),
                kX25519KeySize);

    Ed25519Signature sig{};
    err = server_identity_->Sign(sig_msg.data(), sig_msg.size(), &sig);
    if (err != OK) {
      return err;
    }

    Aes128Key aes_key{};
    Aes128Key aes_iv{};
    DerivePairVerifyAesKeyAndIv(&aes_key, &aes_iv);

    Aes128CtrCipher cipher;
    err = cipher.Init(aes_key, aes_iv);
    if (err != OK) {
      return err;
    }
    Ed25519Signature enc_sig{};
    err = cipher.Process(sig.data(), enc_sig.data(), sig.size());
    if (err != OK) {
      return err;
    }

    resp->resize(kX25519KeySize + kEd25519SigSize);
    std::memcpy(resp->data(), server_pub.data(), kX25519KeySize);
    std::memcpy(resp->data() + kX25519KeySize, enc_sig.data(), kEd25519SigSize);

    handshake_done_ = true;
    verified_ = false;
    return OK;
  }

  if (step == 0) {
    if (!handshake_done_ || req_len != 4 + kEd25519SigSize) {
      AVE_LOG(LS_WARNING) << "AirPlayPairing: invalid /pair-verify step 2 len="
                          << req_len;
      return BAD_VALUE;
    }

    Aes128Key aes_key{};
    Aes128Key aes_iv{};
    DerivePairVerifyAesKeyAndIv(&aes_key, &aes_iv);

    Aes128CtrCipher cipher;
    status_t err = cipher.Init(aes_key, aes_iv);
    if (err != OK) {
      return err;
    }
    // Advance keystream past the 64-byte server signature block from step 1.
    std::array<uint8_t, kEd25519SigSize> dummy_in{};
    std::array<uint8_t, kEd25519SigSize> dummy_out{};
    err = cipher.Process(dummy_in.data(), dummy_out.data(), dummy_in.size());
    if (err != OK) {
      return err;
    }

    Ed25519Signature client_sig{};
    err = cipher.Process(req + 4, client_sig.data(), client_sig.size());
    if (err != OK) {
      return err;
    }

    // Verify client signature over (client_ecdh_pub || server_ecdh_pub).
    const X25519Key server_pub = server_ecdh_.PublicKey();
    std::array<uint8_t, kX25519KeySize * 2> sig_msg{};
    std::memcpy(sig_msg.data(), client_ecdh_pub_.data(), kX25519KeySize);
    std::memcpy(sig_msg.data() + kX25519KeySize, server_pub.data(),
                kX25519KeySize);

    if (!Ed25519KeyPair::Verify(client_ed_pub_, sig_msg.data(), sig_msg.size(),
                                client_sig)) {
      AVE_LOG(LS_WARNING)
          << "AirPlayPairing: client /pair-verify Ed25519 signature invalid";
      return PERMISSION_DENIED;
    }

    verified_ = true;
    resp->clear();
    return OK;
  }

  return BAD_VALUE;
}

status_t AirPlayPairing::HandleFpSetup(const uint8_t* req,
                                       size_t req_len,
                                       std::vector<uint8_t>* resp) {
  if (!req || !resp) {
    return BAD_VALUE;
  }
  if (req_len == kFairPlaySetupReqSize) {
    if (req[4] != 0x03 || req[14] >= 4) {
      AVE_LOG(LS_WARNING) << "AirPlayPairing: unsupported FairPlay setup v="
                          << static_cast<int>(req[4])
                          << " mode=" << static_cast<int>(req[14]);
      return NOT_SUPPORTED;
    }
    const uint8_t mode = req[14];
    resp->assign(std::begin(kFpV3SetupReply[mode]),
                 std::end(kFpV3SetupReply[mode]));
    has_fp_keymsg_ = false;
    return OK;
  }

  if (req_len == kFairPlayHandshakeReqSize) {
    if (req[4] != 0x03 || req[12] >= 4) {
      AVE_LOG(LS_WARNING) << "AirPlayPairing: unsupported FairPlay handshake v="
                          << static_cast<int>(req[4]);
      return NOT_SUPPORTED;
    }
    std::memcpy(fp_keymsg_.data(), req, kFairPlayHandshakeReqSize);
    has_fp_keymsg_ = true;

    resp->resize(kFairPlayHandshakeRespSize);
    std::memcpy(resp->data(), kFpV3HandshakeHeader.data(),
                kFpV3HandshakeHeader.size());
    std::memcpy(resp->data() + kFpV3HandshakeHeader.size(), req + 144, 20);
    return OK;
  }

  AVE_LOG(LS_WARNING) << "AirPlayPairing: invalid /fp-setup length=" << req_len;
  return BAD_VALUE;
}

status_t AirPlayPairing::DecryptFairPlayKey(const uint8_t* ekey,
                                            size_t ekey_len,
                                            Aes128Key* out_key) const {
  if (!ekey || ekey_len != kFairPlayEkeySize || !out_key) {
    return BAD_VALUE;
  }
  if (!has_fp_keymsg_) {
    return INVALID_OPERATION;
  }

  std::array<uint8_t, kFairPlayHandshakeReqSize> keymsg_copy = fp_keymsg_;
  std::array<uint8_t, kFairPlayEkeySize> ekey_copy{};
  std::memcpy(ekey_copy.data(), ekey, kFairPlayEkeySize);
  out_key->fill(0);

  playfair_decrypt(keymsg_copy.data(), ekey_copy.data(), out_key->data());
  return OK;
}

}  // namespace airplay
}  // namespace cast
}  // namespace ave
