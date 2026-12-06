/*
 * airplay_auth_test.cc
 * Copyright (C) 2026 youfa.song <vsyfar@gmail.com>
 *
 * Distributed under terms of the GPLv2 license.
 */

#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

#include "av_cast/airplay/auth/airplay_crypto.h"
#include "av_cast/airplay/auth/airplay_pairing.h"
#include "test/gtest.h"

namespace ave {
namespace cast {
namespace airplay {
namespace {

TEST(AirPlayAuthTest, Ed25519AndX25519Primitives) {
  Ed25519KeyPair ed;
  ASSERT_EQ(Ed25519KeyPair::Generate(&ed), OK);

  const std::string_view msg = "airplay-screen-mirror-test";
  Ed25519Signature sig{};
  ASSERT_EQ(
      ed.Sign(reinterpret_cast<const uint8_t*>(msg.data()), msg.size(), &sig),
      OK);
  EXPECT_TRUE(Ed25519KeyPair::Verify(
      ed.PublicKey(), reinterpret_cast<const uint8_t*>(msg.data()), msg.size(),
      sig));

  sig[0] ^= 0xFF;
  EXPECT_FALSE(Ed25519KeyPair::Verify(
      ed.PublicKey(), reinterpret_cast<const uint8_t*>(msg.data()), msg.size(),
      sig));

  X25519KeyPair a;
  X25519KeyPair b;
  ASSERT_EQ(X25519KeyPair::Generate(&a), OK);
  ASSERT_EQ(X25519KeyPair::Generate(&b), OK);

  X25519Key sec_a{};
  X25519Key sec_b{};
  ASSERT_EQ(a.DeriveSharedSecret(b.PublicKey(), &sec_a), OK);
  ASSERT_EQ(b.DeriveSharedSecret(a.PublicKey(), &sec_b), OK);
  EXPECT_EQ(sec_a, sec_b);
}

TEST(AirPlayAuthTest, Aes128CtrContinuousStreamAndCbcTrailingBytes) {
  const Aes128Key key = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  const Aes128Key iv = {15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0};

  // Continuous AES-128-CTR across arbitrary unaligned chunk boundaries.
  std::vector<uint8_t> plain(137);
  for (size_t i = 0; i < plain.size(); ++i) {
    plain[i] = static_cast<uint8_t>(i * 7 + 3);
  }

  Aes128CtrCipher enc;
  ASSERT_EQ(enc.Init(key, iv), OK);
  std::vector<uint8_t> cipher(plain.size());
  ASSERT_EQ(enc.Process(plain.data(), cipher.data(), plain.size()), OK);

  Aes128CtrCipher dec;
  ASSERT_EQ(dec.Init(key, iv), OK);
  std::vector<uint8_t> recovered(plain.size());
  const std::array<size_t, 5> chunks = {1, 5, 17, 33, 81};
  size_t off = 0;
  for (size_t len : chunks) {
    ASSERT_EQ(dec.Process(cipher.data() + off, recovered.data() + off, len),
              OK);
    off += len;
  }
  EXPECT_EQ(recovered, plain);

  // Per-packet AES-128-CBC with trailing <16 unencrypted bytes.
  Aes128CbcDecryptor cbc;
  ASSERT_EQ(cbc.Init(key, iv), OK);
  std::vector<uint8_t> audio_plain(37);
  for (size_t i = 0; i < audio_plain.size(); ++i) {
    audio_plain[i] = static_cast<uint8_t>(0xA0 + i);
  }
  std::vector<uint8_t> audio_enc(audio_plain.size());
  std::vector<uint8_t> audio_dec(audio_plain.size());
  ASSERT_EQ(cbc.EncryptPacketForTesting(audio_plain.data(), audio_enc.data(),
                                        audio_plain.size()),
            OK);
  // Last 5 bytes (37 % 16) must remain plaintext per RAOP specification.
  EXPECT_EQ(std::memcmp(audio_enc.data() + 32, audio_plain.data() + 32, 5), 0);
  ASSERT_EQ(
      cbc.DecryptPacket(audio_enc.data(), audio_dec.data(), audio_enc.size()),
      OK);
  EXPECT_EQ(audio_dec, audio_plain);
}

TEST(AirPlayAuthTest, FullPairSetupVerifyAndFpSetupHandshake) {
  Ed25519KeyPair server_ed;
  ASSERT_EQ(Ed25519KeyPair::Generate(&server_ed), OK);
  AirPlayPairing pairing(&server_ed);

  Ed25519KeyPair client_ed;
  X25519KeyPair client_ecdh;
  ASSERT_EQ(Ed25519KeyPair::Generate(&client_ed), OK);
  ASSERT_EQ(X25519KeyPair::Generate(&client_ecdh), OK);

  // 1. /pair-setup
  const Ed25519Key client_ed_pub = client_ed.PublicKey();
  std::vector<uint8_t> ps_resp;
  ASSERT_EQ(pairing.HandlePairSetup(client_ed_pub.data(), client_ed_pub.size(),
                                    &ps_resp),
            OK);
  ASSERT_EQ(ps_resp.size(), kEd25519KeySize);
  const Ed25519Key server_ed_pub = server_ed.PublicKey();
  EXPECT_EQ(std::memcmp(ps_resp.data(), server_ed_pub.data(), kEd25519KeySize),
            0);

  // 2. /pair-verify step 1
  const X25519Key client_ecdh_pub = client_ecdh.PublicKey();
  std::vector<uint8_t> pv1_req(68, 0);
  pv1_req[0] = 1;
  std::memcpy(pv1_req.data() + 4, client_ecdh_pub.data(), kX25519KeySize);
  std::memcpy(pv1_req.data() + 36, client_ed_pub.data(), kEd25519KeySize);

  std::vector<uint8_t> pv1_resp;
  ASSERT_EQ(pairing.HandlePairVerify(pv1_req.data(), pv1_req.size(), &pv1_resp),
            OK);
  ASSERT_EQ(pv1_resp.size(), 96U);

  X25519Key server_ecdh_pub{};
  std::memcpy(server_ecdh_pub.data(), pv1_resp.data(), kX25519KeySize);

  X25519Key shared_secret{};
  ASSERT_EQ(client_ecdh.DeriveSharedSecret(server_ecdh_pub, &shared_secret),
            OK);
  EXPECT_TRUE(pairing.has_ecdh_secret());
  EXPECT_EQ(pairing.ecdh_secret(), shared_secret);

  // Client derives AES key/IV and verifies server signature.
  const std::string_view kKeySalt = "Pair-Verify-AES-Key";
  const std::string_view kIvSalt = "Pair-Verify-AES-IV";
  const Sha512Digest kd = Sha512(
      {{reinterpret_cast<const uint8_t*>(kKeySalt.data()), kKeySalt.size()},
       {shared_secret.data(), shared_secret.size()}});
  const Sha512Digest id = Sha512(
      {{reinterpret_cast<const uint8_t*>(kIvSalt.data()), kIvSalt.size()},
       {shared_secret.data(), shared_secret.size()}});
  Aes128Key aes_key{};
  Aes128Key aes_iv{};
  std::memcpy(aes_key.data(), kd.data(), kAes128KeySize);
  std::memcpy(aes_iv.data(), id.data(), kAes128KeySize);

  Aes128CtrCipher client_ctr;
  ASSERT_EQ(client_ctr.Init(aes_key, aes_iv), OK);
  Ed25519Signature server_sig{};
  ASSERT_EQ(client_ctr.Process(pv1_resp.data() + 32, server_sig.data(),
                               kEd25519SigSize),
            OK);

  std::array<uint8_t, 64> server_msg{};
  std::memcpy(server_msg.data(), server_ecdh_pub.data(), 32);
  std::memcpy(server_msg.data() + 32, client_ecdh_pub.data(), 32);
  EXPECT_TRUE(Ed25519KeyPair::Verify(server_ed_pub, server_msg.data(),
                                     server_msg.size(), server_sig));

  // 3. /pair-verify step 2: client signs (client_ecdh_pub || server_ecdh_pub)
  // and encrypts with the continued AES-CTR keystream.
  std::array<uint8_t, 64> client_msg{};
  std::memcpy(client_msg.data(), client_ecdh_pub.data(), 32);
  std::memcpy(client_msg.data() + 32, server_ecdh_pub.data(), 32);
  Ed25519Signature client_sig{};
  ASSERT_EQ(client_ed.Sign(client_msg.data(), client_msg.size(), &client_sig),
            OK);

  std::vector<uint8_t> pv2_req(68, 0);
  pv2_req[0] = 0;
  ASSERT_EQ(client_ctr.Process(client_sig.data(), pv2_req.data() + 4,
                               kEd25519SigSize),
            OK);

  std::vector<uint8_t> pv2_resp;
  ASSERT_EQ(pairing.HandlePairVerify(pv2_req.data(), pv2_req.size(), &pv2_resp),
            OK);
  EXPECT_TRUE(pv2_resp.empty());
  EXPECT_TRUE(pairing.is_verified());

  // 4. /fp-setup stage 1 & stage 2
  std::vector<uint8_t> fp1_req(kFairPlaySetupReqSize, 0);
  fp1_req[0] = 'F';
  fp1_req[1] = 'P';
  fp1_req[2] = 'L';
  fp1_req[3] = 'Y';
  fp1_req[4] = 3;
  fp1_req[5] = 1;
  fp1_req[6] = 1;
  fp1_req[14] = 3;  // mode 3
  std::vector<uint8_t> fp1_resp;
  ASSERT_EQ(pairing.HandleFpSetup(fp1_req.data(), fp1_req.size(), &fp1_resp),
            OK);
  ASSERT_EQ(fp1_resp.size(), kFairPlaySetupRespSize);

  std::vector<uint8_t> fp2_req(kFairPlayHandshakeReqSize, 0x42);
  fp2_req[0] = 'F';
  fp2_req[1] = 'P';
  fp2_req[2] = 'L';
  fp2_req[3] = 'Y';
  fp2_req[4] = 3;
  fp2_req[5] = 1;
  fp2_req[6] = 3;
  fp2_req[12] = 3;
  std::vector<uint8_t> fp2_resp;
  ASSERT_EQ(pairing.HandleFpSetup(fp2_req.data(), fp2_req.size(), &fp2_resp),
            OK);
  ASSERT_EQ(fp2_resp.size(), kFairPlayHandshakeRespSize);
  EXPECT_EQ(std::memcmp(fp2_resp.data() + 12, fp2_req.data() + 144, 20), 0);
  EXPECT_TRUE(pairing.has_fairplay_keymsg());

  std::array<uint8_t, kFairPlayEkeySize> ekey{};
  ekey.fill(0x55);
  Aes128Key decrypted_key{};
  ASSERT_EQ(
      pairing.DecryptFairPlayKey(ekey.data(), ekey.size(), &decrypted_key), OK);
}

}  // namespace
}  // namespace airplay
}  // namespace cast
}  // namespace ave
