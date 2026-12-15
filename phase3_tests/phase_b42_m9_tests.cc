#include <drogon/HttpRequest.h>
#include <drogon/JsonValue.h>
#include <drogon/plugins/JwtAuth.h>
#include <drogon/plugins/RbacFilter.h>
#include <drogon/security/Abac.h>
#include <drogon/security/ApiKey.h>
#include <drogon/security/Crypto.h>
#include <drogon/security/Jwt.h>
#include <drogon/security/MultiTenancy.h>
#include <drogon/security/Oidc.h>
#include <drogon/security/Saml.h>
#include <drogon/security/SecureString.h>
#include <drogon/security/TenantFilter.h>
#include <drogon/security/WebAuthn.h>
#include <drogon/utils/Utilities.h>

#include <atomic>
#include <chrono>
#include <ctime>
#include <iostream>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

static int g_m9Checks = 0;
static int g_m9Failures = 0;

#define CHECK(cond)                                                 \
    do                                                              \
    {                                                               \
        ++g_m9Checks;                                               \
        if (!(cond))                                                \
        {                                                           \
            ++g_m9Failures;                                         \
            std::cerr << "FAIL m9b42 " << __FILE__ << ":"           \
                      << __LINE__ << "  " << #cond << "\n";         \
        }                                                           \
    } while (0)

using drogon::JsonValue;

namespace
{

template <typename Fn>
void runSection(const char *name, Fn &&fn)
{
    try
    {
        fn();
    }
    catch (const std::exception &e)
    {
        ++g_m9Checks;
        ++g_m9Failures;
        std::cerr << "FAIL m9b42 section " << name
                  << " threw: " << e.what() << "\n";
    }
    catch (...)
    {
        ++g_m9Checks;
        ++g_m9Failures;
        std::cerr << "FAIL m9b42 section " << name
                  << " threw unknown exception\n";
    }
}

// Throwaway RSA test fixtures generated for these tests only. They
// protect nothing and must never be used outside tests.
const char kRsa1PrivatePem[] = R"PEM(-----BEGIN PRIVATE KEY-----
MIIEvgIBADANBgkqhkiG9w0BAQEFAASCBKgwggSkAgEAAoIBAQDbT8NUWZlY6xmw
J8jV1qwCxQWr6Gv4XliAsyswzyTrnNJr70dL1QygVmXFzQWa4Nz5iBV3SehodXQv
rcbTJMfkx+0BT5XHJbG/ktmtWgN46ihLX4Txsaww0p6uSVwgvwIXNUTo5Np5LQ02
WzDcGZgGlZPrwqlGGNOGQbf4KQhVH9bAzJS1fkditNXTjtL66hDyacyl6VYSugzw
ORGTHMMJdntGtHnGr6TsK/6q9Fwv46PFkoXIY45lfP6iT6uSmbUK4agoST3ghQIH
k3fSWOujNtHZIwZcR4QgL0QVJDLIfPpk4h6PnGwtA05ZizfJxLGQJcOTIuf8+Wsm
Flq5cjGtAgMBAAECggEAMbmDyO34wCmr/R4EIgHmpckcqFXOFzXy/JlDD3HEBfzc
U9cgk+/GCVuVfzPlU7CswZIKhe22uWp6Ea5lwG1cOkHfOZcdF1ZzVwOZgb3BQErd
IHvTlYZKi5ZRnqQo9I7CT1dHXMO4ylU94+dorFrMNp/29jNAdJF/8jaX2vcYuc3O
6oQkyQYOFELqnfEXP6Dj56MCOftY9J3zqV6OwlWt2lN2n4E89X9nei+8NY/4HCnR
RfICbVhgNQ4I0ZkGmmwoUShHnEYQZdn8Cd280pUtxuzi9nyaIvDvrTNHFSK9NU93
9uxbSTlhBkxiGEVzWNqqgLlRsD+jtUeEmTR0ZcBCOQKBgQD5L7YjMXqWtAnE4gJQ
dbWkb9yxVA0dc1aGFcN4Gs4hngD9WiP0xq8EfVOovz8+DQX8fvkhBL+SLiQQS86F
uHzVbxccHwdsd06vMpsl2SlRi0L2B1nFxx/JsNTI1ZZh/XeAXNKBqfh7Cd64E7Nk
V6mJLcu1sTmdtTs7dXeJJpe4FQKBgQDhTu4L4gYF2FbdZhqAnxaD0cXYpFo9JUn2
uE8eKPngesqAax4aP847+RpfpBhKI61Dszx0Cz/LATLrPApHDmIixaZqI3VYUIWQ
FeLJLeRE6R5tb3ruIItEZr+przSIUSL1TmuVKzJpXuak90bdYrHzfaYY5hivn3qD
+cVcZ5GhOQKBgAzjuOotHwg4m+DBSBldXV36I1JQ5LTHSIx7B7dou4zlnWt9hCqf
NGJpETDDY8QT7GFZOA3LLxWiqV7mbPJhzqNDsdBUko+7xCgv1/KnPwnmyDntu2kN
mclXCkqxMawz7kCHjKQEZMQIiKrA6iCgoDZmVgk5957+xueWde50PpjZAoGBANEG
yiAqHE5V7BjQ/itv7JJ1Dmkz6SgrLRiA253uhAw3vyEuv6m4olvPeiFa+tHlkXxq
j95VBWUQAq5scFiFxpPd7MsxhE9fvNn1BAaC1fD8macLsu+zL6FQ9eW1zzXcmGMe
0v58KfPKAI7xfkQrqU5ttqgI6MQeX6qLEgftahU5AoGBAJopQdIhbCULR5vDhqEm
bBR7/vAGdn1JwsvwTMYlpa3NRl5tW34cc514UMP4Rw6n5vweUOZxx/pgEXPYpOw+
DwHlTofbnGqcxvTI3wvH8CAjBiypXXNTclynfqtyYpbIjPO/ewsNDyz/je7s97CR
c5b2kaMDlylNYXw1lsaHi72B
-----END PRIVATE KEY-----
)PEM";

} // namespace

