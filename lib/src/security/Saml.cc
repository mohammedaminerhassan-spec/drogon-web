#include <drogon/security/Saml.h>
#include <drogon/security/Crypto.h>
#include <drogon/utils/Utilities.h>
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/ec.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <zlib.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

namespace drogon
{
namespace security
{
namespace
{

constexpr std::size_t kMaxAssertionBytes = 1024 * 1024;
constexpr std::size_t kMaxXmlDepth = 64;
constexpr std::size_t kMaxXmlElements = 8192;
constexpr std::size_t kMaxXmlNameLength = 1024;
constexpr std::size_t kMaxAttributeNames = 256;
constexpr std::size_t kMaxAttributeValuesPerName = 512;
constexpr std::size_t kMaxSignatureTextLength = 65536;
constexpr const char *kBearerMethod =
    "urn:oasis:names:tc:SAML:2.0:cm:bearer";
constexpr const char *kSuccessStatus =
    "urn:oasis:names:tc:SAML:2.0:status:Success";

int64_t floorDiv86400(int64_t secs) noexcept
{
    if (secs >= 0)
        return secs / 86400;
    return -((-secs + 86399) / 86400);
}
int64_t daysFromCivil(int64_t year, unsigned month, unsigned day) noexcept
{
    year -= month <= 2 ? 1 : 0;
    const int64_t era = (year >= 0 ? year : year - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(year - era * 400);
    const unsigned doy =
        (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<int64_t>(doe) - 719468;
}

struct CivilDate
{
    int64_t year{0};
    unsigned month{1};
    unsigned day{1};
};

CivilDate civilFromDays(int64_t days) noexcept
{
    const int64_t z = days + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe =
        (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t year = static_cast<int64_t>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned day = doy - (153 * mp + 2) / 5 + 1;
    const unsigned month = mp + (mp < 10 ? 3 : -9);
    year += month <= 2 ? 1 : 0;
    return CivilDate{year, month, day};
}

bool isLeapYear(int64_t year) noexcept
{
    return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

unsigned daysInMonth(int64_t year, unsigned month) noexcept
{
    static constexpr unsigned kDays[] = {31, 28, 31, 30, 31, 30,
                                         31, 31, 30, 31, 30, 31};
    if (month < 1 || month > 12)
        return 0;
    if (month == 2 && isLeapYear(year))
        return 29;
    return kDays[month - 1];
}

std::optional<int> parseFixedDigits(std::string_view value,
                                      std::size_t pos,
                                      std::size_t count) noexcept
{
    if (pos + count > value.size())
        return std::nullopt;
    int result = 0;
    for (std::size_t i = 0; i < count; ++i)
    {
        const char ch = value[pos + i];
        if (ch < '0' || ch > '9')
            return std::nullopt;
        result = result * 10 + (ch - '0');
    }
    return result;
}

std::string_view trimWs(std::string_view value) noexcept
{
    while (!value.empty() &&
           (value.front() == ' ' || value.front() == '\t' ||
            value.front() == '\n' || value.front() == '\r'))
        value.remove_prefix(1);
    while (!value.empty() &&
           (value.back() == ' ' || value.back() == '\t' ||
            value.back() == '\n' || value.back() == '\r'))
        value.remove_suffix(1);
    return value;
}

std::string localPartOf(std::string_view qualified) noexcept
{
    const std::size_t colon = qualified.find(':');
    if (colon == std::string_view::npos)
        return std::string(qualified);
    return std::string(qualified.substr(colon + 1));
}

bool isNameStartChar(unsigned char ch) noexcept
{
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
           ch == '_' || ch >= 0x80;
}

bool isNameChar(unsigned char ch) noexcept
{
    return isNameStartChar(ch) || (ch >= '0' && ch <= '9') || ch == '-' ||
           ch == '.' || ch == ':';
}

struct XmlNode
{
    std::string qualifiedName;
    std::string localName;
    std::vector<std::pair<std::string, std::string>> attributes;
    std::vector<XmlNode> children;
    std::string text;
    std::size_t startOffset{0};
    std::size_t endOffset{0};

    const std::string *findAttribute(std::string_view name) const
    {
        for (const auto &attr : attributes)
        {
            if (attr.first == name)
                return &attr.second;
        }
        for (const auto &attr : attributes)
        {
            if (localPartOf(attr.first) == name)
                return &attr.second;
        }
        return nullptr;
    }

    std::string attributeOrEmpty(std::string_view name) const
    {
        const std::string *value = findAttribute(name);
        return value == nullptr ? std::string() : *value;
    }
};

const XmlNode *firstDirectChild(const XmlNode &node, std::string_view local)
{
    for (const XmlNode &child : node.children)
    {
        if (child.localName == local)
            return &child;
    }
    return nullptr;
}

void collectByLocal(const XmlNode &node,
                    std::string_view local,
                    std::vector<const XmlNode *> &out)
{
    if (node.localName == local)
        out.push_back(&node);
    for (const XmlNode &child : node.children)
        collectByLocal(child, local, out);
}

bool appendDescendantText(const XmlNode &node,
                          std::string &out,
                          std::size_t cap)
{
    if (out.size() + node.text.size() > cap)
        return false;
    out.append(node.text);
    for (const XmlNode &child : node.children)
    {
        if (!appendDescendantText(child, out, cap))
            return false;
    }
    return true;
}

std::string trimmedDescendantText(const XmlNode &node, bool &okOut)
{
    std::string text;
    okOut = appendDescendantText(node, text, 65536);
    if (!okOut)
        return std::string();
    return std::string(trimWs(text));
}
class XmlParser
{
  public:
    explicit XmlParser(std::string_view input) noexcept : input_(input)
    {
    }

    bool parseDocument(XmlNode &rootOut)
    {
        skipBom();
        if (!skipMisc( true))
            return false;
        if (pos_ >= input_.size())
        {
            error_ = "xml document is empty";
            return false;
        }
        if (!parseElement(rootOut, 0))
            return false;
        if (!skipMisc( false))
            return false;
        if (pos_ != input_.size())
        {
            error_ = "xml document has trailing content";
            return false;
        }
        return true;
    }

    const std::string &error() const noexcept
    {
        return error_;
    }

  private:
    std::string_view input_;
    std::size_t pos_{0};
    std::size_t elementCount_{0};
    std::string error_;

    bool fail(const char *message)
    {
        error_ = message;
        return false;
    }

    void skipBom()
    {
        if (input_.size() >= 3 &&
            static_cast<unsigned char>(input_[0]) == 0xEF &&
            static_cast<unsigned char>(input_[1]) == 0xBB &&
            static_cast<unsigned char>(input_[2]) == 0xBF)
            pos_ = 3;
    }

    bool startsWith(std::string_view prefix) const noexcept
    {
        return input_.size() - pos_ >= prefix.size() &&
               input_.substr(pos_, prefix.size()) == prefix;
    }

    void skipWhitespace()
    {
        while (pos_ < input_.size() &&
               (input_[pos_] == ' ' || input_[pos_] == '\t' ||
                input_[pos_] == '\n' || input_[pos_] == '\r'))
            ++pos_;
    }

    bool skipComment()
    {
        const std::size_t close = input_.find("-->", pos_ + 4);
        if (close == std::string_view::npos)
            return fail("unterminated xml comment");
        pos_ = close + 3;
        return true;
    }

    bool skipMisc(bool allowDeclaration)
    {
        bool declarationSeen = false;
        while (true)
        {
            skipWhitespace();
            if (pos_ >= input_.size())
                return true;
            if (startsWith("<!--"))
            {
                if (!skipComment())
                    return false;
                continue;
            }
            if (startsWith("<?"))
            {
                if (!allowDeclaration || declarationSeen ||
                    !startsWith("<?xml"))
                    return fail("xml processing instruction not allowed");
                const std::size_t close = input_.find("?>", pos_ + 5);
                if (close == std::string_view::npos)
                    return fail("unterminated xml declaration");
                pos_ = close + 2;
                declarationSeen = true;
                continue;
            }
            if (startsWith("<!"))
                return fail("xml declaration not allowed");
            return true;
        }
    }

    bool parseName(std::string &out)
    {
        const std::size_t begin = pos_;
        if (pos_ >= input_.size() ||
            !isNameStartChar(static_cast<unsigned char>(input_[pos_])))
            return fail("xml name is malformed");
        ++pos_;
        while (pos_ < input_.size() &&
               isNameChar(static_cast<unsigned char>(input_[pos_])))
            ++pos_;
        if (pos_ - begin > kMaxXmlNameLength)
            return fail("xml name is too long");
        out = std::string(input_.substr(begin, pos_ - begin));
        return true;
    }

    bool decodeEntityAt(std::size_t &cursor, std::string &out)
    {
        const std::size_t semi = input_.find(';', cursor + 1);
        if (semi == std::string_view::npos || semi - cursor > 12)
            return fail("xml entity reference is malformed");
        const std::string_view body =
            input_.substr(cursor + 1, semi - cursor - 1);
        cursor = semi + 1;
        if (body == "amp")
        {
            out.push_back('&');
            return true;
        }
        if (body == "lt")
        {
            out.push_back('<');
            return true;
        }
        if (body == "gt")
        {
            out.push_back('>');
            return true;
        }
        if (body == "quot")
        {
            out.push_back('"');
            return true;
        }
        if (body == "apos")
        {
            out.push_back('\'');
            return true;
        }
        if (!body.empty() && body[0] == '#')
        {
            bool hex = false;
            std::size_t digitsBegin = 1;
            if (body.size() > 2 && (body[1] == 'x' || body[1] == 'X'))
            {
                hex = true;
                digitsBegin = 2;
            }
            if (digitsBegin >= body.size())
                return fail("xml character reference is malformed");
            uint64_t value = 0;
            for (std::size_t i = digitsBegin; i < body.size(); ++i)
            {
                const char ch = body[i];
                unsigned digit = 0;
                if (ch >= '0' && ch <= '9')
                    digit = static_cast<unsigned>(ch - '0');
                else if (hex && ch >= 'a' && ch <= 'f')
                    digit = static_cast<unsigned>(ch - 'a' + 10);
                else if (hex && ch >= 'A' && ch <= 'F')
                    digit = static_cast<unsigned>(ch - 'A' + 10);
                else
                    return fail("xml character reference is malformed");
                value = value * (hex ? 16 : 10) + digit;
                if (value > 0x10FFFF)
                    return fail("xml character reference is out of range");
            }
            if ((value >= 0xD800 && value <= 0xDFFF) || value == 0)
                return fail("xml character reference is out of range");
            appendUtf8(out, static_cast<uint32_t>(value));
            return true;
        }
        return fail("xml entity reference is not allowed");
    }

    static void appendUtf8(std::string &out, uint32_t value)
    {
        if (value < 0x80)
        {
            out.push_back(static_cast<char>(value));
        }
        else if (value < 0x800)
        {
            out.push_back(static_cast<char>(0xC0 | (value >> 6)));
            out.push_back(static_cast<char>(0x80 | (value & 0x3F)));
        }
        else if (value < 0x10000)
        {
            out.push_back(static_cast<char>(0xE0 | (value >> 12)));
            out.push_back(static_cast<char>(0x80 | ((value >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (value & 0x3F)));
        }
        else
        {
            out.push_back(static_cast<char>(0xF0 | (value >> 18)));
            out.push_back(static_cast<char>(0x80 | ((value >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((value >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (value & 0x3F)));
        }
    }

    bool parseElement(XmlNode &node, std::size_t depth)
    {
        if (depth > kMaxXmlDepth)
            return fail("xml nesting is too deep");
        if (++elementCount_ > kMaxXmlElements)
            return fail("xml element count is too large");
        node.startOffset = pos_;
        if (pos_ >= input_.size() || input_[pos_] != '<')
            return fail("xml element is malformed");
        ++pos_;
        if (!parseName(node.qualifiedName))
            return false;
        node.localName = localPartOf(node.qualifiedName);
        while (true)
        {
            std::size_t spacedBegin = pos_;
            skipWhitespace();
            const bool hadSpace = pos_ > spacedBegin;
            if (startsWith("/>"))
            {
                pos_ += 2;
                node.endOffset = pos_;
                return true;
            }
            if (pos_ < input_.size() && input_[pos_] == '>')
            {
                ++pos_;
                break;
            }
            if (!hadSpace)
                return fail("xml attribute separator is missing");
            std::string attrName;
            if (!parseName(attrName))
                return false;
            for (const auto &existing : node.attributes)
            {
                if (existing.first == attrName)
                    return fail("xml attribute is duplicated");
            }
            skipWhitespace();
            if (pos_ >= input_.size() || input_[pos_] != '=')
                return fail("xml attribute assignment is malformed");
            ++pos_;
            skipWhitespace();
            if (pos_ >= input_.size() ||
                (input_[pos_] != '"' && input_[pos_] != '\''))
                return fail("xml attribute value is malformed");
            const char quote = input_[pos_];
            ++pos_;
            std::string value;
            while (true)
            {
                if (pos_ >= input_.size())
                    return fail("unterminated xml attribute value");
                const char ch = input_[pos_];
                if (ch == quote)
                {
                    ++pos_;
                    break;
                }
                if (ch == '<')
                    return fail("xml attribute value contains markup");
                if (ch == '&')
                {
                    if (!decodeEntityAt(pos_, value))
                        return false;
                    continue;
                }
                if (ch == '\t' || ch == '\n' || ch == '\r')
                    value.push_back(' ');
                else
                    value.push_back(ch);
                ++pos_;
            }
            node.attributes.emplace_back(std::move(attrName),
                                         std::move(value));
        }
        while (true)
        {
            if (pos_ >= input_.size())
                return fail("xml element is not closed");
            if (input_[pos_] == '<')
            {
                if (startsWith("</"))
                {
                    pos_ += 2;
                    std::string closingName;
                    if (!parseName(closingName))
                        return false;
                    if (closingName != node.qualifiedName)
                        return fail("xml closing tag does not match");
                    skipWhitespace();
                    if (pos_ >= input_.size() || input_[pos_] != '>')
                        return fail("xml closing tag is malformed");
                    ++pos_;
                    node.endOffset = pos_;
                    return true;
                }
                if (startsWith("<!--"))
                {
                    if (!skipComment())
                        return false;
                    continue;
                }
                if (startsWith("<![CDATA["))
                {
                    const std::size_t contentBegin = pos_ + 9;
                    const std::size_t close =
                        input_.find("]]>", contentBegin);
                    if (close == std::string_view::npos)
                        return fail("unterminated xml CDATA section");
                    node.text.append(
                        input_.substr(contentBegin, close - contentBegin));
                    pos_ = close + 3;
                    continue;
                }
                if (startsWith("<!"))
                    return fail("xml markup declaration not allowed");
                if (startsWith("<?"))
                    return fail("xml processing instruction not allowed");
                XmlNode child;
                if (!parseElement(child, depth + 1))
                    return false;
                node.children.push_back(std::move(child));
                continue;
            }
            while (pos_ < input_.size() && input_[pos_] != '<')
            {
                if (input_[pos_] == '&')
                {
                    if (!decodeEntityAt(pos_, node.text))
                        return false;
                    continue;
                }
                if (input_.substr(pos_, 3) == "]]>")
                    return fail("xml text contains a forbidden sequence");
                node.text.push_back(input_[pos_]);
                ++pos_;
            }
        }
    }
};

struct EvpPkeyDeleter
{
    void operator()(EVP_PKEY *p) const noexcept
    {
        EVP_PKEY_free(p);
    }
};
struct EvpMdCtxDeleter
{
    void operator()(EVP_MD_CTX *p) const noexcept
    {
        EVP_MD_CTX_free(p);
    }
};
struct BioDeleter
{
    void operator()(BIO *p) const noexcept
    {
        BIO_free(p);
    }
};
struct BnDeleter
{
    void operator()(BIGNUM *p) const noexcept
    {
        BN_free(p);
    }
};
struct EcdsaSigDeleter
{
    void operator()(ECDSA_SIG *p) const noexcept
    {
        ECDSA_SIG_free(p);
    }
};
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;
using EvpPkeySharedPtr = std::shared_ptr<EVP_PKEY>;
using EvpMdCtxPtr = std::unique_ptr<EVP_MD_CTX, EvpMdCtxDeleter>;
using BioPtr = std::unique_ptr<BIO, BioDeleter>;
using BnPtr = std::unique_ptr<BIGNUM, BnDeleter>;
using EcdsaSigPtr = std::unique_ptr<ECDSA_SIG, EcdsaSigDeleter>;

constexpr const char *kXmlNamespaceUri =
    "http://www.w3.org/XML/1998/namespace";
constexpr const char *kEnvelopedSignatureTransform =
    "http://www.w3.org/2000/09/xmldsig#enveloped-signature";
constexpr const char *kInclusiveC14nTransform =
    "http://www.w3.org/TR/2001/REC-xml-c14n-20010315";

struct NsBinding
{
    std::string prefix;
    std::string uri;
};
using NsContext = std::vector<NsBinding>;

std::optional<std::string> lookupNs(const NsContext &context,
                                    std::string_view prefix)
{
    for (auto it = context.rbegin(); it != context.rend(); ++it)
    {
        if (it->prefix == prefix)
            return it->uri;
    }
    return std::nullopt;
}

bool isNsDeclarationName(std::string_view name) noexcept
{
    return name == "xmlns" ||
           (name.size() > 6 && name.substr(0, 6) == "xmlns:");
}

NsContext nsContextWith(const NsContext &parent, const XmlNode &node)
{
    NsContext context = parent;
    for (const auto &attr : node.attributes)
    {
        if (attr.first == "xmlns")
        {
            context.push_back(NsBinding{"", attr.second});
        }
        else if (attr.first.size() > 6 &&
                 attr.first.compare(0, 6, "xmlns:") == 0)
        {
            context.push_back(
                NsBinding{attr.first.substr(6), attr.second});
        }
    }
    return context;
}

std::map<std::string, std::string> effectiveNsMap(const NsContext &context)
{
    std::map<std::string, std::string> effective;
    for (const auto &binding : context)
    {
        effective[binding.prefix] = binding.uri;
    }
    return effective;
}

void appendC14nText(std::string &out, std::string_view value)
{
    for (const char ch : value)
    {
        switch (ch)
        {
            case '&':
                out.append("&amp;");
                break;
            case '<':
                out.append("&lt;");
                break;
            case '>':
                out.append("&gt;");
                break;
            case '\r':
                out.append("&#xD;");
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
}

void appendC14nAttributeValue(std::string &out, std::string_view value)
{
    for (const char ch : value)
    {
        switch (ch)
        {
            case '&':
                out.append("&amp;");
                break;
            case '<':
                out.append("&lt;");
                break;
            case '"':
                out.append("&quot;");
                break;
            case '\t':
                out.append("&#x9;");
                break;
            case '\n':
                out.append("&#xA;");
                break;
            case '\r':
                out.append("&#xD;");
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
}

// KNOWN DEVIATION (audit AG6-07): this hand-rolled canonicalizer is NOT
// spec-exact XML-DSig inclusive C14N
// (http://www.w3.org/TR/2001/REC-xml-c14n-20010315). Two known
// differences from standard implementations:
//
// 1. Namespace rendering: at the apex we render every in-scope namespace
//    declaration with a non-empty URI (see the `apex` branch below),
//    whereas inclusive C14N renders only *visibly utilized* namespace
//    nodes (those used by element/attribute names within the subtree,
//    plus declarations inherited from outside the subtree that are used
//    inside it, hoisted to the apex). Documents carrying unused
//    declarations (e.g. xmlns:xsi emitted by many IdPs) therefore
//    canonicalize differently here than in the signer's stack.
//
// 2. Line endings: an XML processor normalizes literal CR/CRLF in element
//    content to LF *before* canonicalization; this parser keeps CR and
//    appendC14nText re-escapes it as &#xD;.
//
// Both deviations fail CLOSED: a mismatch with the signer's digest or
// signature simply fails verification (legitimate assertions may be
// rejected), never accepts an attacker-chosen canonical form, because the
// digest/signature are recomputed over the actual document content and
// compared against values bound inside the signed SignedInfo.
//
// TODO(security): replace with spec-exact C14N (or a vetted library):
// compute visibly-utilized namespaces per node, render only those at their
// declaration nodes, hoist inherited-but-used declarations to the apex,
// and normalize line endings in the parser. Add test vectors cross-checked
// against a reference C14N implementation and a known-good signed SAML
// fixture before changing the fail-closed behavior.
bool canonicalizeNode(const XmlNode &node,
                      const NsContext &parentContext,
                      bool apex,
                      std::string &out)
{
    const NsContext context = nsContextWith(parentContext, node);
    const std::map<std::string, std::string> effective =
        effectiveNsMap(context);
    const std::map<std::string, std::string> parentEffective =
        effectiveNsMap(parentContext);
    std::vector<std::pair<std::string, std::string>> rendered;
    for (const auto &entry : effective)
    {
        if (entry.first == "xml")
            continue;
        if (apex)
        {
            if (!entry.second.empty())
            {
                rendered.push_back(entry);
            }
            else if (entry.first.empty())
            {
                const auto parentDefault = parentEffective.find("");
                if (parentDefault != parentEffective.end() &&
                    !parentDefault->second.empty())
                    rendered.push_back(entry);
            }
            continue;
        }
        const auto parentEntry = parentEffective.find(entry.first);
        const bool parentHas = parentEntry != parentEffective.end() &&
                               !parentEntry->second.empty();
        if (entry.second.empty())
        {
            if (parentHas)
                rendered.push_back(entry);
        }
        else if (parentEntry == parentEffective.end() ||
                 parentEntry->second != entry.second)
        {
            rendered.push_back(entry);
        }
    }
    struct SortedAttribute
    {
        std::string uri;
        std::string localName;
        std::string qualifiedName;
        const std::string *value;
    };
    std::vector<SortedAttribute> attributes;
    for (const auto &attr : node.attributes)
    {
        if (isNsDeclarationName(attr.first))
            continue;
        const std::size_t colon = attr.first.find(':');
        const std::string prefix =
            colon == std::string::npos
                ? std::string()
                : attr.first.substr(0, colon);
        const std::string localName =
            colon == std::string::npos
                ? attr.first
                : attr.first.substr(colon + 1);
        std::string uri;
        if (prefix.empty())
        {
            uri = "";
        }
        else if (prefix == "xml")
        {
            uri = kXmlNamespaceUri;
        }
        else
        {
            const auto found = lookupNs(context, prefix);
            if (!found || found->empty())
                return false;
            uri = *found;
        }
        attributes.push_back(
            SortedAttribute{uri, localName, attr.first, &attr.second});
    }
    std::sort(attributes.begin(),
              attributes.end(),
              [](const SortedAttribute &lhs, const SortedAttribute &rhs) {
                  if (lhs.uri != rhs.uri)
                      return lhs.uri < rhs.uri;
                  return lhs.localName < rhs.localName;
              });
    out.push_back('<');
    out.append(node.qualifiedName);
    for (const auto &entry : rendered)
    {
        out.push_back(' ');
        if (entry.first.empty())
        {
            out.append("xmlns=\"");
        }
        else
        {
            out.append("xmlns:");
            out.append(entry.first);
            out.append("=\"");
        }
        appendC14nAttributeValue(out, entry.second);
        out.push_back('"');
    }
    for (const auto &attr : attributes)
    {
        out.push_back(' ');
        out.append(attr.qualifiedName);
        out.append("=\"");
        appendC14nAttributeValue(out, *attr.value);
        out.push_back('"');
    }
    out.push_back('>');
    appendC14nText(out, node.text);
    for (const XmlNode &child : node.children)
    {
        if (!canonicalizeNode(child, context, false, out))
            return false;
    }
    out.append("</");
    out.append(node.qualifiedName);
    out.push_back('>');
    return true;
}

bool isValidStdBase64(std::string_view text) noexcept
{
    if (text.empty() || text.size() % 4 == 1)
        return false;
    std::size_t padding = 0;
    for (std::size_t i = 0; i < text.size(); ++i)
    {
        const char ch = text[i];
        if (ch == '=')
        {
            ++padding;
            continue;
        }
        if (padding > 0)
            return false;
        const bool alnum = (ch >= 'A' && ch <= 'Z') ||
                           (ch >= 'a' && ch <= 'z') ||
                           (ch >= '0' && ch <= '9');
        if (!alnum && ch != '+' && ch != '/')
            return false;
    }
    return padding <= 2;
}

int64_t clampSkew(int64_t skew) noexcept
{
    if (skew < 0)
        return 0;
    if (skew > 3600)
        return 3600;
    return skew;
}

bool checkWindow(std::optional<int64_t> notBefore,
                 std::optional<int64_t> notOnOrAfter,
                 int64_t now,
                 int64_t skew,
                 std::string &errorOut)
{
    if (notBefore && now + skew < *notBefore)
    {
        errorOut = "assertion is not yet valid";
        return false;
    }
    if (notOnOrAfter && now - skew >= *notOnOrAfter)
    {
        errorOut = "assertion has expired";
        return false;
    }
    return true;
}

std::optional<int64_t> parseWindowAttribute(const XmlNode &node,
                                            std::string_view name,
                                            bool &malformedOut) noexcept
{
    malformedOut = false;
    const std::string *value = node.findAttribute(name);
    if (value == nullptr)
        return std::nullopt;
    auto parsed = parseSamlDateTime(*value);
    if (!parsed)
        malformedOut = true;
    return parsed;
}

void appendEscaped(std::string &out, std::string_view value, bool attribute)
{
    for (const char ch : value)
    {
        switch (ch)
        {
            case '&':
                out.append("&amp;");
                break;
            case '<':
                out.append("&lt;");
                break;
            case '>':
                out.append("&gt;");
                break;
            case '"':
                out.append(attribute ? "&quot;" : "\"");
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
}

bool isAbsoluteServiceUrl(std::string_view url) noexcept
{
    return url.size() > 8 &&
           (url.compare(0, 7, "http://") == 0 ||
            url.compare(0, 8, "https://") == 0);
}

std::string hexEncode(std::string_view bytes)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const char ch : bytes)
    {
        const unsigned char byte = static_cast<unsigned char>(ch);
        out.push_back(kHex[(byte >> 4) & 0xf]);
        out.push_back(kHex[byte & 0xf]);
    }
    return out;
}

std::optional<std::string> rawDeflate(std::string_view data)
{
    if (data.size() >
        static_cast<std::size_t>((std::numeric_limits<uInt>::max)()))
        return std::nullopt;
    z_stream stream{};
    if (deflateInit2(&stream,
                     Z_DEFAULT_COMPRESSION,
                     Z_DEFLATED,
                     -15,
                     8,
                     Z_DEFAULT_STRATEGY) != Z_OK)
        return std::nullopt;
    const uLong bound = deflateBound(&stream, static_cast<uLong>(data.size()));
    std::string out(static_cast<std::size_t>(bound), '\0');
    stream.next_in = reinterpret_cast<Bytef *>(
        const_cast<char *>(data.data()));
    stream.avail_in = static_cast<uInt>(data.size());
    stream.next_out = reinterpret_cast<Bytef *>(out.data());
    stream.avail_out = static_cast<uInt>(bound);
    const int ret = deflate(&stream, Z_FINISH);
    const std::size_t produced = static_cast<std::size_t>(stream.total_out);
    deflateEnd(&stream);
    if (ret != Z_STREAM_END)
        return std::nullopt;
    out.resize(produced);
    return out;
}

SamlAssertionResult failedResult(std::string error)
{
    SamlAssertionResult result;
    result.error = std::move(error);
    return result;
}

int findByIdRec(XmlNode &node,
                const NsContext &parentContext,
                const std::string &id,
                XmlNode *&target,
                NsContext &targetParentContext)
{
    int count = 0;
    const std::string *idAttr = node.findAttribute("ID");
    if (idAttr != nullptr && *idAttr == id)
    {
        target = &node;
        targetParentContext = parentContext;
        ++count;
    }
    const NsContext context = nsContextWith(parentContext, node);
    for (auto &child : node.children)
    {
        count += findByIdRec(child, context, id, target, targetParentContext);
        if (count > 1)
            break;
    }
    return count;
}

int findSignedInfoRec(XmlNode &node,
                      const NsContext &parentContext,
                      XmlNode *&target,
                      NsContext &targetParentContext)
{
    int count = 0;
    if (node.localName == "SignedInfo")
    {
        target = &node;
        targetParentContext = parentContext;
        ++count;
    }
    const NsContext context = nsContextWith(parentContext, node);
    for (auto &child : node.children)
    {
        count += findSignedInfoRec(child,
                                   context,
                                   target,
                                   targetParentContext);
        if (count > 1)
            break;
    }
    return count;
}

std::optional<std::string> decodeStdBase64(std::string_view input)
{
    if (!isValidStdBase64(input))
        return std::nullopt;
    auto valueOf = [](char ch) -> int {
        if (ch >= 'A' && ch <= 'Z')
            return ch - 'A';
        if (ch >= 'a' && ch <= 'z')
            return ch - 'a' + 26;
        if (ch >= '0' && ch <= '9')
            return ch - '0' + 52;
        if (ch == '+')
            return 62;
        if (ch == '/')
            return 63;
        return -1;
    };
    std::string out;
    out.reserve((input.size() / 4) * 3 + 3);
    std::size_t pos = 0;
    while (pos + 4 <= input.size())
    {
        const int v0 = valueOf(input[pos]);
        const int v1 = valueOf(input[pos + 1]);
        const char c2 = input[pos + 2];
        const char c3 = input[pos + 3];
        const int v2 = c2 == '=' ? 0 : valueOf(c2);
        const int v3 = c3 == '=' ? 0 : valueOf(c3);
        if (v0 < 0 || v1 < 0 || v2 < 0 || v3 < 0)
            return std::nullopt;
        out.push_back(
            static_cast<char>((v0 << 2) | (v1 >> 4)));
        if (c2 != '=')
        {
            out.push_back(
                static_cast<char>(((v1 & 0xf) << 4) | (v2 >> 2)));
        }
        if (c3 != '=')
        {
            out.push_back(
                static_cast<char>(((v2 & 0x3) << 6) | v3));
        }
        pos += 4;
    }
    if (pos < input.size())
    {
        const std::size_t remaining = input.size() - pos;
        if (remaining != 2 && remaining != 3)
            return std::nullopt;
        const int v0 = valueOf(input[pos]);
        const int v1 = valueOf(input[pos + 1]);
        if (v0 < 0 || v1 < 0)
            return std::nullopt;
        out.push_back(static_cast<char>((v0 << 2) | (v1 >> 4)));
        if (remaining == 3)
        {
            const int v2 = valueOf(input[pos + 2]);
            if (v2 < 0)
                return std::nullopt;
            out.push_back(
                static_cast<char>(((v1 & 0xf) << 4) | (v2 >> 2)));
        }
    }
    return out;
}

std::optional<std::string> digestWith(const EVP_MD *md, std::string_view data)
{
    EvpMdCtxPtr ctx(EVP_MD_CTX_new());
    if (!ctx)
        return std::nullopt;
    if (EVP_DigestInit_ex(ctx.get(), md, nullptr) != 1)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    if (!data.empty() &&
        EVP_DigestUpdate(ctx.get(), data.data(), data.size()) != 1)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    unsigned char digest[EVP_MAX_MD_SIZE] = {};
    unsigned int digestLength = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest, &digestLength) != 1)
    {
        ERR_clear_error();
        return std::nullopt;
    }
    return std::string(reinterpret_cast<const char *>(digest),
                       digestLength);
}

const EVP_MD *digestMdForUri(std::string_view uri) noexcept
{
    if (uri == "http://www.w3.org/2001/04/xmlenc#sha256")
        return EVP_sha256();
    if (uri == "http://www.w3.org/2001/04/xmlenc#sha384")
        return EVP_sha384();
    if (uri == "http://www.w3.org/2001/04/xmlenc#sha512")
        return EVP_sha512();
    return nullptr;
}

bool signaturePlanForUri(std::string_view uri,
                         bool &isRsa,
                         const EVP_MD *&md) noexcept
{
    if (uri == "http://www.w3.org/2001/04/xmldsig-more#rsa-sha256")
    {
        isRsa = true;
        md = EVP_sha256();
        return true;
    }
    if (uri == "http://www.w3.org/2001/04/xmldsig-more#rsa-sha384")
    {
        isRsa = true;
        md = EVP_sha384();
        return true;
    }
    if (uri == "http://www.w3.org/2001/04/xmldsig-more#rsa-sha512")
    {
        isRsa = true;
        md = EVP_sha512();
        return true;
    }
    if (uri == "http://www.w3.org/2001/04/xmldsig-more#ecdsa-sha256")
    {
        isRsa = false;
        md = EVP_sha256();
        return true;
    }
    if (uri == "http://www.w3.org/2001/04/xmldsig-more#ecdsa-sha384")
    {
        isRsa = false;
        md = EVP_sha384();
        return true;
    }
    if (uri == "http://www.w3.org/2001/04/xmldsig-more#ecdsa-sha512")
    {
        isRsa = false;
        md = EVP_sha512();
        return true;
    }
    return false;
}

bool ecGroupMatchesDigest(const EVP_PKEY *pkey,
                          const EVP_MD *md,
                          std::size_t &componentSize)
{
    const char *expectedGroup = nullptr;
    int expectedBits = 0;
    if (md == EVP_sha256())
    {
        expectedGroup = "P-256";
        expectedBits = 256;
        componentSize = 32;
    }
    else if (md == EVP_sha384())
    {
        expectedGroup = "P-384";
        expectedBits = 384;
        componentSize = 48;
    }
    else if (md == EVP_sha512())
    {
        expectedGroup = "P-521";
        expectedBits = 521;
        componentSize = 66;
    }
    else
    {
        return false;
    }
#if OPENSSL_VERSION_MAJOR >= 3
    char groupName[64] = {};
    std::size_t groupLength = 0;
    if (EVP_PKEY_get_group_name(pkey,
                                groupName,
                                sizeof(groupName),
                                &groupLength) != 1)
    {
        ERR_clear_error();
        return false;
    }
    const std::string_view group(groupName, groupLength);
    if (expectedBits == 256 &&
        (group == "P-256" || group == "prime256v1"))
        return true;
    return group == expectedGroup;
#else
    return EVP_PKEY_bits(pkey) == expectedBits;
#endif
}

bool verifyPinnedSignature(const std::shared_ptr<EVP_PKEY> &pinnedKey,
                           const SamlSignatureContext &context)
{
    try
    {
        if (context.documentXml.empty() ||
            context.documentXml.size() > kMaxAssertionBytes ||
            context.signedInfoXml.empty() ||
            context.digestValueBase64.empty() ||
            context.signatureValueBase64.empty() ||
            context.canonicalizationMethod != kInclusiveC14nTransform)
            return false;
        if (context.transforms.size() != 2 ||
            context.transforms[0] != kEnvelopedSignatureTransform ||
            context.transforms[1] != kInclusiveC14nTransform)
            return false;
        if (context.referenceUri.size() < 2 ||
            context.referenceUri[0] != '#')
            return false;
        const EVP_MD *digestMd = digestMdForUri(context.digestMethod);
        if (digestMd == nullptr)
            return false;
        bool signatureIsRsa = false;
        const EVP_MD *signatureMd = nullptr;
        if (!signaturePlanForUri(context.signatureMethod,
                                 signatureIsRsa,
                                 signatureMd))
            return false;
        if (!isValidStdBase64(context.digestValueBase64) ||
            !isValidStdBase64(context.signatureValueBase64))
            return false;

        XmlParser parser(context.documentXml);
        XmlNode root;
        if (!parser.parseDocument(root))
            return false;
        XmlNode *target = nullptr;
        NsContext targetParentContext;
        const std::string targetId(context.referenceUri.substr(1));
        if (findByIdRec(root,
                        NsContext{},
                        targetId,
                        target,
                        targetParentContext) != 1 ||
            target == nullptr)
            return false;
        XmlNode *signedInfoNode = nullptr;
        NsContext signedInfoParentContext;
        if (findSignedInfoRec(root,
                              NsContext{},
                              signedInfoNode,
                              signedInfoParentContext) != 1 ||
            signedInfoNode == nullptr)
            return false;
        std::string canonicalSignedInfo;
        if (!canonicalizeNode(*signedInfoNode,
                              signedInfoParentContext,
                              true,
                              canonicalSignedInfo))
            return false;

        std::size_t signatureIndex = 0;
        std::size_t signatureCount = 0;
        for (std::size_t i = 0; i < target->children.size(); ++i)
        {
            if (target->children[i].localName == "Signature")
            {
                signatureIndex = i;
                ++signatureCount;
            }
        }
        if (signatureCount != 1)
            return false;
        target->children.erase(
            target->children.begin() +
            static_cast<std::ptrdiff_t>(signatureIndex));

        std::string canonicalTarget;
        if (!canonicalizeNode(*target,
                              targetParentContext,
                              true,
                              canonicalTarget))
            return false;
        const auto computedDigest = digestWith(digestMd, canonicalTarget);
        if (!computedDigest)
            return false;
        const std::string computedB64 = drogon::utils::base64Encode(
            reinterpret_cast<const unsigned char *>(computedDigest->data()),
            computedDigest->size(),
            false,
            true);
        if (!constantTimeEqual(computedB64, context.digestValueBase64))
            return false;

        const auto signatureBytes =
            decodeStdBase64(context.signatureValueBase64);
        if (!signatureBytes)
            return false;

        EvpPkeySharedPtr pkey = pinnedKey;
        if (!pkey)
            return false;
        const int baseId = EVP_PKEY_base_id(pkey.get());
        std::string derSignature;
        const unsigned char *signatureData =
            reinterpret_cast<const unsigned char *>(signatureBytes->data());
        std::size_t signatureLength = signatureBytes->size();
        if (signatureIsRsa)
        {
            if (baseId != EVP_PKEY_RSA ||
                EVP_PKEY_bits(pkey.get()) < 2048)
                return false;
        }
        else
        {
            if (baseId != EVP_PKEY_EC)
                return false;
            std::size_t componentSize = 0;
            if (!ecGroupMatchesDigest(pkey.get(),
                                      signatureMd,
                                      componentSize))
                return false;
            if (signatureBytes->size() != 2 * componentSize)
                return false;
            BnPtr r(BN_bin2bn(signatureData,
                              static_cast<int>(componentSize),
                              nullptr));
            BnPtr s(BN_bin2bn(signatureData + componentSize,
                              static_cast<int>(componentSize),
                              nullptr));
            EcdsaSigPtr ecdsaSig(ECDSA_SIG_new());
            if (!r || !s || !ecdsaSig ||
                ECDSA_SIG_set0(ecdsaSig.get(), r.release(), s.release()) !=
                    1)
            {
                ERR_clear_error();
                return false;
            }
            const int derLength = i2d_ECDSA_SIG(ecdsaSig.get(), nullptr);
            if (derLength <= 0)
            {
                ERR_clear_error();
                return false;
            }
            derSignature.resize(static_cast<std::size_t>(derLength));
            unsigned char *derPtr =
                reinterpret_cast<unsigned char *>(derSignature.data());
            if (i2d_ECDSA_SIG(ecdsaSig.get(), &derPtr) != derLength)
            {
                ERR_clear_error();
                return false;
            }
            signatureData =
                reinterpret_cast<const unsigned char *>(derSignature.data());
            signatureLength = derSignature.size();
        }

        EvpMdCtxPtr verifyCtx(EVP_MD_CTX_new());
        if (!verifyCtx)
            return false;
        EVP_PKEY_CTX *pctx = nullptr;
        if (EVP_DigestVerifyInit(verifyCtx.get(),
                                 &pctx,
                                 signatureMd,
                                 nullptr,
                                 pkey.get()) != 1)
        {
            ERR_clear_error();
            return false;
        }
        if (signatureIsRsa && pctx != nullptr)
        {
            (void)EVP_PKEY_CTX_set_rsa_padding(pctx, RSA_PKCS1_PADDING);
            (void)EVP_PKEY_CTX_set_signature_md(pctx, signatureMd);
        }
        if (EVP_DigestVerifyUpdate(verifyCtx.get(),
                                   canonicalSignedInfo.data(),
                                   canonicalSignedInfo.size()) != 1)
        {
            ERR_clear_error();
            return false;
        }
        const int rc = EVP_DigestVerifyFinal(verifyCtx.get(),
                                             signatureData,
                                             signatureLength);
        if (rc != 1)
            ERR_clear_error();
        return rc == 1;
    }
    catch (...)
    {
        return false;
    }
}

}

std::optional<SamlSignatureVerifier> makePinnedSamlSignatureVerifier(
    std::string_view pinnedPublicKeyPem)
{
    if (pinnedPublicKeyPem.empty() ||
        pinnedPublicKeyPem.size() > 1024 * 1024)
        return std::nullopt;
    BioPtr bio(BIO_new_mem_buf(pinnedPublicKeyPem.data(),
                               static_cast<int>(pinnedPublicKeyPem.size())));
    if (!bio)
        return std::nullopt;
    EvpPkeyPtr probe(PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr,
                                          nullptr));
    ERR_clear_error();
    if (!probe)
        return std::nullopt;
    EvpPkeySharedPtr pinnedKey(probe.release(), EvpPkeyDeleter{});
    return SamlSignatureVerifier{
        [pinnedKey](const SamlSignatureContext &context) {
            return verifyPinnedSignature(pinnedKey, context);
        }};
}

std::optional<int64_t> parseSamlDateTime(std::string_view value) noexcept
{
    try
    {
        if (value.size() < 20 || value[4] != '-' || value[7] != '-' ||
            value[10] != 'T' || value[13] != ':' || value[16] != ':')
            return std::nullopt;
        const auto year = parseFixedDigits(value, 0, 4);
        const auto month = parseFixedDigits(value, 5, 2);
        const auto day = parseFixedDigits(value, 8, 2);
        const auto hour = parseFixedDigits(value, 11, 2);
        const auto minute = parseFixedDigits(value, 14, 2);
        const auto second = parseFixedDigits(value, 17, 2);
        if (!year || !month || !day || !hour || !minute || !second)
            return std::nullopt;
        if (*year < 1 || *month < 1 || *month > 12)
            return std::nullopt;
        const unsigned maxDay =
            daysInMonth(*year, static_cast<unsigned>(*month));
        if (*day < 1 || static_cast<unsigned>(*day) > maxDay)
            return std::nullopt;
        if (*hour > 23 || *minute > 59 || *second > 59)
            return std::nullopt;
        std::size_t pos = 19;
        if (pos < value.size() && value[pos] == '.')
        {
            ++pos;
            const std::size_t fractionBegin = pos;
            while (pos < value.size() && value[pos] >= '0' &&
                   value[pos] <= '9')
                ++pos;
            if (pos == fractionBegin)
                return std::nullopt;
        }
        if (pos >= value.size())
            return std::nullopt;
        int64_t offsetSeconds = 0;
        if (value[pos] == 'Z')
        {
            if (pos + 1 != value.size())
                return std::nullopt;
        }
        else if (value[pos] == '+' || value[pos] == '-')
        {
            if (pos + 6 != value.size() || value[pos + 3] != ':')
                return std::nullopt;
            const auto offsetHour = parseFixedDigits(value, pos + 1, 2);
            const auto offsetMinute = parseFixedDigits(value, pos + 4, 2);
            if (!offsetHour || !offsetMinute)
                return std::nullopt;
            if (*offsetHour > 14 || *offsetMinute > 59 ||
                (*offsetHour == 14 && *offsetMinute != 0))
                return std::nullopt;
            offsetSeconds =
                static_cast<int64_t>(*offsetHour) * 3600 +
                static_cast<int64_t>(*offsetMinute) * 60;
            if (value[pos] == '-')
                offsetSeconds = -offsetSeconds;
        }
        else
        {
            return std::nullopt;
        }
        const int64_t days = daysFromCivil(
            *year, static_cast<unsigned>(*month),
            static_cast<unsigned>(*day));
        return days * 86400 + static_cast<int64_t>(*hour) * 3600 +
               static_cast<int64_t>(*minute) * 60 + *second -
               offsetSeconds;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

std::string formatSamlDateTime(int64_t unixSeconds) noexcept
{
    try
    {
        const int64_t days = floorDiv86400(unixSeconds);
        const int64_t secsOfDay = unixSeconds - days * 86400;
        const CivilDate date = civilFromDays(days);
        if (date.year < 0 || date.year > 9999)
            return std::string();
        char buffer[32];
        const int written = std::snprintf(
            buffer,
            sizeof(buffer),
            "%04lld-%02u-%02uT%02lld:%02lld:%02lldZ",
            static_cast<long long>(date.year),
            date.month,
            date.day,
            static_cast<long long>(secsOfDay / 3600),
            static_cast<long long>((secsOfDay % 3600) / 60),
            static_cast<long long>(secsOfDay % 60));
        if (written <= 0)
            return std::string();
        return std::string(buffer, static_cast<std::size_t>(written));
    }
    catch (...)
    {
        return std::string();
    }
}

std::optional<std::string> buildSamlAuthnRequestXml(
    const SamlSpConfig &config) noexcept
{
    try
    {
        if (config.entityId.empty() ||
            !isAbsoluteServiceUrl(config.assertionConsumerServiceUrl) ||
            !isAbsoluteServiceUrl(config.identityProviderSsoUrl))
            return std::nullopt;
        const std::string randomId =
            "_" + hexEncode(secureRandomBytesString(20));
        const int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
                                std::chrono::system_clock::now()
                                    .time_since_epoch())
                                .count();
        const std::string instant = formatSamlDateTime(now);
        if (instant.empty())
            return std::nullopt;
        std::string xml;
        xml.append("<samlp:AuthnRequest");
        xml.append(" xmlns:samlp=\"urn:oasis:names:tc:SAML:2.0:protocol\"");
        xml.append(" xmlns:saml=\"urn:oasis:names:tc:SAML:2.0:assertion\"");
        xml.append(" ID=\"");
        xml.append(randomId);
        xml.append("\" Version=\"2.0\" IssueInstant=\"");
        xml.append(instant);
        xml.append("\" Destination=\"");
        appendEscaped(xml, config.identityProviderSsoUrl, true);
        xml.append("\" ProtocolBinding=");
        xml.append("\"urn:oasis:names:tc:SAML:2.0:bindings:HTTP-POST\"");
        xml.append(" AssertionConsumerServiceURL=\"");
        appendEscaped(xml, config.assertionConsumerServiceUrl, true);
        xml.push_back('"');
        if (config.forceAuthn)
            xml.append(" ForceAuthn=\"true\"");
        if (config.isPassive)
            xml.append(" IsPassive=\"true\"");
        if (config.attributeConsumingServiceIndex)
        {
            xml.append(" AttributeConsumingServiceIndex=\"");
            xml.append(std::to_string(
                *config.attributeConsumingServiceIndex));
            xml.push_back('"');
        }
        xml.append("><saml:Issuer>");
        appendEscaped(xml, config.entityId, false);
        xml.append("</saml:Issuer>");
        if (!config.nameIdFormat.empty())
        {
            xml.append("<samlp:NameIDPolicy Format=\"");
            appendEscaped(xml, config.nameIdFormat, true);
            xml.append("\" AllowCreate=\"true\"/>");
        }
        xml.append("</samlp:AuthnRequest>");
        return xml;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

std::optional<std::string> buildSamlRedirectUrl(
    const SamlSpConfig &config, std::string_view relayState) noexcept
{
    try
    {
        const auto xml = buildSamlAuthnRequestXml(config);
        if (!xml)
            return std::nullopt;
        const auto deflated = rawDeflate(*xml);
        if (!deflated)
            return std::nullopt;
        const std::string encoded = drogon::utils::base64Encode(
            reinterpret_cast<const unsigned char *>(deflated->data()),
            deflated->size(),
            false,
            true);
        std::string url = config.identityProviderSsoUrl;
        url.push_back(
            url.find('?') == std::string::npos ? '?' : '&');
        url.append("SAMLRequest=");
        url.append(drogon::utils::urlEncodeComponent(encoded));
        if (!relayState.empty())
        {
            url.append("&RelayState=");
            url.append(drogon::utils::urlEncodeComponent(
                std::string(relayState)));
        }
        return url;
    }
    catch (...)
    {
        return std::nullopt;
    }
}

SamlAssertionResult consumeSamlAssertion(
    std::string_view xml, const SamlExpected &expected) noexcept
{
    try
    {
        if (xml.empty() || xml.size() > kMaxAssertionBytes)
            return failedResult("assertion size is out of bounds");
        XmlParser parser(xml);
        XmlNode root;
        if (!parser.parseDocument(root))
            return failedResult(parser.error());
        const bool rootIsResponse = root.localName == "Response";
        std::vector<const XmlNode *> assertions;
        collectByLocal(root, "Assertion", assertions);
        if (assertions.size() != 1)
            return failedResult("expected exactly one Assertion element");
        const XmlNode *assertion = assertions.front();
        if (!rootIsResponse && assertion != &root)
        {
            return failedResult(
                "document root is neither Response nor Assertion");
        }
        SamlAssertionResult result;
        if (const std::string *version = assertion->findAttribute("Version"))
        {
            if (*version != "2.0")
                return failedResult("unsupported assertion version");
        }
        if (rootIsResponse)
        {
            if (const std::string *version =
                    root.findAttribute("Version"))
            {
                if (*version != "2.0")
                    return failedResult("unsupported response version");
            }
            const XmlNode *status = firstDirectChild(root, "Status");
            const XmlNode *statusCode =
                status == nullptr ? nullptr
                                  : firstDirectChild(*status, "StatusCode");
            const std::string *statusValue =
                statusCode == nullptr
                    ? nullptr
                    : statusCode->findAttribute("Value");
            if (statusValue == nullptr || *statusValue != kSuccessStatus)
                return failedResult("response status is not success");
        }
        result.assertionId = assertion->attributeOrEmpty("ID");
        if (result.assertionId.empty())
            return failedResult("assertion ID is missing");
        const XmlNode *issuerNode = firstDirectChild(*assertion, "Issuer");
        if (issuerNode == nullptr)
            return failedResult("assertion Issuer is missing");
        bool textOk = false;
        result.issuer = trimmedDescendantText(*issuerNode, textOk);
        if (!textOk || result.issuer.empty())
            return failedResult("assertion Issuer is malformed");
        if (!expected.issuer.empty() && result.issuer != expected.issuer)
            return failedResult("issuer mismatch");
        const int64_t now = expected.nowUnixSeconds.value_or(
            std::chrono::duration_cast<std::chrono::seconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count());
        const int64_t skew = clampSkew(expected.clockSkewSeconds);
        const XmlNode *conditions =
            firstDirectChild(*assertion, "Conditions");
        if (conditions == nullptr)
        {
            if (expected.requireConditions)
                return failedResult("assertion Conditions are missing");
        }
        else
        {
            result.hasConditions = true;
            bool malformed = false;
            const auto notBefore =
                parseWindowAttribute(*conditions, "NotBefore", malformed);
            if (malformed)
                return failedResult("Conditions NotBefore is malformed");
            const auto notOnOrAfter = parseWindowAttribute(
                *conditions, "NotOnOrAfter", malformed);
            if (malformed)
                return failedResult("Conditions NotOnOrAfter is malformed");
            if (notBefore)
                result.notBefore = *notBefore;
            if (notOnOrAfter)
                result.notOnOrAfter = *notOnOrAfter;
            if (expected.requireConditions && !notBefore && !notOnOrAfter)
                return failedResult("Conditions has no validity window");
            if (!expected.audience.empty())
            {
                bool audienceOk = false;
                for (const XmlNode &child : conditions->children)
                {
                    if (child.localName != "AudienceRestriction")
                        continue;
                    for (const XmlNode &audienceNode : child.children)
                    {
                        if (audienceNode.localName != "Audience")
                            continue;
                        bool audienceTextOk = false;
                        const std::string text = trimmedDescendantText(
                            audienceNode, audienceTextOk);
                        if (audienceTextOk && text == expected.audience)
                            audienceOk = true;
                    }
                }
                if (!audienceOk)
                    return failedResult("audience mismatch");
            }
            std::string windowError;
            if (!checkWindow(notBefore, notOnOrAfter, now, skew, windowError))
                return failedResult(windowError);
        }
        const XmlNode *subject = firstDirectChild(*assertion, "Subject");
        if (subject == nullptr)
            return failedResult("assertion Subject is missing");
        const XmlNode *nameId = firstDirectChild(*subject, "NameID");
        if (nameId == nullptr)
            return failedResult("subject NameID is missing");
        result.subjectNameId = trimmedDescendantText(*nameId, textOk);
        if (!textOk || result.subjectNameId.empty())
            return failedResult("subject NameID is malformed");
        result.nameIdFormat = nameId->attributeOrEmpty("Format");
        const XmlNode *confirmation =
            firstDirectChild(*subject, "SubjectConfirmation");
        const XmlNode *confirmationData = nullptr;
        if (confirmation != nullptr)
        {
            const std::string method =
                confirmation->attributeOrEmpty("Method");
            if (!method.empty() && method != kBearerMethod)
                return failedResult("unsupported subject confirmation");
            confirmationData =
                firstDirectChild(*confirmation, "SubjectConfirmationData");
        }
        std::string confirmationInResponseTo;
        std::string confirmationRecipient;
        if (confirmationData != nullptr)
        {
            bool malformed = false;
            const auto notBefore = parseWindowAttribute(
                *confirmationData, "NotBefore", malformed);
            if (malformed)
                return failedResult("confirmation NotBefore is malformed");
            const auto notOnOrAfter = parseWindowAttribute(
                *confirmationData, "NotOnOrAfter", malformed);
            if (malformed)
                return failedResult(
                    "confirmation NotOnOrAfter is malformed");
            std::string windowError;
            if (!checkWindow(notBefore, notOnOrAfter, now, skew, windowError))
                return failedResult(windowError);
            confirmationInResponseTo =
                confirmationData->attributeOrEmpty("InResponseTo");
            confirmationRecipient =
                confirmationData->attributeOrEmpty("Recipient");
        }
        if (!expected.expectedInResponseTo.empty())
        {
            if (rootIsResponse)
            {
                const std::string responseInResponseTo =
                    root.attributeOrEmpty("InResponseTo");
                if (!responseInResponseTo.empty() &&
                    responseInResponseTo != expected.expectedInResponseTo)
                    return failedResult("response InResponseTo mismatch");
            }
            if (confirmationInResponseTo != expected.expectedInResponseTo)
                return failedResult("confirmation InResponseTo mismatch");
        }
        if (!expected.recipient.empty() &&
            confirmationRecipient != expected.recipient)
            return failedResult("confirmation Recipient mismatch");
        if (const XmlNode *authnStatement =
                firstDirectChild(*assertion, "AuthnStatement"))
            result.sessionIndex =
                authnStatement->attributeOrEmpty("SessionIndex");
        if (const XmlNode *statement =
                firstDirectChild(*assertion, "AttributeStatement"))
        {
            for (const XmlNode &attribute : statement->children)
            {
                if (attribute.localName != "Attribute")
                    continue;
                std::string name = attribute.attributeOrEmpty("Name");
                if (name.empty())
                    name = attribute.attributeOrEmpty("FriendlyName");
                if (name.empty())
                    continue;
                if (result.attributes.size() > kMaxAttributeNames &&
                    result.attributes.find(name) ==
                        result.attributes.end())
                    return failedResult("attribute count is too large");
                auto &values = result.attributes[name];
                for (const XmlNode &valueNode : attribute.children)
                {
                    if (valueNode.localName != "AttributeValue")
                        continue;
                    if (values.size() >= kMaxAttributeValuesPerName)
                        return failedResult(
                            "attribute value count is too large");
                    bool valueOk = false;
                    values.push_back(
                        trimmedDescendantText(valueNode, valueOk));
                    if (!valueOk)
                        return failedResult("attribute value is too large");
                }
            }
        }
        const XmlNode *signatureNode =
            firstDirectChild(*assertion, "Signature");
        bool assertionLevel = signatureNode != nullptr;
        if (signatureNode == nullptr && rootIsResponse)
            signatureNode = firstDirectChild(root, "Signature");
        if (signatureNode == nullptr)
        {
            if (expected.requireSignature)
                return failedResult("assertion signature is missing");
        }
        else
        {
            result.signaturePresent = true;
            const XmlNode *signedInfo =
                firstDirectChild(*signatureNode, "SignedInfo");
            const XmlNode *signatureValueNode =
                firstDirectChild(*signatureNode, "SignatureValue");
            if (signedInfo == nullptr || signatureValueNode == nullptr)
                return failedResult("signature structure is malformed");
            bool signatureTextOk = false;
            std::string signatureText =
                trimmedDescendantText(*signatureValueNode, signatureTextOk);
            std::string cleaned;
            cleaned.reserve(signatureText.size());
            for (const char ch : signatureText)
            {
                if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r')
                    cleaned.push_back(ch);
            }
            if (!signatureTextOk || cleaned.empty() ||
                cleaned.size() > kMaxSignatureTextLength ||
                !isValidStdBase64(cleaned))
                return failedResult("signature value is malformed");
            const XmlNode *signatureMethodNode =
                firstDirectChild(*signedInfo, "SignatureMethod");
            const XmlNode *referenceNode =
                firstDirectChild(*signedInfo, "Reference");
            if (signatureMethodNode == nullptr || referenceNode == nullptr)
                return failedResult("signature structure is malformed");
            const std::string signatureMethod =
                signatureMethodNode->attributeOrEmpty("Algorithm");
            const std::string referenceUri =
                referenceNode->attributeOrEmpty("URI");
            const std::string expectedReference =
                "#" + (assertionLevel ? result.assertionId
                                      : root.attributeOrEmpty("ID"));
            if (expectedReference == "#" ||
                referenceUri != expectedReference)
                return failedResult("signature reference does not match");
            const XmlNode *digestMethodNode =
                firstDirectChild(*referenceNode, "DigestMethod");
            if (digestMethodNode == nullptr)
                return failedResult("signature structure is malformed");
            const std::string digestMethod =
                digestMethodNode->attributeOrEmpty("Algorithm");
            std::vector<std::string> transforms;
            if (const XmlNode *transformsNode =
                    firstDirectChild(*referenceNode, "Transforms"))
            {
                for (const XmlNode &transform : transformsNode->children)
                {
                    if (transform.localName == "Transform")
                        transforms.push_back(
                            transform.attributeOrEmpty("Algorithm"));
                }
            }
            if (expected.requireSignature)
            {
                static const std::set<std::string> kDigestMethods = {
                    "http://www.w3.org/2001/04/xmlenc#sha256",
                    "http://www.w3.org/2001/04/xmlenc#sha384",
                    "http://www.w3.org/2001/04/xmlenc#sha512"};
                static const std::set<std::string> kSignatureMethods = {
                    "http://www.w3.org/2001/04/xmldsig-more#rsa-sha256",
                    "http://www.w3.org/2001/04/xmldsig-more#rsa-sha384",
                    "http://www.w3.org/2001/04/xmldsig-more#rsa-sha512",
                    "http://www.w3.org/2001/04/xmldsig-more#ecdsa-sha256",
                    "http://www.w3.org/2001/04/xmldsig-more#ecdsa-sha384",
                    "http://www.w3.org/2001/04/xmldsig-more#ecdsa-sha512"};
                if (kDigestMethods.find(digestMethod) ==
                        kDigestMethods.end() ||
                    kSignatureMethods.find(signatureMethod) ==
                        kSignatureMethods.end())
                    return failedResult("signature method is not allowed");
                if (!expected.signatureVerifier)
                    return failedResult("signature verifier is not configured");
                SamlSignatureContext context;
                context.documentXml = std::string(xml);
                context.assertionXml = std::string(xml.substr(
                    assertion->startOffset,
                    assertion->endOffset - assertion->startOffset));
                context.referenceUri = referenceUri;
                context.transforms = std::move(transforms);
                context.digestMethod = digestMethod;
                context.signatureMethod = signatureMethod;
                context.signatureValueBase64 = cleaned;
                if (signedInfo->endOffset > signedInfo->startOffset &&
                    signedInfo->endOffset <= xml.size())
                {
                    context.signedInfoXml = std::string(xml.substr(
                        signedInfo->startOffset,
                        signedInfo->endOffset - signedInfo->startOffset));
                }
                if (const XmlNode *canonNode =
                        firstDirectChild(*signedInfo,
                                         "CanonicalizationMethod"))
                {
                    context.canonicalizationMethod =
                        canonNode->attributeOrEmpty("Algorithm");
                }
                if (const XmlNode *digestValueNode =
                        firstDirectChild(*referenceNode, "DigestValue"))
                {
                    bool digestTextOk = false;
                    const std::string digestText =
                        trimmedDescendantText(*digestValueNode, digestTextOk);
                    if (digestTextOk)
                    {
                        std::string cleanedDigest;
                        cleanedDigest.reserve(digestText.size());
                        for (const char ch : digestText)
                        {
                            if (ch != ' ' && ch != '\t' && ch != '\n' &&
                                ch != '\r')
                                cleanedDigest.push_back(ch);
                        }
                        context.digestValueBase64 = std::move(cleanedDigest);
                    }
                }
                if (!expected.signatureVerifier(context))
                    return failedResult("signature verification failed");
                result.signatureVerified = true;
            }
        }
        if (expected.assertionReplayCheck &&
            expected.assertionReplayCheck(result.assertionId))
            return failedResult("assertion was already consumed");
        result.ok = true;
        result.error.clear();
        return result;
    }
    catch (...)
    {
        return failedResult("assertion processing failed");
    }
}

}
}
