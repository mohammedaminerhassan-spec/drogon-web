#pragma once

#include <drogon/JsonValue.h>
#include <drogon/exports.h>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace drogon
{
namespace security
{

struct WebAuthnRpConfig
{
    std::string rpId;
    std::string rpName;
    std::vector<std::string> origins;
    int64_t timeoutMs{60000};
};

struct WebAuthnUser
{
    std::string idBytes;
    std::string name;
    std::string displayName;
};

struct WebAuthnRegistrationOptionsParams
{
    WebAuthnRpConfig rp;
    WebAuthnUser user;
    std::vector<std::string> excludeCredentialIdsB64Url;
    std::string challengeBytes;
    std::string attestationPreference{"none"};
    std::string userVerification{"preferred"};
    bool requireResidentKey{false};
};
DROGON_EXPORT std::optional<JsonValue> buildRegistrationOptions(
    const WebAuthnRegistrationOptionsParams &params) noexcept;
struct CosePublicKey
{
    int64_t kty{0};
    int64_t algorithm{0};
    int64_t curve{0};
    std::string x;
    std::string y;
    std::string n;
    std::string e;
    bool empty() const noexcept
    {
        return x.empty() && y.empty() && n.empty() && e.empty();
    }
};
DROGON_EXPORT std::optional<CosePublicKey>
    parseCosePublicKey(std::string_view cborBytes) noexcept;

struct WebAuthnX5cContext
{
    std::string authData;
    std::string clientDataHash;
    int64_t alg{0};
    std::string signature;
    std::vector<std::string> certificateChainDer;
    CosePublicKey credentialPublicKey;
};
// The callback receives the signed attestation data and the x5c
// certificate chain. Validating that chain to a trusted attestation
// root is the responsibility of the callback. When x5c data is
// present and no callback is configured, registration fails closed.
using WebAuthnX5cVerifier =
    std::function<bool(const WebAuthnX5cContext &)>;

struct WebAuthnRegistrationVerification
{
    std::string rpId;
    std::vector<std::string> expectedOrigins;
    std::string expectedChallengeBytes;
    std::string clientDataJson;
    std::string attestationObjectCbor;
    bool requireUserVerification{false};
    std::vector<std::string> allowedAttestationFormats{"none", "packed"};
    WebAuthnX5cVerifier x5cVerifier;
};

struct WebAuthnRegistrationResult
{
    bool ok{false};
    std::string error;
    std::string credentialId;
    std::string credentialIdB64Url;
    CosePublicKey publicKey;
    uint32_t signCount{0};
    bool userPresent{false};
    bool userVerified{false};
    bool backupEligible{false};
    bool backedUp{false};
    std::string aaguidHex;
    std::string attestationFormat;
    bool selfAttestationVerified{false};
    bool attestationVerifiedViaCallback{false};
    explicit operator bool() const noexcept
    {
        return ok;
    }
};
DROGON_EXPORT WebAuthnRegistrationResult verifyRegistrationAttestation(
    const WebAuthnRegistrationVerification &params) noexcept;

struct WebAuthnAssertionVerification
{
    std::string rpId;
    std::vector<std::string> expectedOrigins;
    std::string expectedChallengeBytes;
    std::string clientDataJson;
    std::string authenticatorData;
    std::string signature;
    CosePublicKey publicKey;
    uint32_t storedSignCount{0};
    bool requireUserVerification{false};
};

struct WebAuthnAssertionResult
{
    bool ok{false};
    std::string error;
    uint32_t signCount{0};
    bool userPresent{false};
    bool userVerified{false};
    bool backupEligible{false};
    bool backedUp{false};
    explicit operator bool() const noexcept
    {
        return ok;
    }
};
DROGON_EXPORT WebAuthnAssertionResult verifyWebAuthnAssertion(
    const WebAuthnAssertionVerification &params) noexcept;
class WebAuthnCredentialStore
{
  public:
    virtual ~WebAuthnCredentialStore() = default;
    virtual std::optional<CosePublicKey> findPublicKey(
        std::string_view credentialIdBytes) const = 0;
    virtual uint32_t storedSignCount(
        std::string_view credentialIdBytes) const = 0;
    virtual bool updateSignCount(std::string_view credentialIdBytes,
                                 uint32_t signCount) = 0;
    // Compare-and-swap the stored sign count: succeeds only when the
    // currently stored count still equals expectedSignCount, in which
    // case it is replaced with nextSignCount. The default
    // implementation is a non-atomic read-modify-write fallback for
    // custom stores (storedSignCount + updateSignCount); it is NOT
    // race-free under concurrent assertions for the same credential.
    // Stores backed by a database or shared map should override this
    // with a single atomic operation (one lock hold, or one
    // conditional UPDATE ... WHERE sign_count = expected).
    virtual bool casSignCount(std::string_view credentialIdBytes,
                              uint32_t expectedSignCount,
                              uint32_t nextSignCount)
    {
        if (storedSignCount(credentialIdBytes) != expectedSignCount)
            return false;
        return updateSignCount(credentialIdBytes, nextSignCount);
    }
};

class DROGON_EXPORT InMemoryWebAuthnCredentialStore
    : public WebAuthnCredentialStore
{
  public:
    void put(std::string credentialIdBytes,
             CosePublicKey publicKey,
             uint32_t signCount = 0);
    std::optional<CosePublicKey> findPublicKey(
        std::string_view credentialIdBytes) const override;
    uint32_t storedSignCount(
        std::string_view credentialIdBytes) const override;
    bool updateSignCount(std::string_view credentialIdBytes,
                         uint32_t signCount) override;
    bool casSignCount(std::string_view credentialIdBytes,
                      uint32_t expectedSignCount,
                      uint32_t nextSignCount) override;

  private:
    struct Entry
    {
        CosePublicKey publicKey;
        uint32_t signCount{0};
    };
    mutable std::mutex mutex_;
    std::unordered_map<std::string, Entry> entries_;
};

struct WebAuthnAssertionRequest
{
    std::string rpId;
    std::vector<std::string> expectedOrigins;
    std::string expectedChallengeBytes;
    std::string clientDataJson;
    std::string authenticatorData;
    std::string signature;
    bool requireUserVerification{false};
};
DROGON_EXPORT WebAuthnAssertionResult verifyAssertionWithStore(
    const WebAuthnAssertionRequest &request,
    std::string_view credentialIdBytes,
    WebAuthnCredentialStore &store) noexcept;

}
}