std::pair<int, int> runPhaseB42M9Tests();

namespace
{

void secureStringTests()
{
    using namespace drogon::security;
    static_assert(
        !std::is_copy_constructible<SecureString>::value,
        "SecureString must not be copy constructible");
    static_assert(
        !std::is_copy_assignable<SecureString>::value,
        "SecureString must not be copy assignable");
    static_assert(
        std::is_move_constructible<SecureString>::value,
        "SecureString must be movable");

    SecureString empty;
    CHECK(empty.empty());
    CHECK(empty.size() == 0);
    CHECK(!empty);

    SecureString secret(std::string_view("secret-material-value"));
    CHECK(secret.size() == 21);
    CHECK(secret.view() == "secret-material-value");
    CHECK(secret.equals("secret-material-value"));
    CHECK(!secret.equals("secret-material-valu"));
    CHECK(!secret.equals("secret-material-value!"));
    CHECK(!secret.equals("Secret-material-value"));
    CHECK(secret.toStdString() == "secret-material-value");

    SecureString moved(std::move(secret));
    CHECK(secret.empty());
    CHECK(moved.view() == "secret-material-value");

    SecureString assigned;
    assigned = std::string_view("shorter");
    CHECK(assigned.view() == "shorter");
    assigned = assigned.view();
    CHECK(assigned.view() == "shorter");
    assigned.clear();
    CHECK(assigned.empty());
    CHECK(assigned.view().empty());

    const std::string withNul("a\0b", 3);
    SecureString binary(withNul);
    CHECK(binary.size() == 3);
    CHECK(binary.view()[1] == '\0');

    const SecureString rand1 = SecureString::randomBytes(32);
    const SecureString rand2 = SecureString::randomBytes(32);
    CHECK(rand1.size() == 32);
    CHECK(rand2.size() == 32);
    CHECK(!rand1.equals(rand2.view()));
    CHECK(SecureString::randomBytes(0).empty());

    std::string plain = "wipe-me-please-now";
    wipeStdString(plain);
    CHECK(plain.empty());
}

void apiKeyAdoptionTests()
{
    using namespace drogon::security;
    auto store = std::make_shared<InMemoryApiKeyStore>();
    ApiKeyManager manager(store);
    ApiKeyCreateParams params;
    params.ownerId = "owner1";
    params.tenantId = "tenant1";
    params.scopes.insert("read");
    const auto presented = manager.create(params);
    CHECK(presented.has_value());
    if (!presented)
        return;
    CHECK(manager.authenticate(*presented, "read").ok);
    CHECK(!manager.authenticate(*presented, "write").ok);
    CHECK(!manager.authenticate("ak_0000000000000000.invalid").ok);
    CHECK(!manager.authenticate("").ok);
    CHECK(!manager.authenticate(*presented + "x").ok);

    const auto split = splitApiKeyPresented(*presented);
    CHECK(split.has_value());
    if (!split)
        return;
    const auto rotated = manager.rotate(split->first, 3600);
    CHECK(rotated.has_value());
    if (rotated)
    {
        CHECK(manager.authenticate(*rotated, "read").ok);
        CHECK(manager.authenticate(*presented, "read").ok);
    }
    CHECK(manager.revoke(split->first));
    CHECK(!manager.authenticate(*presented, "read").ok);
    CHECK(!manager.authenticate(*rotated, "read").ok);
    CHECK(!manager.rotate(split->first, 60).has_value());
}

void evpKeyCacheTests()
{
    using namespace drogon::security;
    const auto now = static_cast<int64_t>(std::time(nullptr));
    JsonValue claims(JsonValue::Type::Object);
    claims["sub"] = JsonValue("user1");
    claims["exp"] = JsonValue(now + 3600);
    JwtExpected expected;
    expected.nowUnixSeconds = now;

    const JwtKey priv =
        JwtKey::fromPemPrivate(JwtAlgorithm::RS256, kRsa1PrivatePem);
    const auto enc = encode(claims, priv);
    CHECK(enc.ok);
    if (!enc.ok)
        std::cerr << "m9b42 rsa encode error: " << enc.error << "\n";

    const char *kPub1 = R"PEM(-----BEGIN PUBLIC KEY-----
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA20/DVFmZWOsZsCfI1das
AsUFq+hr+F5YgLMrMM8k65zSa+9HS9UMoFZlxc0FmuDc+YgVd0noaHV0L63G0yTH
5MftAU+VxyWxv5LZrVoDeOooS1+E8bGsMNKerklcIL8CFzVE6OTaeS0NNlsw3BmY
BpWT68KpRhjThkG3+CkIVR/WwMyUtX5HYrTV047S+uoQ8mnMpelWEroM8DkRkxzD
CXZ7RrR5xq+k7Cv+qvRcL+OjxZKFyGOOZXz+ok+rkpm1CuGoKEk94IUCB5N30ljr
ozbR2SMGXEeEIC9EFSQyyHz6ZOIej5xsLQNOWYs3ycSxkCXDkyLn/PlrJhZauXIx
rQIDAQAB
-----END PUBLIC KEY-----
)PEM";

    const JwtKey pub = JwtKey::fromPemPublic(JwtAlgorithm::RS256, kPub1);
    CHECK(decodeAndVerify(enc.token, pub, expected).ok);
    // Second verification exercises the cached parse.
    CHECK(decodeAndVerify(enc.token, pub, expected).ok);

