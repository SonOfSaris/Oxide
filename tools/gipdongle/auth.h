// SPDX-License-Identifier: GPL-3.0-only
//
// The GIP security handshake that authenticates a controller to the host and
// produces the session key for the radio link. Ported from xone's
// auth/auth.c and auth/crypto.c, with Linux's kernel crypto replaced by
// Windows CNG (bcrypt):
//   Copyright (C) 2023 Severin von Wnuck-Lipinski <severinvonw@outlook.de>
//   https://github.com/dlundqvist/xone (GPL-2.0-or-later)
//   Modified for this project, starting 2026-12-08; see the git history.
//
// Two versions, both shaped like TLS 1.2:
//   v1: client hello, certificate (RSA-2048 key), host secret (a random
//       48-byte premaster secret, RSA PKCS#1 v1.5 encrypted)
//   v2: client hello, certificate, ECDH P-256 key exchange
// Both end with "finished" messages over a SHA-256 transcript, and derive
// the 16-byte AES-CCMP session key with the TLS 1.2 PRF (HMAC-SHA256).
// The host always starts with v1; a v2 controller answers with v2 command
// codes, and the host restarts in v2.
#pragma once

#include "../common/gip.h"

#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <functional>
#include <string>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace gipauth {

constexpr size_t kTrailerLen = 8;  // v1 controllers need 8 zero bytes after each host packet
constexpr size_t kRandomLen = 32;
constexpr size_t kCertificateMaxLen = 1024;
constexpr size_t kPubkeyLen = 270;  // DER RSAPublicKey: 30 82 01 0a ...
constexpr size_t kSecretLen = 48;
constexpr size_t kEncryptedPmsLen = 256;
constexpr size_t kTranscriptLen = 32;
constexpr size_t kSessionKeyLen = 16;
constexpr size_t kPubkey2Len = 64;  // P-256 point, X then Y, big-endian

// The first byte of every authenticate payload.
constexpr uint8_t kCtxHandshake = 0x00, kCtxControl = 0x01;
constexpr uint8_t kCtrlComplete = 0x00;

// Handshake commands.
constexpr uint8_t kHostHello = 0x01, kClientHello = 0x02, kClientCertificate = 0x03, kHostSecret = 0x05,
                  kHostFinish = 0x07, kClientFinish = 0x08;
constexpr uint8_t kHost2Hello = 0x21, kClient2Hello = 0x22, kClient2Certificate = 0x23, kClient2Pubkey = 0x24,
                  kHost2Pubkey = 0x25, kHost2Finish = 0x26, kClient2Finish = 0x27;

// Handshake header options.
constexpr uint8_t kOptAcknowledge = 0x01, kOptRequest = 0x02, kOptFromHost = 0x40;

// Sizes of what the controller sends, as xone's structs give them.
constexpr uint16_t kClientHelloLen = 32 + 48;
constexpr uint16_t kClientFinishLen = 32 + 32;
constexpr uint16_t kClient2HelloLen = 32 + 108 + 32;
constexpr uint16_t kClient2CertLen = 4 + 136 + 32 + 20 + 576;
constexpr uint16_t kClient2PubkeyLen = 64 + 64;

// The labels the PRF is keyed with.
constexpr char kLabelMaster[] = "Master Secret";
constexpr char kLabelHostFinished[] = "Host Finished";
constexpr char kLabelDeviceFinished[] = "Device Finished";
constexpr char kLabelSessionKey[] = "EXPORTER DAWN data channel session key for controller";

// ---------------------------------------------------------------------------
// CNG helpers
// ---------------------------------------------------------------------------

inline bool Ok(NTSTATUS s) { return s >= 0; }

// One algorithm provider, closed on destruction.
class Algorithm {
public:
    Algorithm(const wchar_t* id, ULONG flags = 0) { ok_ = Ok(BCryptOpenAlgorithmProvider(&h_, id, nullptr, flags)); }
    ~Algorithm() {
        if (h_) BCryptCloseAlgorithmProvider(h_, 0);
    }
    Algorithm(const Algorithm&) = delete;
    Algorithm& operator=(const Algorithm&) = delete;
    BCRYPT_ALG_HANDLE get() const { return h_; }
    bool ok() const { return ok_; }

private:
    BCRYPT_ALG_HANDLE h_ = nullptr;
    bool ok_ = false;
};