    const char *kPub2 = R"PEM(-----BEGIN PUBLIC KEY-----
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAsgkiHtwYLSbGx/FDte9V
wVXBkiu9pF9qRf70mfZRVjaklxDBM6CqaYlAYLONrxFhwtgyltNCdQVbr+8y7tQo
ruZ8HoH/mEj9EnY98yOqDw5KwK36Pxs9/XoYekwjSNyInKxQvST/gp6+/YqiNtOY
iXDQhVzvjfkVAd0Co63UOGyw5SOdRo5O18gSkNlW4l5DqdEVnWDWH0cns5x2IAXo
7vPhJTjNKsHkaFACcLGMW0Fgfk50Nx4Jt6AD866kek2KrLFV6CPquuxU1nk6SBNr
4stavnziEW7mtEFTz0prnXWRixrgMmiq77Tru6Cl2+TEvx6Ep77MNGRXzg9+HqVk
XwIDAQAB
-----END PUBLIC KEY-----
)PEM";

    const JwtKey pub2 = JwtKey::fromPemPublic(JwtAlgorithm::RS256, kPub2);
    CHECK(!decodeAndVerify(enc.token, pub2, expected).ok);

    JwtKey mutablePub = pub;
    CHECK(decodeAndVerify(enc.token, mutablePub, expected).ok);
    // Rotating the material of the same JwtKey value must not hit a
    // stale cached parse of the previous public key.
    mutablePub.pem = kPub2;
    CHECK(!decodeAndVerify(enc.token, mutablePub, expected).ok);

    invalidateJwtKeyEvpCache(mutablePub);
    clearJwtEvpKeyCache();
    CHECK(decodeAndVerify(enc.token, pub, expected).ok);

    const JwtKey wrongAlg =
        JwtKey::fromPemPublic(JwtAlgorithm::EdDSA, kPub1);
    CHECK(!decodeAndVerify(enc.token, wrongAlg, expected).ok);

    const char *kPriv1024 = R"PEM(-----BEGIN PRIVATE KEY-----
MIICdwIBADANBgkqhkiG9w0BAQEFAASCAmEwggJdAgEAAoGBAMe/PXBWuyQIpxU5
SaURep2WF+N/JlhOD3RdzeW2VEyX5o7SpQQMxTSOqeVNzV5PwJNUAT2GAN+DAQAR
vGQACvmXbfaKXUOlJB6CA++ZI54BbqxeDJ8z+NOrMHPjee8RUcp6i2GIJBkkgJ2w
wX/Ay/useZfg/+miAKxl3mElQ3pvAgMBAAECgYBie2+XS6vJAFsgo7YjpJKHz9DH
YZFOSG5mOTmi4Fp/yQTrtf+WF5XDa/NoEwwGS9vux6Q06TTU/oontpbj1wGRXcrd
+y13LJ0w/GOIkd2NG+TLfZObkIM/HlQT2ODNIz/XpH1QsGK2WuTQm3oVOqRX4BSR
6iFmg5V6l7UE3eOzQQJBAPXseblXm2awMDQjQ3Inuf8DiZhaAb9DilISLgOxJ9iY
ouXW2Xw5+mW5T3ADEb6d8Pb6zmlgGpVn+v6+p926R3sCQQDP7mlPcSJtkxIKBebd
WVLqopmYQovuB+BPxpkuqHgWtgamutQfiTgNujijJ6Nm8d9SE7gMKltWZ6ZVUQ/m
TaydAkB+S8DDn6tOVGOdExMbOC28OpvaYzcMe+o4dd+tw7hb8x+NfAZbVwcyYLXc
J6dgRoquvGVvFozwd+MeGtno9DarAkEAlJuJSozKFVQyZVV4faSUfTt+2PJevd2F
NJ705gLj6R9pO4p1hqB0nmMEjZ8Lysx9VlTfilpPcz6bA4ju+yNyhQJBANwnRLXC
opLESuhPpupoPfNas1+XZ0Q8avWByRC5A3m9tBUti9IQiGBRhYpdrmkeleNnwkOs
+neoX7fVPuspab4=
-----END PRIVATE KEY-----
)PEM";
    const JwtKey weakPriv =
        JwtKey::fromPemPrivate(JwtAlgorithm::RS256, kPriv1024);
    CHECK(!encode(claims, weakPriv).ok);

    const JwtKey hs =
        JwtKey::symmetricSecret("0123456789abcdefghijklmnopqrstuv");
    const auto hsEnc = encode(claims, hs);
    CHECK(hsEnc.ok);
    CHECK(decodeAndVerify(hsEnc.token, hs, expected).ok);
}

drogon::security::AbacPolicy makePermitAdminPolicy()
{
    using namespace drogon::security;
    AbacPolicy policy;
    AbacRule rule;
    rule.id = "admins";
    rule.effect = AbacEffect::Permit;
    rule.conditions.push_back(
        {"subject.role", AbacConditionOp::Equal, JsonValue("admin")});
    policy.rules = {rule};
    return policy;
}

void atomicSnapshotTests()
{
    using namespace drogon::security;
    AbacPolicyStore store(makePermitAdminPolicy());
    const auto before = store.snapshot();
    CHECK(before != nullptr);
    if (!before)
        return;

    AbacRequest adminReq;
    adminReq.subject = JsonValue(JsonValue::Type::Object);
    adminReq.subject["role"] = JsonValue("admin");
    AbacRequest userReq;
    userReq.subject = JsonValue(JsonValue::Type::Object);
    userReq.subject["role"] = JsonValue("user");
    CHECK(store.evaluate(adminReq).permitted());
    CHECK(!store.evaluate(userReq).permitted());

    // An invalid reload (empty-condition Permit) must be rejected
    // and must leave the live snapshot untouched.
    std::string error;
    AbacPolicy bad;
    AbacRule permitAll;
    permitAll.id = "permit-all";
    permitAll.effect = AbacEffect::Permit;
    bad.rules = {permitAll};
    CHECK(!store.reload(bad, error));
    CHECK(store.snapshot() == before);
    CHECK(store.evaluate(adminReq).permitted());

    AbacPolicy denyAll;
    AbacRule denyRule;
    denyRule.id = "deny-all";
    denyRule.effect = AbacEffect::Deny;
    denyAll.rules = {denyRule};
    CHECK(store.reload(denyAll, error));
    CHECK(!store.evaluate(adminReq).permitted());

    // Concurrent evaluate during reload flips: a permit decision is
    // only ever legitimate for the admin request, and evaluation
    // must never crash or tear.
    CHECK(store.reload(makePermitAdminPolicy(), error));
    std::atomic<bool> stop{false};
    std::atomic<bool> sawBadPermit{false};
    std::vector<std::thread> readers;
    for (int i = 0; i < 4; ++i)
    {
        readers.emplace_back([&]() {
            while (!stop.load())
            {
                if (store.evaluate(userReq).permitted())
                    sawBadPermit.store(true);
                (void)store.evaluate(adminReq).permitted();
            }
        });
    }
    for (int i = 0; i < 100; ++i)
    {
        (void)store.reload(makePermitAdminPolicy(), error);
        (void)store.reload(denyAll, error);
    }
    stop.store(true);
    for (auto &thread : readers)
        thread.join();
    CHECK(!sawBadPermit.load());

    // Filter config snapshots round-trip through the public API and
    // are restored afterwards so global state is left as found.
    const auto savedTenant = drogon::TenantFilter::config();
    drogon::TenantFilter::Config tenantCfg;
    tenantCfg.allowHeader = false;
    drogon::TenantFilter::setConfig(tenantCfg);
    CHECK(!drogon::TenantFilter::config().allowHeader);
    drogon::TenantFilter::setConfig(savedTenant);

    const auto savedRbac = drogon::RbacFilter::config();
    drogon::RbacFilter::Config rbacCfg;
    rbacCfg.requiredRoles = {"admin"};
    drogon::RbacFilter::setConfig(rbacCfg);
    CHECK(drogon::RbacFilter::config().requiredRoles.count("admin") == 1);
    drogon::RbacFilter::setConfig(savedRbac);
}

std::string samlDocument(const std::string &signatureXml)
{
    std::string xml =
        "<Assertion xmlns=\"urn:oasis:names:tc:SAML:2.0:assertion\" "
        "ID=\"_abc\" Version=\"2.0\">"
        "<Issuer>https://idp.example</Issuer>"
        "<Subject><NameID>user1</NameID>"
        "<SubjectConfirmation "
        "Method=\"urn:oasis:names:tc:SAML:2.0:cm:bearer\">"
        "<SubjectConfirmationData "
        "NotOnOrAfter=\"2024-01-01T00:00:00Z\" "
        "Recipient=\"https://sp.example/acs\"/>"
        "</SubjectConfirmation></Subject>"
        "<Conditions NotBefore=\"2023-01-01T00:00:00Z\" "
        "NotOnOrAfter=\"2024-01-01T00:00:00Z\">"
        "<AudienceRestriction>"
        "<Audience>https://sp.example</Audience>"
        "</AudienceRestriction></Conditions>";
    xml += signatureXml;
    xml += "</Assertion>";
    return xml;
}

std::string samlSignatureXml()
{
    return "<Signature><SignedInfo>"
           "<SignatureMethod Algorithm=\"http://www.w3.org/2001/04/"
           "xmldsig-more#rsa-sha256\"/>"
           "<Reference URI=\"#_abc\">"
           "<DigestMethod Algorithm=\"http://www.w3.org/2001/04/"
           "xmlenc#sha256\"/>"
           "</Reference></SignedInfo>"
           "<SignatureValue>QUJD</SignatureValue></Signature>";
}

void samlFailureTests()
{
    using namespace drogon::security;
    SamlExpected expected;
    expected.audience = "https://sp.example";
    expected.issuer = "https://idp.example";
    expected.recipient = "https://sp.example/acs";
    expected.nowUnixSeconds = 1700000000;

    SamlExpected unsignedExpected = expected;
    unsignedExpected.requireSignature = false;
    const auto unsignedOk =
        consumeSamlAssertion(samlDocument(""), unsignedExpected);
    CHECK(unsignedOk.ok);
    CHECK(unsignedOk.subjectNameId == "user1");

    // Unsigned assertion with a signature requirement must fail.
    CHECK(!consumeSamlAssertion(samlDocument(""), expected).ok);

    // Signed structure with no verifier configured must fail closed.
    CHECK(!consumeSamlAssertion(samlDocument(samlSignatureXml()),
                                expected)
               .ok);

    // A verifier that rejects must fail the assertion.
    SamlExpected rejecting = expected;
    rejecting.signatureVerifier =
        [](const SamlSignatureContext &) { return false; };
    const auto rejected = consumeSamlAssertion(
        samlDocument(samlSignatureXml()), rejecting);
    CHECK(!rejected.ok);

    // A verifier that accepts proves the structural path; the real
    // cryptographic verification stays inside the callback.
    SamlExpected accepting = expected;
    accepting.signatureVerifier =
        [](const SamlSignatureContext &) { return true; };
    const auto accepted = consumeSamlAssertion(
        samlDocument(samlSignatureXml()), accepting);
    CHECK(accepted.ok);
    CHECK(accepted.signatureVerified);

    SamlExpected wrongAudience = unsignedExpected;
    wrongAudience.audience = "https://other.example";
    CHECK(!consumeSamlAssertion(samlDocument(""), wrongAudience).ok);

    SamlExpected wrongIssuer = unsignedExpected;
    wrongIssuer.issuer = "https://evil.example";
    CHECK(!consumeSamlAssertion(samlDocument(""), wrongIssuer).ok);

    SamlExpected expired = unsignedExpected;
    expired.nowUnixSeconds = 1800000000;
    CHECK(!consumeSamlAssertion(samlDocument(""), expired).ok);

    SamlExpected replayed = unsignedExpected;
    replayed.assertionReplayCheck =
        [](std::string_view) { return true; };
    CHECK(!consumeSamlAssertion(samlDocument(""), replayed).ok);
}