// A key handle, destroyed on destruction.
struct Key {
    BCRYPT_KEY_HANDLE h = nullptr;
    Key() = default;
    Key(const Key&) = delete;
    Key& operator=(const Key&) = delete;
    ~Key() {
        if (h) BCryptDestroyKey(h);
    }
};

inline bool Random(uint8_t* p, size_t n) {
    return Ok(BCryptGenRandom(nullptr, p, ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

// The algorithms the handshake uses, opened once.
struct Providers {
    Algorithm sha256{BCRYPT_SHA256_ALGORITHM};
    Algorithm hmac{BCRYPT_SHA256_ALGORITHM, BCRYPT_ALG_HANDLE_HMAC_FLAG};
    Algorithm rsa{BCRYPT_RSA_ALGORITHM};
    Algorithm ecdh{BCRYPT_ECDH_P256_ALGORITHM};
    bool ok() const { return sha256.ok() && hmac.ok() && rsa.ok() && ecdh.ok(); }
};

inline Providers& Cng() {
    static Providers p;
    return p;
}

// A hash (SHA-256, or HMAC-SHA256 with a key) over several pieces.
inline bool Digest(BCRYPT_ALG_HANDLE alg, const uint8_t* key, size_t keyLen,
                   std::initializer_list<std::pair<const void*, size_t>> parts, uint8_t out[32]) {
    BCRYPT_HASH_HANDLE h = nullptr;
    if (!Ok(BCryptCreateHash(alg, &h, nullptr, 0, const_cast<uint8_t*>(key), ULONG(keyLen), 0))) return false;
    bool ok = true;
    for (const auto& part : parts)
        ok = ok && Ok(BCryptHashData(h, static_cast<PUCHAR>(const_cast<void*>(part.first)), ULONG(part.second), 0));
    ok = ok && Ok(BCryptFinishHash(h, out, 32, 0));
    BCryptDestroyHash(h);
    return ok;
}

inline bool Sha256(const uint8_t* p, size_t n, uint8_t out[32]) {
    return Digest(Cng().sha256.get(), nullptr, 0, {{p, n}}, out);
}

// The name Microsoft's driver gives a controller in its list of allowed ones,
// as in "{9a1f053b-...}": the first 16 bytes, as a GUID, of a SHA-256 over a
// fixed text with its ending zero and the certificate. Of a v2 certificate it
// takes the first 256 bytes, of a v1 one everything. Read from xboxgip.sys and
// devauthe.sys 10.0.19041.5794. Empty if the hash fails.
inline std::string MicrosoftName(const uint8_t* cert, size_t len, int version) {
    static const char kText[] = "{6d49990a-6713-46e6-bacf-c1a3527fd839}";
    if (version == 2) len = (std::min)(len, size_t(256));
    std::vector<uint8_t> all(kText, kText + sizeof kText);
    all.insert(all.end(), cert, cert + len);
    uint8_t h[32];
    if (!Sha256(all.data(), all.size(), h)) return {};
    char b[40];
    snprintf(b, sizeof b, "{%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x}", h[3], h[2], h[1],
             h[0], h[5], h[4], h[7], h[6], h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15]);
    return b;
}

// gip_auth_compute_prf: TLS 1.2's P_SHA256 with the label prepended to the seed.
//   A(1) = HMAC(key, label + seed), A(i+1) = HMAC(key, A(i))
//   output = HMAC(key, A(1) + label + seed) + HMAC(key, A(2) + label + seed) + ...
inline bool Prf(const char* label, const uint8_t* key, size_t keyLen, const uint8_t* seed, size_t seedLen, uint8_t* out,
                size_t outLen) {
    BCRYPT_ALG_HANDLE alg = Cng().hmac.get();
    size_t labelLen = strlen(label);
    uint8_t a[32], block[32];
    if (!Digest(alg, key, keyLen, {{label, labelLen}, {seed, seedLen}}, a)) return false;
    while (outLen) {
        if (!Digest(alg, key, keyLen, {{a, sizeof a}, {label, labelLen}, {seed, seedLen}}, block)) return false;
        size_t n = std::min(outLen, sizeof block);
        memcpy(out, block, n);
        out += n;
        outLen -= n;
        if (!Digest(alg, key, keyLen, {{a, sizeof a}}, a)) return false;
    }
    return true;
}

// Reads one DER length at p; returns false if it runs past end.
inline bool DerLength(const uint8_t*& p, const uint8_t* end, size_t* len) {
    if (p >= end) return false;
    uint8_t b = *p++;
    if (!(b & 0x80)) {
        *len = b;
    } else {
        int n = b & 0x7F;
        if (n < 1 || n > 2 || end - p < n) return false;
        *len = 0;
        for (int i = 0; i < n; ++i) *len = (*len << 8) | *p++;
    }
    return size_t(end - p) >= *len;
}

// Reads a DER INTEGER as big-endian bytes without leading zeros.
inline bool DerInteger(const uint8_t*& p, const uint8_t* end, std::vector<uint8_t>* v) {
    size_t len = 0;
    if (p >= end || *p++ != 0x02 || !DerLength(p, end, &len) || !len) return false;
    const uint8_t* q = p;
    p += len;
    while (len > 1 && *q == 0) {
        ++q;
        --len;
    }
    v->assign(q, q + len);
    return true;
}

// Imports a DER RSAPublicKey (SEQUENCE { modulus, exponent }) as a CNG key.
inline bool ImportRsaPublicKey(const uint8_t* der, size_t n, Key* key, std::string* why) {
    const uint8_t* p = der;
    const uint8_t* end = der + n;
    size_t len = 0;
    std::vector<uint8_t> mod, exp;
    if (p >= end || *p++ != 0x30 || !DerLength(p, end, &len) || !DerInteger(p, end, &mod) ||
        !DerInteger(p, end, &exp)) {
        *why = "the certificate's RSA key does not parse";
        return false;
    }
    std::vector<uint8_t> blob(sizeof(BCRYPT_RSAKEY_BLOB) + exp.size() + mod.size());
    auto* h = reinterpret_cast<BCRYPT_RSAKEY_BLOB*>(blob.data());
    h->Magic = BCRYPT_RSAPUBLIC_MAGIC;
    h->BitLength = ULONG(mod.size() * 8);
    h->cbPublicExp = ULONG(exp.size());
    h->cbModulus = ULONG(mod.size());
    memcpy(blob.data() + sizeof *h, exp.data(), exp.size());
    memcpy(blob.data() + sizeof *h + exp.size(), mod.data(), mod.size());
    NTSTATUS s = BCryptImportKeyPair(Cng().rsa.get(), nullptr, BCRYPT_RSAPUBLIC_BLOB, &key->h, blob.data(),
                                     ULONG(blob.size()), 0);
    if (!Ok(s)) {
        char b[64];
        snprintf(b, sizeof b, "importing the RSA key failed: 0x%08lX", static_cast<unsigned long>(s));
        *why = b;
    }
    return Ok(s);
}

// gip_auth_encrypt_rsa: PKCS#1 v1.5 encryption, output big-endian.
inline bool EncryptRsa(const Key& key, const uint8_t* in, size_t inLen, uint8_t* out, size_t outLen) {
    ULONG done = 0;
    return Ok(BCryptEncrypt(key.h, const_cast<uint8_t*>(in), ULONG(inLen), nullptr, nullptr, 0, out, ULONG(outLen), &done,
                            BCRYPT_PAD_PKCS1)) &&
           done == outLen;
}

// gip_auth_compute_ecdh: makes our P-256 key pair, returns our public point
// (X then Y, big-endian) and SHA-256 of the shared secret's X coordinate.
inline bool ComputeEcdh(const uint8_t peer[kPubkey2Len], uint8_t ours[kPubkey2Len], uint8_t secretHash[32],
                        std::string* why) {
    BCRYPT_ALG_HANDLE alg = Cng().ecdh.get();
    Key mine, theirs;
    if (!Ok(BCryptGenerateKeyPair(alg, &mine.h, 256, 0)) || !Ok(BCryptFinalizeKeyPair(mine.h, 0))) {
        *why = "generating an ECDH key failed";
        return false;
    }
    uint8_t blob[sizeof(BCRYPT_ECCKEY_BLOB) + kPubkey2Len];
    ULONG got = 0;
    if (!Ok(BCryptExportKey(mine.h, nullptr, BCRYPT_ECCPUBLIC_BLOB, blob, sizeof blob, &got, 0)) || got != sizeof blob) {
        *why = "exporting our ECDH key failed";
        return false;
    }
    memcpy(ours, blob + sizeof(BCRYPT_ECCKEY_BLOB), kPubkey2Len);
    auto* h = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(blob);
    h->dwMagic = BCRYPT_ECDH_PUBLIC_P256_MAGIC;
    h->cbKey = 32;
    memcpy(blob + sizeof *h, peer, kPubkey2Len);
    if (!Ok(BCryptImportKeyPair(alg, nullptr, BCRYPT_ECCPUBLIC_BLOB, &theirs.h, blob, sizeof blob, 0))) {
        *why = "the controller's ECDH key is not a valid P-256 point";
        return false;
    }
    BCRYPT_SECRET_HANDLE secret = nullptr;
    uint8_t raw[32];
    bool ok = Ok(BCryptSecretAgreement(mine.h, theirs.h, &secret, 0)) &&
              Ok(BCryptDeriveKey(secret, BCRYPT_KDF_RAW_SECRET, nullptr, raw, sizeof raw, &got, 0)) && got == sizeof raw;
    if (secret) BCryptDestroySecret(secret);
    if (!ok) {
        *why = "ECDH agreement failed";
        return false;
    }
    std::reverse(raw, raw + sizeof raw);  // CNG returns the raw secret little-endian
    return Sha256(raw, sizeof raw, secretHash);
}

// ---------------------------------------------------------------------------
// The handshake
// ---------------------------------------------------------------------------

class Handshake {
public:
    // Sends one GIP authenticate payload; `ack` asks for a GIP acknowledgement.
    using SendFn = std::function<bool(const std::vector<uint8_t>& payload, bool ack)>;
    using LogFn = std::function<void(const std::string&)>;
    enum class State { kRunning, kDone, kFailed };

    Handshake(SendFn send, LogFn log) : send_(std::move(send)), log_(std::move(log)) {}
    ~Handshake() {
        if (transcript_) BCryptDestroyHash(transcript_);
    }
    Handshake(const Handshake&) = delete;
    Handshake& operator=(const Handshake&) = delete;

    // gip_auth_start_handshake: always v1 first.
    bool Start() {
        if (!Cng().ok()) return Fail("Windows' crypto providers are not available");
        if (!ResetTranscript()) return Fail("cannot create the transcript hash");
        uint8_t body[kRandomLen + 4 + 4] = {};
        if (!Random(randomHost_, kRandomLen)) return Fail("no random numbers");
        memcpy(body, randomHost_, kRandomLen);
        Log("-> host hello (v1)");
        return SendPacket(kHostHello, body, sizeof body);
    }

    // gip_auth_process_pkt: one authenticate payload from the controller.
    void Process(const uint8_t* d, uint32_t len) {
        if (state_ != State::kRunning) return;
        if (len >= 2 && d[0] == kCtxControl) {
            char b[48];
            snprintf(b, sizeof b, "<- control message 0x%02X", d[1]);
            Log(b);
            return;
        }
        if (len < 6) {
            Fail("short packet");
            return;
        }
        uint8_t opts = d[1], error = d[2], cmd = d[3];
        if (error) {
            char b[64];
            snprintf(b, sizeof b, "the controller reported error 0x%02X (command 0x%02X)", error, cmd);
            Fail(b);
            return;
        }
        if (opts & kOptAcknowledge) {
            if (cmd == 0x01) {
                OnAcknowledge();
            } else {
                char b[64];
                snprintf(b, sizeof b, "the controller rejected the handshake: 0x%02X", cmd);
                Fail(b);
            }
            return;
        }
        if (len < 10) {
            Fail("short data packet");
            return;
        }
        uint8_t dataCmd = d[6];
        if (cmd != dataCmd) {  // the controller speaks v2: start over in v2
            if (version_ == 2) {
                Fail("command mismatch in v2");
                return;
            }
            version_ = 2;
            Log("<- answer in v2 command codes: restarting in v2");
            if (!ResetTranscript()) {
                Fail("cannot reset the transcript");
                return;
            }
            uint8_t body[kRandomLen + 4] = {};
            if (!Random(randomHost_, kRandomLen)) {
                Fail("no random numbers");
                return;
            }
            memcpy(body, randomHost_, kRandomLen);
            Log("-> host hello (v2)");
            SendPacket(kHost2Hello, body, sizeof body);
            return;
        }
        const uint8_t* body = d + 10;
        uint32_t bodyLen = len - 10;
        if (dataCmd == kClientFinish || dataCmd == kClient2Finish) {
            OnClientFinish(body, bodyLen);  // checked against the transcript before this packet
            return;
        }
        // xone hashes the controller's packet before its reply goes out.
        if (!Ok(BCryptHashData(transcript_, const_cast<uint8_t*>(d + 6), len - 6, 0))) {
            Fail("transcript hash failed");
            return;
        }
        switch (dataCmd) {
        case kClientHello:
        case kClient2Hello: {
            if (bodyLen < (dataCmd == kClientHello ? kClientHelloLen : kClient2HelloLen)) {
                Fail("client hello too short");
                return;
            }
            memcpy(randomClient_, body, kRandomLen);
            Log("<- client hello; -> certificate request");
            if (dataCmd == kClientHello) Request(kClientCertificate, kCertificateMaxLen);
            else Request(kClient2Certificate, kClient2CertLen);
            return;
        }
        case kClientCertificate:
            // The length from the packet's own header: nothing after the certificate counts.
            microsoftName_ = MicrosoftName(body, (std::min)(bodyLen, uint32_t(d[8] << 8 | d[9])), 1);
            return OnCertificate(body, bodyLen);
        case kClient2Certificate: {
            if (bodyLen < kClient2CertLen) {
                Fail("v2 certificate too short");
                return;
            }
            char b[128];
            snprintf(b, sizeof b, "<- certificate (v2): %.4s, chip %.32s, revision %.20s; -> public key request",
                     reinterpret_cast<const char*>(body), reinterpret_cast<const char*>(body + 140),
                     reinterpret_cast<const char*>(body + 172));
            Log(b);
            microsoftName_ = MicrosoftName(body, bodyLen, 2);
            Request(kClient2Pubkey, kClient2PubkeyLen);
            return;
        }
        case kClient2Pubkey:
            return OnPubkey(body, bodyLen);
        default: {
            char b[48];
            snprintf(b, sizeof b, "unexpected command 0x%02X", dataCmd);
            Fail(b);
        }
        }
    }

    State state() const { return state_; }
    int version() const { return version_; }
    const uint8_t* sessionKey() const { return sessionKey_; }
    const std::string& error() const { return error_; }
    // The controller's name in Microsoft's list (MicrosoftName), once its certificate is in.
    const std::string& microsoftName() const { return microsoftName_; }

private:
    bool ResetTranscript() {
        if (transcript_) BCryptDestroyHash(transcript_);
        transcript_ = nullptr;
        return Ok(BCryptCreateHash(Cng().sha256.get(), &transcript_, nullptr, 0, nullptr, 0, 0));
    }

    // gip_auth_get_transcript: the hash so far, without ending it.
    bool Transcript(uint8_t out[kTranscriptLen]) {
        BCRYPT_HASH_HANDLE copy = nullptr;
        if (!Ok(BCryptDuplicateHash(transcript_, &copy, nullptr, 0, 0))) return false;
        bool ok = Ok(BCryptFinishHash(copy, out, kTranscriptLen, 0));
        BCryptDestroyHash(copy);
        return ok;
    }

    // gip_auth_send_pkt: handshake header, data header, body, trailer. The
    // transcript covers the data header and body.
    bool SendPacket(uint8_t cmd, const uint8_t* body, size_t bodyLen) {
        uint16_t dataLen = uint16_t(4 + bodyLen);
        std::vector<uint8_t> p = {kCtxHandshake, uint8_t(kOptAcknowledge | kOptFromHost), 0x00, cmd,
                                  uint8_t(dataLen >> 8), uint8_t(dataLen)};
        p.push_back(cmd);
        p.push_back(cmd >= kHost2Hello ? 0x02 : 0x01);
        p.push_back(uint8_t(bodyLen >> 8));
        p.push_back(uint8_t(bodyLen));
        p.insert(p.end(), body, body + bodyLen);
        p.resize(p.size() + kTrailerLen, 0);
        lastSent_ = cmd;
        if (!Ok(BCryptHashData(transcript_, p.data() + 6, dataLen, 0))) return Fail("transcript hash failed");
        if (!send_(p, true)) return Fail("sending to the controller failed");
        return true;
    }

    // gip_auth_request_pkt: asks the controller for one of its packets.
    bool Request(uint8_t cmd, uint16_t len) {
        uint16_t dataLen = uint16_t(len + 4);
        std::vector<uint8_t> p = {kCtxHandshake, uint8_t(kOptRequest | kOptFromHost), 0x00, cmd,
                                  uint8_t(dataLen >> 8), uint8_t(dataLen)};
        p.resize(p.size() + kTrailerLen, 0);
        if (!send_(p, true)) return Fail("sending to the controller failed");
        return true;
    }

    // gip_auth_handle_pkt_acknowledge: the controller took our last packet.
    void OnAcknowledge() {
        switch (lastSent_) {
        case kHostHello:
            Log("<- hello acknowledged; -> client hello request");
            Request(kClientHello, kClientHelloLen);
            return;
        case kHost2Hello:
            Log("<- hello acknowledged; -> client hello request (v2)");
            Request(kClient2Hello, kClient2HelloLen);
            return;
        case kHostSecret:
        case kHost2Pubkey:
            Log("<- key exchange acknowledged; -> host finished");
            SendFinish(lastSent_ == kHostSecret ? kHostFinish : kHost2Finish);
            return;
        case kHostFinish:
        case kHost2Finish:
            Log("<- host finished acknowledged; -> client finished request");
            Request(lastSent_ == kHostFinish ? kClientFinish : kClient2Finish, kClientFinishLen);
            return;
        default: {
            char b[64];
            snprintf(b, sizeof b, "acknowledgement after command 0x%02X", lastSent_);
            Fail(b);
        }
        }
    }

    // gip_auth_handle_pkt_certificate (v1): find the RSA key in the
    // certificate. As xone notes, Microsoft's certificates break RFC 5280,
    // so this looks for the key's DER header rather than parsing X.509.
    void OnCertificate(const uint8_t* d, uint32_t len) {
        static const uint8_t kSeq[] = {0x30, 0x82, 0x01, 0x0a};
        if (len > kCertificateMaxLen) {
            Fail("certificate too long");
            return;
        }
        for (uint32_t i = 0; i + sizeof kSeq <= len; ++i) {
            if (memcmp(d + i, kSeq, sizeof kSeq)) continue;
            if (i + kPubkeyLen > len) break;
            char b[96];
            snprintf(b, sizeof b, "<- certificate (%u bytes), RSA key at offset %u", len, i);
            Log(b);
            Key key;
            std::string why;
            if (!ImportRsaPublicKey(d + i, kPubkeyLen, &key, &why)) {
                Fail(why);
                return;
            }
            uint8_t pms[kSecretLen], encrypted[kEncryptedPmsLen];
            if (!Random(pms, sizeof pms) || !EncryptRsa(key, pms, sizeof pms, encrypted, sizeof encrypted)) {
                Fail("RSA encryption failed");
                return;
            }
            uint8_t seed[kRandomLen * 2];
            memcpy(seed, randomHost_, kRandomLen);
            memcpy(seed + kRandomLen, randomClient_, kRandomLen);
            if (!Prf(kLabelMaster, pms, sizeof pms, seed, sizeof seed, master_, sizeof master_)) {
                Fail("PRF failed");
                return;
            }
            SecureZeroMemory(pms, sizeof pms);
            Log("-> host secret (RSA-encrypted premaster secret)");
            SendPacket(kHostSecret, encrypted, sizeof encrypted);
            return;
        }
        Fail("no RSA key in the certificate");
    }

    // gip_auth2_handle_pkt_pubkey + gip_auth2_exchange_ecdh
    void OnPubkey(const uint8_t* d, uint32_t len) {
        if (len < kClient2PubkeyLen) {
            Fail("public key too short");
            return;
        }
        uint8_t ours[kPubkey2Len], secret[32];
        std::string why;
        if (!ComputeEcdh(d, ours, secret, &why)) {
            Fail(why);
            return;
        }
        uint8_t seed[kRandomLen * 2];
        memcpy(seed, randomHost_, kRandomLen);
        memcpy(seed + kRandomLen, randomClient_, kRandomLen);
        if (!Prf(kLabelMaster, secret, sizeof secret, seed, sizeof seed, master_, sizeof master_)) {
            Fail("PRF failed");
            return;
        }
        SecureZeroMemory(secret, sizeof secret);
        Log("<- controller's ECDH key; -> our ECDH key");
        SendPacket(kHost2Pubkey, ours, sizeof ours);
    }

    // gip_auth_send_pkt_finish
    void SendFinish(uint8_t cmd) {
        uint8_t transcript[kTranscriptLen], finished[kTranscriptLen];
        if (!Transcript(transcript) ||
            !Prf(kLabelHostFinished, master_, sizeof master_, transcript, sizeof transcript, finished, sizeof finished)) {
            Fail("computing host finished failed");
            return;
        }
        SendPacket(cmd, finished, sizeof finished);
    }

    // gip_auth_handle_pkt_finish + gip_auth_complete_handshake
    void OnClientFinish(const uint8_t* d, uint32_t len) {
        if (len < kClientFinishLen) {
            Fail("client finished too short");
            return;
        }
        uint8_t transcript[kTranscriptLen], expected[kTranscriptLen];
        if (!Transcript(transcript) || !Prf(kLabelDeviceFinished, master_, sizeof master_, transcript,
                                            sizeof transcript, expected, sizeof expected)) {
            Fail("computing client finished failed");
            return;
        }
        if (memcmp(d, expected, sizeof expected)) {
            Fail("the controller's finished message does not match: the transcripts differ");
            return;
        }
        Log("<- client finished: transcripts match");
        uint8_t seed[kRandomLen * 2];
        memcpy(seed, randomHost_, kRandomLen);
        memcpy(seed + kRandomLen, randomClient_, kRandomLen);
        if (!Prf(kLabelSessionKey, master_, sizeof master_, seed, sizeof seed, sessionKey_, sizeof sessionKey_)) {
            Fail("deriving the session key failed");
            return;
        }
        const std::vector<uint8_t> complete = {kCtxControl, kCtrlComplete};
        if (!send_(complete, false)) {
            Fail("sending complete failed");
            return;
        }
        Log("-> complete");
        state_ = State::kDone;
    }

    bool Fail(const std::string& why) {
        if (state_ == State::kRunning) {
            error_ = why;
            state_ = State::kFailed;
            Log("FAILED: " + why);
        }
        return false;
    }

    void Log(const std::string& s) {
        if (log_) log_(s);
    }

    SendFn send_;
    LogFn log_;
    State state_ = State::kRunning;
    std::string error_, microsoftName_;
    int version_ = 1;
    uint8_t lastSent_ = 0;
    BCRYPT_HASH_HANDLE transcript_ = nullptr;
    uint8_t randomHost_[kRandomLen] = {}, randomClient_[kRandomLen] = {};
    uint8_t master_[kSecretLen] = {};
    uint8_t sessionKey_[kSessionKeyLen] = {};
};

// ---------------------------------------------------------------------------
// Self-test (gipdongle authtest): the crypto pieces, without a controller.
// ---------------------------------------------------------------------------

inline bool SelfTest() {
    bool all = true;
    auto check = [&all](const char* what, bool ok) {
        printf("  %-58s %s\n", what, ok ? "ok" : "FAILED");
        all = all && ok;
    };
    check("CNG providers (SHA-256, HMAC, RSA, ECDH P-256)", Cng().ok());
    if (!Cng().ok()) return false;

    // PRF: print a fixed case so it can be compared with an independent implementation.
    const uint8_t secret[16] = {0x9b, 0xbe, 0x43, 0x6b, 0xa9, 0x40, 0xf0, 0x17,
                                0xb1, 0x76, 0x52, 0x84, 0x9a, 0x71, 0xdb, 0x35};
    const uint8_t seed[16] = {0xa0, 0xba, 0x9f, 0x93, 0x6c, 0xda, 0x31, 0x18,
                              0x27, 0xa6, 0xf7, 0x96, 0xff, 0xd5, 0x19, 0x8c};
    uint8_t out[100];
    bool prf = Prf("test label", secret, sizeof secret, seed, sizeof seed, out, sizeof out);
    check("PRF runs", prf);
    printf("    PRF(\"test label\") first 32 bytes: ");
    for (int i = 0; i < 32; ++i) printf("%02x", out[i]);
    printf("\n    PRF last 4 bytes: %02x%02x%02x%02x\n", out[96], out[97], out[98], out[99]);

    // RSA: a fresh key, written as the DER the certificate carries, found and
    // imported the way OnCertificate does, then decrypted with the private key.
    Key priv;
    bool rsa = Ok(BCryptGenerateKeyPair(Cng().rsa.get(), &priv.h, 2048, 0)) && Ok(BCryptFinalizeKeyPair(priv.h, 0));
    std::vector<uint8_t> blob(2048);
    ULONG got = 0;
    rsa = rsa && Ok(BCryptExportKey(priv.h, nullptr, BCRYPT_RSAPUBLIC_BLOB, blob.data(), ULONG(blob.size()), &got, 0));
    std::vector<uint8_t> cert = {0xde, 0xad, 0xbe, 0xef};  // junk before the key, as in a certificate
    if (rsa) {
        auto* h = reinterpret_cast<BCRYPT_RSAKEY_BLOB*>(blob.data());
        const uint8_t* e = blob.data() + sizeof *h;
        const uint8_t* m = e + h->cbPublicExp;
        rsa = h->cbModulus == 256 && h->cbPublicExp == 3 && (m[0] & 0x80);
        if (rsa) {
            const uint8_t head[] = {0x30, 0x82, 0x01, 0x0a, 0x02, 0x82, 0x01, 0x01, 0x00};
            cert.insert(cert.end(), head, head + sizeof head);
            cert.insert(cert.end(), m, m + 256);
            cert.push_back(0x02);
            cert.push_back(0x03);
            cert.insert(cert.end(), e, e + 3);
            cert.resize(cert.size() + 20, 0x11);  // junk after
        }
    }
    Key pub;
    std::string why;
    rsa = rsa && cert.size() == 4 + kPubkeyLen + 20 && ImportRsaPublicKey(cert.data() + 4, kPubkeyLen, &pub, &why);
    uint8_t pms[kSecretLen], enc[kEncryptedPmsLen], dec[kEncryptedPmsLen];
    ULONG decLen = 0;
    rsa = rsa && Random(pms, sizeof pms) && EncryptRsa(pub, pms, sizeof pms, enc, sizeof enc) &&
          Ok(BCryptDecrypt(priv.h, enc, sizeof enc, nullptr, nullptr, 0, dec, sizeof dec, &decLen, BCRYPT_PAD_PKCS1)) &&
          decLen == sizeof pms && !memcmp(dec, pms, sizeof pms);
    check("RSA: DER key import, PKCS#1 encrypt, decrypt round trip", rsa);

    // ECDH: two parties agree, and the raw secret's byte order is right
    // (SHA-256 of the reversed raw secret equals CNG's own hash KDF).
    Key a;
    bool ec = Ok(BCryptGenerateKeyPair(Cng().ecdh.get(), &a.h, 256, 0)) && Ok(BCryptFinalizeKeyPair(a.h, 0));
    uint8_t aBlob[sizeof(BCRYPT_ECCKEY_BLOB) + kPubkey2Len];
    ec = ec && Ok(BCryptExportKey(a.h, nullptr, BCRYPT_ECCPUBLIC_BLOB, aBlob, sizeof aBlob, &got, 0));
    uint8_t bPub[kPubkey2Len], hashB[32];
    ec = ec && ComputeEcdh(aBlob + sizeof(BCRYPT_ECCKEY_BLOB), bPub, hashB, &why);  // B's side
    Key bImported;
    uint8_t bBlob[sizeof(BCRYPT_ECCKEY_BLOB) + kPubkey2Len];
    auto* bh = reinterpret_cast<BCRYPT_ECCKEY_BLOB*>(bBlob);
    bh->dwMagic = BCRYPT_ECDH_PUBLIC_P256_MAGIC;
    bh->cbKey = 32;
    memcpy(bBlob + sizeof *bh, bPub, kPubkey2Len);
    ec = ec && Ok(BCryptImportKeyPair(Cng().ecdh.get(), nullptr, BCRYPT_ECCPUBLIC_BLOB, &bImported.h, bBlob,
                                      sizeof bBlob, 0));
    BCRYPT_SECRET_HANDLE s = nullptr;
    uint8_t hashA[32] = {};
    if (ec && Ok(BCryptSecretAgreement(a.h, bImported.h, &s, 0))) {
        BCryptBuffer param = {ULONG((wcslen(BCRYPT_SHA256_ALGORITHM) + 1) * sizeof(wchar_t)), KDF_HASH_ALGORITHM,
                              const_cast<wchar_t*>(BCRYPT_SHA256_ALGORITHM)};
        BCryptBufferDesc params = {BCRYPTBUFFER_VERSION, 1, &param};
        ec = Ok(BCryptDeriveKey(s, BCRYPT_KDF_HASH, &params, hashA, sizeof hashA, &got, 0)) && got == 32;
        BCryptDestroySecret(s);
    } else {
        ec = false;
    }
    check("ECDH P-256: both sides agree, secret byte order", ec && !memcmp(hashA, hashB, 32));

    // Against values from an independent implementation (Python's hashlib and uuid).
    uint8_t sample[512] = {};
    for (int i = 0; i < 256; ++i) sample[i] = uint8_t(i);
    check("Microsoft's name for a controller, v2 (256 bytes count)",
          MicrosoftName(sample, sizeof sample, 2) == "{3e374ddf-b1c6-a9ac-a311-cf9110697d7e}");
    check("Microsoft's name for a controller, v1 (all bytes count)",
          MicrosoftName(sample, sizeof sample, 1) == "{f9946ee4-dc21-a1c2-cabe-bdfeea9f6c44}");
    return all;
}

}  // namespace gipauth