std::string hexDecodeRaw(const std::string &hex)
{
    std::string out;
    auto valueOf = [](char ch) {
        if (ch >= '0' && ch <= '9')
            return ch - '0';
        if (ch >= 'a' && ch <= 'f')
            return ch - 'a' + 10;
        return ch - 'A' + 10;
    };
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2)
    {
        out.push_back(static_cast<char>(valueOf(hex[i]) * 16 +
                                        valueOf(hex[i + 1])));
    }
    return out;
}

void webAuthnFailureTests()
{
    using namespace drogon::security;
    const std::string challengeBytes(32, 'c');
    const std::string clientDataJson =
        std::string("{\"type\":\"webauthn.get\",\"challenge\":\"") +
        base64UrlEncode(challengeBytes) +
        "\",\"origin\":\"https://example.com\",\"crossOrigin\":false}";

    const std::string rpHash =
        hexDecodeRaw(drogon::utils::getSha256("example.com"));
    std::string authData = rpHash;
    authData.push_back('\x01');
    authData.append("\x00\x00\x00\x01", 4);

    WebAuthnAssertionVerification params;
    params.rpId = "example.com";
    params.expectedOrigins = {"https://example.com"};
    params.expectedChallengeBytes = challengeBytes;
    params.clientDataJson = clientDataJson;
    params.authenticatorData = authData;
    params.signature = "bogus-signature";
    params.publicKey.kty = 2;
    params.publicKey.algorithm = -7;
    params.publicKey.curve = 1;
    params.publicKey.x.assign(32, '\x01');
    params.publicKey.y.assign(32, '\x02');

    CHECK(!verifyWebAuthnAssertion(params).ok);

    WebAuthnAssertionVerification noKey = params;
    noKey.publicKey = CosePublicKey{};
    CHECK(!verifyWebAuthnAssertion(noKey).ok);

    WebAuthnAssertionVerification wrongRp = params;
    wrongRp.rpId = "evil.example";
    CHECK(!verifyWebAuthnAssertion(wrongRp).ok);

    WebAuthnAssertionVerification wrongChallenge = params;
    wrongChallenge.expectedChallengeBytes.assign(32, 'd');
    CHECK(!verifyWebAuthnAssertion(wrongChallenge).ok);

    WebAuthnAssertionVerification wrongOrigin = params;
    wrongOrigin.expectedOrigins = {"https://evil.example"};
    CHECK(!verifyWebAuthnAssertion(wrongOrigin).ok);

    WebAuthnAssertionVerification uvRequired = params;
    uvRequired.requireUserVerification = true;
    CHECK(!verifyWebAuthnAssertion(uvRequired).ok);

    WebAuthnAssertionVerification truncated = params;
    truncated.authenticatorData.assign(10, '\x00');
    CHECK(!verifyWebAuthnAssertion(truncated).ok);
}

void wipeJwtKeyMaterialTests()
{
    using namespace drogon::security;
    const auto now = static_cast<int64_t>(std::time(nullptr));
    JsonValue claims(JsonValue::Type::Object);
    claims["sub"] = JsonValue("user1");
    claims["exp"] = JsonValue(now + 3600);
    JwtExpected expected;
    expected.nowUnixSeconds = now;

    auto key = JwtKey::symmetricSecret("0123456789abcdefghijklmnopqrstuv");
    const auto enc = encode(claims, key);
    CHECK(enc.ok);
    JwtKey copy = key;
    wipeJwtKeyMaterial(copy);
    CHECK(copy.empty());
    CHECK(copy.secret.empty());
    CHECK(copy.pem.empty());
    CHECK(copy.der.empty());
    CHECK(!encode(claims, copy).ok);
    // Wiping the copy leaves the original usable.
    CHECK(decodeAndVerify(enc.token, key, expected).ok);

    JwtKey priv =
        JwtKey::fromPemPrivate(JwtAlgorithm::RS256, kRsa1PrivatePem);
    CHECK(encode(claims, priv).ok);
    wipeJwtKeyMaterial(priv);
    CHECK(priv.empty());
    CHECK(!encode(claims, priv).ok);

    // The oct JWK path still produces a working key after the
    // intermediate secret copies are wiped.
    JsonValue jwk(JsonValue::Type::Object);
    jwk["kty"] = JsonValue("oct");
    jwk["k"] = JsonValue(
        base64UrlEncode(std::string_view(
            "0123456789abcdefghijklmnopqrstuv")));
    const auto jwkKey = keyFromJwk(jwk);
    CHECK(jwkKey.has_value());
    if (jwkKey)
    {
        const auto jenc = encode(claims, *jwkKey);
        CHECK(jenc.ok);
        CHECK(decodeAndVerify(jenc.token, *jwkKey, expected).ok);
    }
    JsonValue badJwk(JsonValue::Type::Object);
    badJwk["kty"] = JsonValue("oct");
    badJwk["k"] = JsonValue(base64UrlEncode(std::string_view("short")));
    CHECK(!keyFromJwk(badJwk).has_value());
}

void tenantGenerationTests()
{
    using namespace drogon::security;
    TenantContext::clear();
    const auto clearedGen = TenantContext::currentGeneration();
    CHECK(TenantContext::currentId().empty());
    CHECK(TenantContext::currentId(clearedGen).empty());
    CHECK(!TenantContext::hasTenant());

    TenantContext::set("acme");
    const auto acmeGen = TenantContext::currentGeneration();
    CHECK(acmeGen != clearedGen);
    CHECK(TenantContext::currentId() == "acme");
    CHECK(TenantContext::currentId(acmeGen) == "acme");
    CHECK(TenantContext::hasTenant());
    CHECK(TenantContext::scopedKey("jobs") == "t:acme:jobs");
    CHECK(TenantContext::scopedKeyRequired("jobs").value_or("") ==
          "t:acme:jobs");

    TenantContext::set("globex");
    const auto globexGen = TenantContext::currentGeneration();
    // A token captured for the previous tenant fails closed.
    CHECK(TenantContext::currentId(acmeGen).empty());
    CHECK(TenantContext::currentId(globexGen) == "globex");
    CHECK(TenantContext::currentId() == "globex");

    {
        TenantContext::Scope scope("inner");
        const auto innerGen = TenantContext::currentGeneration();
        CHECK(TenantContext::currentId() == "inner");
        CHECK(TenantContext::currentId(innerGen) == "inner");
        CHECK(TenantContext::currentId(globexGen).empty());
    }
    // Scope exit restores the outer tenant under a fresh generation.
    CHECK(TenantContext::currentId() == "globex");
    CHECK(TenantContext::currentId(globexGen).empty());
    const auto restoredGen = TenantContext::currentGeneration();
    CHECK(TenantContext::currentId(restoredGen) == "globex");

    TenantContext::clear();
    CHECK(TenantContext::currentId(restoredGen).empty());
    CHECK(!TenantContext::hasTenant());
    CHECK(!TenantContext::scopedKeyRequired("jobs").has_value());
    TenantContext::clear();
}

JsonValue makeOctJwks(const std::string &kid, const std::string &secret)
{
    JsonValue jwk(JsonValue::Type::Object);
    jwk["kid"] = JsonValue(kid);
    jwk["kty"] = JsonValue("oct");
    jwk["k"] = JsonValue(drogon::security::base64UrlEncode(secret));
    JsonValue doc(JsonValue::Type::Object);
    JsonValue keys(JsonValue::Type::Array);
    keys.append(jwk);
    doc["keys"] = std::move(keys);
    return doc;
}

void jwksCacheSnapshotTests()
{
    using namespace drogon::security;
    const auto now = static_cast<int64_t>(std::time(nullptr));
    JsonValue claims(JsonValue::Type::Object);
    claims["sub"] = JsonValue("user1");
    claims["exp"] = JsonValue(now + 3600);
    JwtExpected expected;
    expected.nowUnixSeconds = now;

    JwksCache cache(4, 0);
    CHECK(!cache.resolve("kid1", JwtAlgorithm::HS256).has_value());
    CHECK(!cache.isFresh());
    CHECK(cache.size() == 0);

    std::string error;
    const std::string secret1 = "0123456789abcdefghijklmnopqrstuv";
    CHECK(cache.updateFromJwksJson(makeOctJwks("kid1", secret1), 300,
                                   error));
    CHECK(cache.isFresh());
    CHECK(cache.size() == 1);
    const auto resolved = cache.resolve("kid1", JwtAlgorithm::HS256);
    CHECK(resolved.has_value());
    if (resolved)
    {
        const auto enc = encode(claims, *resolved);
        CHECK(enc.ok);
        CHECK(decodeAndVerify(enc.token,
                              resolverForSingleKey(*resolved),
                              expected)
                  .ok);
    }
    CHECK(!cache.resolve("kid1", JwtAlgorithm::RS256).has_value());
    CHECK(!cache.resolve("unknown", JwtAlgorithm::HS256).has_value());

    // A malformed update leaves the live snapshot intact.
    JsonValue badDoc(JsonValue::Type::Object);
    CHECK(!cache.updateFromJwksJson(badDoc, 300, error));
    CHECK(cache.resolve("kid1", JwtAlgorithm::HS256).has_value());
    CHECK(cache.isFresh());

    // A replacement snapshot drops the old kid entirely.
    const std::string secret2 = "wxyzwxyzwxyzwxyzwxyzwxyzwxyz1234";
    CHECK(cache.updateFromJwksJson(makeOctJwks("kid2", secret2), 300,
                                   error));
    CHECK(!cache.resolve("kid1", JwtAlgorithm::HS256).has_value());
    CHECK(cache.resolve("kid2", JwtAlgorithm::HS256).has_value());

    // Concurrent resolves while snapshots flip: a returned key is
    // always algorithm-coherent and resolution never crashes.
    std::atomic<bool> stop{false};
    std::atomic<bool> sawBadKey{false};
    std::vector<std::thread> readers;
    for (int i = 0; i < 3; ++i)
    {
        readers.emplace_back([&cache, &stop, &sawBadKey]() {
            while (!stop.load())
            {
                const auto key =
                    cache.resolve("kid1", JwtAlgorithm::HS256);
                if (key && key->algorithm != JwtAlgorithm::HS256)
                    sawBadKey.store(true);
                const auto key2 =
                    cache.resolve("kid2", JwtAlgorithm::HS256);
                if (key2 && key2->algorithm != JwtAlgorithm::HS256)
                    sawBadKey.store(true);
            }
        });
    }
    for (int i = 0; i < 50; ++i)
    {
        (void)cache.updateFromJwksJson(makeOctJwks("kid1", secret1), 300,
                                       error);
        (void)cache.updateFromJwksJson(makeOctJwks("kid2", secret2), 300,
                                       error);
    }
    stop.store(true);
    for (auto &thread : readers)
        thread.join();
    CHECK(!sawBadKey.load());
}

void webAuthnCoseCacheTests()
{
    using namespace drogon::security;
    const std::string challengeBytes(32, 'c');
    const std::string clientDataJson =
        std::string("{\"type\":\"webauthn.get\",\"challenge\":\"") +
        base64UrlEncode(challengeBytes) +
        "\",\"origin\":\"https://example.com\",\"crossOrigin\":false}";
    const std::string rpHash =
        hexDecodeRaw(drogon::utils::getSha256("example.com"));
    std::string authData = rpHash;
    authData.push_back('\x05');
    authData.append("\x00\x00\x00\x02", 4);

    WebAuthnAssertionVerification params;
    params.rpId = "example.com";
    params.expectedOrigins = {"https://example.com"};
    params.expectedChallengeBytes = challengeBytes;
    params.clientDataJson = clientDataJson;
    params.authenticatorData = authData;
    // DER ECDSA signature over authData || sha256(clientDataJson),
    // produced with OpenSSL over a P-256 fixture key; first verify
    // goes through the COSE parse, the second through the cache.
    params.signature = hexDecodeRaw(
        "304502201352675e2a7ea86df0392d72b38b71027ec8e0d3cfa60aa4310d40c"
        "683b4d4de022100aea1de91c0cb30996a27b28c8b133656937c2a4d3c6ec535"
        "9e5afa0aef4d53bf");
    params.publicKey.kty = 2;
    params.publicKey.algorithm = -7;
    params.publicKey.curve = 1;
    // 32-byte coordinates (the B4-3 fixture originally split the
    // concatenated X||Y one byte off: 31-byte x and 33-byte y).
    params.publicKey.x = hexDecodeRaw(
        "eb8470ed03c4a4633e6d2d211afede5b7c6128dc41c22170295252f99fcc746d");
    params.publicKey.y = hexDecodeRaw(
        "e7073b896af7e94c065ab2b4c9c604700e17bb33723a4ac68e323d53a2c1691b");
    params.storedSignCount = 1;
    const auto firstVerify = verifyWebAuthnAssertion(params);
    if (!firstVerify.ok)
    {
        std::cerr << "m9 webauthn first verify error: "
                  << firstVerify.error << "\n";
    }
    CHECK(firstVerify.ok);
    CHECK(verifyWebAuthnAssertion(params).ok);

    auto tampered = params;
    tampered.signature[10] =
        static_cast<char>(tampered.signature[10] ^ 0x01);
    CHECK(!verifyWebAuthnAssertion(tampered).ok);

    auto wrongKey = params;
    wrongKey.publicKey.x[0] =
        static_cast<char>(wrongKey.publicKey.x[0] ^ 0x01);
    CHECK(!verifyWebAuthnAssertion(wrongKey).ok);

    auto replayed = params;
    replayed.storedSignCount = 2;
    CHECK(!verifyWebAuthnAssertion(replayed).ok);
}

std::string replaceAllText(std::string text,
                           const std::string &from,
                           const std::string &to)
{
    std::size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos)
    {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

void samlPinnedVerifierTests()
{
    using namespace drogon::security;
    const char *kPubRsa1 = R"PEM(-----BEGIN PUBLIC KEY-----
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEA20/DVFmZWOsZsCfI1das
AsUFq+hr+F5YgLMrMM8k65zSa+9HS9UMoFZlxc0FmuDc+YgVd0noaHV0L63G0yTH
5MftAU+VxyWxv5LZrVoDeOooS1+E8bGsMNKerklcIL8CFzVE6OTaeS0NNlsw3BmY
BpWT68KpRhjThkG3+CkIVR/WwMyUtX5HYrTV047S+uoQ8mnMpelWEroM8DkRkxzD
CXZ7RrR5xq+k7Cv+qvRcL+OjxZKFyGOOZXz+ok+rkpm1CuGoKEk94IUCB5N30ljr
ozbR2SMGXEeEIC9EFSQyyHz6ZOIej5xsLQNOWYs3ycSxkCXDkyLn/PlrJhZauXIx
rQIDAQAB
-----END PUBLIC KEY-----
)PEM";
    const char *kPubRsa2 = R"PEM(-----BEGIN PUBLIC KEY-----
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8AMIIBCgKCAQEAsgkiHtwYLSbGx/FDte9V
wVXBkiu9pF9qRf70mfZRVjaklxDBM6CqaYlAYLONrxFhwtgyltNCdQVbr+8y7tQo
ruZ8HoH/mEj9EnY98yOqDw5KwK36Pxs9/XoYekwjSNyInKxQvST/gp6+/YqiNtOY
iXDQhVzvjfkVAd0Co63UOGyw5SOdRo5O18gSkNlW4l5DqdEVnWDWH0cns5x2IAXo
7vPhJTjNKsHkaFACcLGMW0Fgfk50Nx4Jt6AD866kek2KrLFV6CPquuxU1nk6SBNr
4stavnziEW7mtEFTz0prnXWRixrgMmiq77Tru6Cl2+TEvx6Ep77MNGRXzg9+HqVk
XwIDAQAB
-----END PUBLIC KEY-----
)PEM";

    const auto pinned1 = makePinnedSamlSignatureVerifier(kPubRsa1);
    const auto pinned2 = makePinnedSamlSignatureVerifier(kPubRsa2);
    CHECK(pinned1.has_value());
    CHECK(pinned2.has_value());
    CHECK(!makePinnedSamlSignatureVerifier("not a pem").has_value());
    CHECK(!makePinnedSamlSignatureVerifier("").has_value());
    if (!pinned1 || !pinned2)
        return;

    // Hand-canonicalized fixture: the digest is SHA-256 over the
    // inclusive-C14N form of the assertion without its Signature
    // element, and the signature is RSA PKCS#1 v1.5 with SHA-256
    // over the inclusive-C14N form of SignedInfo (both produced
    // with OpenSSL over the byte strings in the B4-3 report).
    const std::string doc =
        "<Assertion xmlns=\"urn:oasis:names:tc:SAML:2.0:assertion\" "
        "ID=\"_abc\" Version=\"2.0\">"
        "<Issuer>https://idp.example</Issuer>"
        "<Subject><NameID>user1</NameID>"
        "<SubjectConfirmation "
        "Method=\"urn:oasis:names:tc:SAML:2.0:cm:bearer\">"
        "<SubjectConfirmationData "
        "NotOnOrAfter=\"2024-01-01T00:00:00Z\" "
        "Recipient=\"https://sp.example/acs\"/>"
        "</SubjectConfirmation></Subject>"
        "<Conditions NotBefore=\"2023-01-01T00:00:00Z\" "
        "NotOnOrAfter=\"2024-01-01T00:00:00Z\">"
        "<AudienceRestriction>"
        "<Audience>https://sp.example</Audience>"
        "</AudienceRestriction></Conditions>"
        "<ds:Signature xmlns:ds=\"http://www.w3.org/2000/09/xmldsig#\">"
        "<ds:SignedInfo>"
        "<ds:CanonicalizationMethod "
        "Algorithm=\"http://www.w3.org/TR/2001/REC-xml-c14n-20010315\"/>"
        "<ds:SignatureMethod "
        "Algorithm=\"http://www.w3.org/2001/04/xmldsig-more#rsa-sha256\"/>"
        "<ds:Reference URI=\"#_abc\">"
        "<ds:Transforms>"
        "<ds:Transform "
        "Algorithm=\"http://www.w3.org/2000/09/xmldsig#enveloped-signature\"/>"
        "<ds:Transform "
        "Algorithm=\"http://www.w3.org/TR/2001/REC-xml-c14n-20010315\"/>"
        "</ds:Transforms>"
        "<ds:DigestMethod "
        "Algorithm=\"http://www.w3.org/2001/04/xmlenc#sha256\"/>"
        "<ds:DigestValue>7So0Rm4pXexBBmzWepQHxTY/Oxmk8iWNqkE68/qI7c4="
        "</ds:DigestValue>"
        "</ds:Reference></ds:SignedInfo>"
        "<ds:SignatureValue>"
        "KfqRLh0eT3GCk4CkahIYYeQnaPtS3zYEOeQXr/6lmYduRlBgLQ4LvGwg2wGlNbz"
        "7ThJIlcdiMINwU+waZHJ1vrAT/NbMmJY+uxDa3YbGftv7QOa0ywd47dGBYv3pLK"
        "9h135AsMiOTFKcaf7pjnXknfmptf6HAfLGeXUQc96mVWFfw7wn7SLgdoWgJvxVsv"
        "V/pE1JrTHSsKXVNb+gPrQ9ZAoiNZEQzOeIpkW7h7nvPJ+RLmOCW9tScRvluyDOk"
        "mq30f0KdgyBVp4PnpheI0Y5uF+y9KBjQPiFNfvLZYkdlJOQbbrimpI9H2vUZpcy"
        "USDHtk565OxqzgtszLW6NbRq3w=="
        "</ds:SignatureValue></ds:Signature></Assertion>";

    SamlExpected expected;
    expected.audience = "https://sp.example";
    expected.issuer = "https://idp.example";
    expected.recipient = "https://sp.example/acs";
    expected.nowUnixSeconds = 1700000000;
    expected.signatureVerifier = *pinned1;

    const auto accepted = consumeSamlAssertion(doc, expected);
    CHECK(accepted.ok);
    CHECK(accepted.signatureVerified);
    CHECK(accepted.subjectNameId == "user1");

    SamlExpected wrongKey = expected;
    wrongKey.signatureVerifier = *pinned2;
    CHECK(!consumeSamlAssertion(doc, wrongKey).ok);

    const std::string tampered = replaceAllText(
        doc, "<NameID>user1</NameID>", "<NameID>user2</NameID>");
    CHECK(!consumeSamlAssertion(tampered, expected).ok);

    const std::string badDigest = replaceAllText(
        doc,
        "7So0Rm4pXexBBmzWepQHxTY/Oxmk8iWNqkE68/qI7c4=",
        "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=");
    CHECK(!consumeSamlAssertion(badDigest, expected).ok);

    const std::string exclusive = replaceAllText(
        doc,
        "http://www.w3.org/TR/2001/REC-xml-c14n-20010315",
        "http://www.w3.org/2001/10/xml-exc-c14n#");
    CHECK(!consumeSamlAssertion(exclusive, expected).ok);

    const std::string withComments = replaceAllText(
        doc,
        "http://www.w3.org/TR/2001/REC-xml-c14n-20010315",
        "http://www.w3.org/TR/2001/REC-xml-c14n-20010315#WithComments");
    CHECK(!consumeSamlAssertion(withComments, expected).ok);

    const std::string xpath = replaceAllText(
        doc,
        "http://www.w3.org/2000/09/xmldsig#enveloped-signature",
        "http://www.w3.org/TR/1999/REC-xpath-19991116");
    CHECK(!consumeSamlAssertion(xpath, expected).ok);
}

} // namespace

std::pair<int, int> runPhaseB42M9Tests()
{
    runSection("secureString", secureStringTests);
    runSection("apiKeyAdoption", apiKeyAdoptionTests);
    runSection("evpKeyCache", evpKeyCacheTests);
    runSection("atomicSnapshots", atomicSnapshotTests);
    runSection("samlFailures", samlFailureTests);
    runSection("webAuthnFailures", webAuthnFailureTests);
    runSection("wipeJwtKeyMaterial", wipeJwtKeyMaterialTests);
    runSection("tenantGeneration", tenantGenerationTests);
    runSection("jwksCacheSnapshots", jwksCacheSnapshotTests);
    runSection("webAuthnCoseCache", webAuthnCoseCacheTests);
    runSection("samlPinnedVerifier", samlPinnedVerifierTests);
    return {g_m9Checks, g_m9Failures};
}

int main()
{
    const auto result = runPhaseB42M9Tests();
    std::cout << "phase_b42_m9: " << result.first << " checks, "
              << result.second << " failures\n";
    return result.second == 0 ? 0 : 1;
}
