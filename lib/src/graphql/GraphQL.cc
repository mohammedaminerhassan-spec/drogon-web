#include <drogon/graphql/GraphQL.h>

#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <unordered_map>
#include <utility>
#include <variant>

namespace drogon
{
namespace graphql
{

namespace
{
struct ParseErrorInfo
{
    std::string message;
    std::size_t pos{0};
    bool present{false};
};

struct Token
{
    enum class Kind
    {
        End,
        Name,
        Int,
        Float,
        String,
        BlockString,
        LBrace,
        RBrace,
        LParen,
        RParen,
        LBracket,
        RBracket,
        Colon,
        Equals,
        Dollar,
        Bang,
        At,
        Ellipsis,
        Pipe,
        Amp
    };
    Kind kind{Kind::End};
    std::string_view text{};
    std::size_t pos{0};
};

bool isNameStart(char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}
bool isNameContinue(char c)
{
    return isNameStart(c) || (c >= '0' && c <= '9');
}
bool isDigit(char c)
{
    return c >= '0' && c <= '9';
}
bool isHexDigit(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}
int hexValue(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return 10 + (c - 'a');
    }
    return 10 + (c - 'A');
}

const char *describeTokenKind(Token::Kind kind)
{
    switch (kind)
    {
        case Token::Kind::End:
            return "end of document";
        case Token::Kind::Name:
            return "name";
        case Token::Kind::Int:
            return "integer";
        case Token::Kind::Float:
            return "float";
        case Token::Kind::String:
        case Token::Kind::BlockString:
            return "string";
        case Token::Kind::LBrace:
            return "'{'";
        case Token::Kind::RBrace:
            return "'}'";
        case Token::Kind::LParen:
            return "'('";
        case Token::Kind::RParen:
            return "')'";
        case Token::Kind::LBracket:
            return "'['";
        case Token::Kind::RBracket:
            return "']'";
        case Token::Kind::Colon:
            return "':'";
        case Token::Kind::Equals:
            return "'='";
        case Token::Kind::Dollar:
            return "'$'";
        case Token::Kind::Bang:
            return "'!'";
        case Token::Kind::At:
            return "'@'";
        case Token::Kind::Ellipsis:
            return "'...'";
        case Token::Kind::Pipe:
            return "'|'";
        case Token::Kind::Amp:
            return "'&'";
    }
    return "token";
}

class Lexer
{
  public:
    explicit Lexer(std::string_view source) : source_(source)
    {
    }

    bool hasError() const
    {
        return error_.present;
    }
    const ParseErrorInfo &errorInfo() const
    {
        return error_;
    }

    Token next()
    {
        Token token;
        if (error_.present)
        {
            token.kind = Token::Kind::End;
            token.pos = pos_;
            return token;
        }
        skipIgnored();
        token.pos = pos_;
        if (pos_ >= source_.size())
        {
            token.kind = Token::Kind::End;
            return token;
        }
        const char c = source_[pos_];
        switch (c)
        {
            case '{':
                ++pos_;
                token.kind = Token::Kind::LBrace;
                return token;
            case '}':
                ++pos_;
                token.kind = Token::Kind::RBrace;
                return token;
            case '(':
                ++pos_;
                token.kind = Token::Kind::LParen;
                return token;
            case ')':
                ++pos_;
                token.kind = Token::Kind::RParen;
                return token;
            case '[':
                ++pos_;
                token.kind = Token::Kind::LBracket;
                return token;
            case ']':
                ++pos_;
                token.kind = Token::Kind::RBracket;
                return token;
            case ':':
                ++pos_;
                token.kind = Token::Kind::Colon;
                return token;
            case '=':
                ++pos_;
                token.kind = Token::Kind::Equals;
                return token;
            case '$':
                ++pos_;
                token.kind = Token::Kind::Dollar;
                return token;
            case '!':
                ++pos_;
                token.kind = Token::Kind::Bang;
                return token;
            case '@':
                ++pos_;
                token.kind = Token::Kind::At;
                return token;
            case '|':
                ++pos_;
                token.kind = Token::Kind::Pipe;
                return token;
            case '&':
                ++pos_;
                token.kind = Token::Kind::Amp;
                return token;
            case '.':
                if (pos_ + 2 < source_.size() && source_[pos_ + 1] == '.' &&
                    source_[pos_ + 2] == '.')
                {
                    pos_ += 3;
                    token.kind = Token::Kind::Ellipsis;
                    return token;
                }
                setError("Unexpected character '.' (expected '...')", pos_);
                token.kind = Token::Kind::End;
                return token;
            case '"':
                return lexString(token);
            default:
                break;
        }
        if (isNameStart(c))
        {
            const std::size_t start = pos_;
            while (pos_ < source_.size() && isNameContinue(source_[pos_]))
            {
                ++pos_;
            }
            token.kind = Token::Kind::Name;
            token.text = source_.substr(start, pos_ - start);
            return token;
        }
        if (isDigit(c) || c == '-')
        {
            return lexNumber(token);
        }
        {
            std::string message = "Unexpected character";
            const auto byte = static_cast<unsigned char>(c);
            if (byte >= 0x20 && byte < 0x7f)
            {
                message += " '";
                message += c;
                message += "'";
            }
            setError(message, pos_);
        }
        token.kind = Token::Kind::End;
        return token;
    }

  private:
    void setError(const std::string &message, std::size_t at)
    {
        if (!error_.present)
        {
            error_.message = message;
            error_.pos = at;
            error_.present = true;
        }
    }
    void setError(const char *message, std::size_t at)
    {
        if (!error_.present)
        {
            error_.message = message;
            error_.pos = at;
            error_.present = true;
        }
    }

    unsigned char byteAt(std::size_t index) const
    {
        return index < source_.size()
                   ? static_cast<unsigned char>(source_[index])
                   : 0;
    }

    void skipIgnored()
    {
        while (pos_ < source_.size())
        {
            const char c = source_[pos_];
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',')
            {
                ++pos_;
                continue;
            }
            if (byteAt(pos_) == 0xEF && byteAt(pos_ + 1) == 0xBB &&
                byteAt(pos_ + 2) == 0xBF)
            {
                pos_ += 3;
                continue;
            }
            if (c == '#')
            {
                while (pos_ < source_.size() && source_[pos_] != '\n' &&
                       source_[pos_] != '\r')
                {
                    ++pos_;
                }
                continue;
            }
            break;
        }
    }

    Token lexNumber(Token token)
    {
        const std::size_t start = pos_;
        if (source_[pos_] == '-')
        {
            ++pos_;
            if (pos_ >= source_.size() || !isDigit(source_[pos_]))
            {
                setError("Invalid number: digit expected after '-'", start);
                token.kind = Token::Kind::End;
                return token;
            }
        }
        if (source_[pos_] == '0')
        {
            ++pos_;
        }
        else
        {
            while (pos_ < source_.size() && isDigit(source_[pos_]))
            {
                ++pos_;
            }
        }
        bool isFloat = false;
        if (pos_ < source_.size() && source_[pos_] == '.')
        {
            isFloat = true;
            ++pos_;
            if (pos_ >= source_.size() || !isDigit(source_[pos_]))
            {
                setError("Invalid float: digit expected after '.'", pos_);
                token.kind = Token::Kind::End;
                return token;
            }
            while (pos_ < source_.size() && isDigit(source_[pos_]))
            {
                ++pos_;
            }
        }
        if (pos_ < source_.size() &&
            (source_[pos_] == 'e' || source_[pos_] == 'E'))
        {
            isFloat = true;
            ++pos_;
            if (pos_ < source_.size() &&
                (source_[pos_] == '+' || source_[pos_] == '-'))
            {
                ++pos_;
            }
            if (pos_ >= source_.size() || !isDigit(source_[pos_]))
            {
                setError("Invalid float: digit expected in exponent", pos_);
                token.kind = Token::Kind::End;
                return token;
            }
            while (pos_ < source_.size() && isDigit(source_[pos_]))
            {
                ++pos_;
            }
        }
        if (pos_ < source_.size() &&
            (isNameStart(source_[pos_]) || source_[pos_] == '.'))
        {
            setError("Invalid number: unexpected character after number",
                     pos_);
            token.kind = Token::Kind::End;
            return token;
        }
        token.kind = isFloat ? Token::Kind::Float : Token::Kind::Int;
        token.text = source_.substr(start, pos_ - start);
        return token;
    }

    Token lexString(Token token)
    {
        const std::size_t start = pos_;
        if (pos_ + 2 < source_.size() && source_[pos_ + 1] == '"' &&
            source_[pos_ + 2] == '"')
        {
            const std::size_t contentStart = pos_ + 3;
            std::size_t i = contentStart;
            while (i < source_.size())
            {
                if (source_[i] == '\\' && i + 3 < source_.size() &&
                    source_[i + 1] == '"' && source_[i + 2] == '"' &&
                    source_[i + 3] == '"')
                {
                    i += 4;
                    continue;
                }
                if (source_[i] == '"' && i + 2 < source_.size() &&
                    source_[i + 1] == '"' && source_[i + 2] == '"')
                {
                    token.kind = Token::Kind::BlockString;
                    token.text =
                        source_.substr(contentStart, i - contentStart);
                    pos_ = i + 3;
                    return token;
                }
                ++i;
            }
            setError("Unterminated block string", start);
            token.kind = Token::Kind::End;
            return token;
        }
        std::size_t i = pos_ + 1;
        while (i < source_.size())
        {
            const char c = source_[i];
            if (c == '"')
            {
                token.kind = Token::Kind::String;
                token.text = source_.substr(start + 1, i - (start + 1));
                pos_ = i + 1;
                return token;
            }
            if (c == '\n' || c == '\r')
            {
                setError("Unterminated string", start);
                token.kind = Token::Kind::End;
                return token;
            }
            if (c == '\\')
            {
                if (i + 1 >= source_.size())
                {
                    setError("Unterminated string escape", i);
                    token.kind = Token::Kind::End;
                    return token;
                }
                const char esc = source_[i + 1];
                if (esc == 'u')
                {
                    if (i + 5 >= source_.size() ||
                        !isHexDigit(source_[i + 2]) ||
                        !isHexDigit(source_[i + 3]) ||
                        !isHexDigit(source_[i + 4]) ||
                        !isHexDigit(source_[i + 5]))
                    {
                        setError("Invalid \\u escape in string", i);
                        token.kind = Token::Kind::End;
                        return token;
                    }
                    i += 6;
                    continue;
                }
                if (esc != '"' && esc != '/' && esc != '\\' && esc != 'b' &&
                    esc != 'f' && esc != 'n' && esc != 'r' && esc != 't')
                {
                    setError("Invalid escape sequence in string", i);
                    token.kind = Token::Kind::End;
                    return token;
                }
                i += 2;
                continue;
            }
            const auto byte = static_cast<unsigned char>(c);
            if (byte < 0x20 && c != '\t')
            {
                setError("Control character in string", i);
                token.kind = Token::Kind::End;
                return token;
            }
            ++i;
        }
        setError("Unterminated string", start);
        token.kind = Token::Kind::End;
        return token;
    }

    std::string_view source_;
    std::size_t pos_{0};
    ParseErrorInfo error_;
};
struct ValueField;
struct ValueNode
{
    enum class Kind
    {
        Variable,
        Int,
        Float,
        String,
        Bool,
        NullValue,
        Enum,
        List,
        Object
    };
    Kind kind{Kind::NullValue};
    std::string_view text{};
    bool blockString{false};
    bool boolValue{false};
    std::vector<ValueNode> items;
    std::vector<ValueField> fields;
    std::size_t pos{0};
};

struct ValueField
{
    std::string_view name{};
    ValueNode value;
};

struct ArgumentNode
{
    std::string_view name{};
    ValueNode value;
};

struct DirectiveNode
{
    std::string_view name{};
    std::vector<ArgumentNode> arguments;
};

struct SelectionNode
{
    enum class Kind
    {
        Field,
        FragmentSpread,
        InlineFragment
    };
    Kind kind{Kind::Field};
    std::string_view alias{};
    std::string_view name{};
    std::vector<ArgumentNode> arguments;
    std::vector<SelectionNode> selectionSet;
    std::string_view fragmentName{};
    std::string_view typeCondition{};
    bool hasTypeCondition{false};
    std::vector<DirectiveNode> directives;
    std::size_t pos{0};
};

struct VariableDefinition
{
    std::string_view name{};
    GraphQLTypeRef type;
    bool hasDefault{false};
    ValueNode defaultValue;
};

struct OperationDefinition
{
    GraphQLOperationKind kind{GraphQLOperationKind::Query};
    bool isSubscription{false};
    std::string_view name{};
    std::vector<VariableDefinition> variables;
    std::vector<DirectiveNode> directives;
    std::vector<SelectionNode> selectionSet;
    std::size_t pos{0};
};

struct FragmentDefinition
{
    std::string_view name{};
    std::string_view typeCondition{};
    bool hasTypeCondition{false};
    std::vector<SelectionNode> selectionSet;
    std::size_t pos{0};
};

struct Document
{
    std::vector<OperationDefinition> operations;
    std::vector<FragmentDefinition> fragments;
};
class Parser
{
  public:
    Parser(std::string_view source, std::size_t maxDepth)
        : lexer_(source), maxDepth_(maxDepth == 0 ? 1 : maxDepth)
    {
        advance();
    }

    bool parseDocument(Document &out)
    {
        if (at(Token::Kind::End) && !lexer_.hasError())
        {
            fail("Document is empty; expected a definition", 0);
            return false;
        }
        while (!at(Token::Kind::End))
        {
            if (!parseDefinition(out))
            {
                return false;
            }
        }
        if (hasError())
        {
            return false;
        }
        if (out.operations.empty())
        {
            fail("Document must contain at least one operation", 0);
            return false;
        }
        for (std::size_t i = 0; i < out.operations.size(); ++i)
        {
            if (out.operations[i].name.empty())
            {
                continue;
            }
            for (std::size_t j = i + 1; j < out.operations.size(); ++j)
            {
                if (out.operations[i].name == out.operations[j].name)
                {
                    fail("Duplicate operation name",
                         out.operations[j].pos);
                    return false;
                }
            }
        }
        for (std::size_t i = 0; i < out.fragments.size(); ++i)
        {
            for (std::size_t j = i + 1; j < out.fragments.size(); ++j)
            {
                if (out.fragments[i].name == out.fragments[j].name)
                {
                    fail("Duplicate fragment name", out.fragments[j].pos);
                    return false;
                }
            }
        }
        return true;
    }

    bool hasError() const
    {
        return error_.present;
    }
    const ParseErrorInfo &errorInfo() const
    {
        return error_;
    }

  private:
    void advance()
    {
        current_ = lexer_.next();
        if (lexer_.hasError() && !error_.present)
        {
            error_ = lexer_.errorInfo();
        }
    }
    bool fail(const std::string &message, std::size_t at)
    {
        if (!error_.present)
        {
            error_.message = message;
            error_.pos = at;
            error_.present = true;
        }
        return false;
    }
    bool failAtCurrent(const std::string &what)
    {
        std::string message = "Expected ";
        message += what;
        message += ", found ";
        message += describeTokenKind(current_.kind);
        if (current_.kind == Token::Kind::Name)
        {
            message += " \"";
            message.append(current_.text.data(), current_.text.size());
            message += "\"";
        }
        return fail(message, current_.pos);
    }
    bool at(Token::Kind kind) const
    {
        return current_.kind == kind;
    }
    bool consume(Token::Kind kind)
    {
        if (!at(kind))
        {
            return failAtCurrent(describeTokenKind(kind));
        }
        advance();
        return !hasError();
    }
    bool expectName(std::string_view &out, const char *what)
    {
        if (!at(Token::Kind::Name))
        {
            return failAtCurrent(what);
        }
        out = current_.text;
        advance();
        return !hasError();
    }

    bool parseDefinition(Document &out)
    {
        if (at(Token::Kind::LBrace))
        {
            OperationDefinition op;
            op.kind = GraphQLOperationKind::Query;
            op.pos = current_.pos;
            if (!parseSelectionSet(op.selectionSet, 1))
            {
                return false;
            }
            out.operations.push_back(std::move(op));
            return true;
        }
        if (!at(Token::Kind::Name))
        {
            return failAtCurrent("definition");
        }
        const std::string_view keyword = current_.text;
        const std::size_t keywordPos = current_.pos;
        if (keyword == "query" || keyword == "mutation" ||
            keyword == "subscription")
        {
            advance();
            OperationDefinition op;
            op.isSubscription = (keyword == "subscription");
            op.kind = (keyword == "mutation")
                          ? GraphQLOperationKind::Mutation
                          : GraphQLOperationKind::Query;
            op.pos = keywordPos;
            return parseOperationRest(op, out);
        }
        if (keyword == "fragment")
        {
            advance();
            FragmentDefinition fragment;
            fragment.pos = keywordPos;
            if (!expectName(fragment.name, "fragment name"))
            {
                return false;
            }
            if (fragment.name == "on")
            {
                return fail("Fragment name must not be \"on\"", keywordPos);
            }
            if (!expectOnKeyword(fragment))
            {
                return false;
            }
            if (!parseSelectionSet(fragment.selectionSet, 1))
            {
                return false;
            }
            out.fragments.push_back(std::move(fragment));
            return true;
        }
        return fail("Unexpected definition name \"" +
                        std::string(keyword) +
                        "\" (expected query, mutation, subscription or "
                        "fragment)",
                    keywordPos);
    }

    bool parseOperationRest(OperationDefinition &op, Document &out)
    {
        if (at(Token::Kind::Name))
        {
            op.name = current_.text;
            advance();
            if (hasError())
            {
                return false;
            }
        }
        if (at(Token::Kind::LParen))
        {
            if (!parseVariableDefinitions(op))
            {
                return false;
            }
        }
        if (!parseDirectives(op.directives))
        {
            return false;
        }
        if (!parseSelectionSet(op.selectionSet, 1))
        {
            return false;
        }
        out.operations.push_back(std::move(op));
        return true;
    }

    bool expectOnKeyword(FragmentDefinition &fragment)
    {
        if (!at(Token::Kind::Name) || current_.text != "on")
        {
            return failAtCurrent("\"on\"");
        }
        advance();
        if (hasError())
        {
            return false;
        }
        fragment.hasTypeCondition = true;
        return expectName(fragment.typeCondition, "type condition name");
    }

    bool parseVariableDefinitions(OperationDefinition &op)
    {
        advance();
        if (hasError())
        {
            return false;
        }
        if (at(Token::Kind::RParen))
        {
            return failAtCurrent("variable definition");
        }
        while (!at(Token::Kind::RParen))
        {
            if (at(Token::Kind::End))
            {
                return failAtCurrent("variable definition or ')'");
            }
            VariableDefinition def;
            if (!consume(Token::Kind::Dollar))
            {
                return false;
            }
            if (!expectName(def.name, "variable name"))
            {
                return false;
            }
            if (!consume(Token::Kind::Colon))
            {
                return false;
            }
            if (!parseType(def.type, 1))
            {
                return false;
            }
            if (at(Token::Kind::Equals))
            {
                advance();
                if (hasError())
                {
                    return false;
                }
                def.hasDefault = true;
                if (!parseValue(def.defaultValue, 1, false))
                {
                    return false;
                }
            }
            std::vector<DirectiveNode> ignored;
            if (!parseDirectives(ignored))
            {
                return false;
            }
            op.variables.push_back(std::move(def));
        }
        advance();
        return !hasError();
    }

    bool parseType(GraphQLTypeRef &out, std::size_t depth)
    {
        if (depth > maxDepth_ || depth > 100)
        {
            return fail("Type nesting exceeds the maximum depth",
                        current_.pos);
        }
        GraphQLTypeRef base;
        if (at(Token::Kind::LBracket))
        {
            advance();
            GraphQLTypeRef inner;
            if (!parseType(inner, depth + 1))
            {
                return false;
            }
            if (!consume(Token::Kind::RBracket))
            {
                return false;
            }
            base = GraphQLTypeRef::listOf(std::move(inner));
        }
        else
        {
            std::string_view name;
            if (!expectName(name, "type name"))
            {
                return false;
            }
            base = GraphQLTypeRef::named(std::string(name));
        }
        if (at(Token::Kind::Bang))
        {
            advance();
            if (hasError())
            {
                return false;
            }
            base = GraphQLTypeRef::nonNullOf(std::move(base));
        }
        out = std::move(base);
        return true;
    }

    bool parseDirectives(std::vector<DirectiveNode> &out)
    {
        while (at(Token::Kind::At))
        {
            advance();
            if (hasError())
            {
                return false;
            }
            DirectiveNode directive;
            if (!expectName(directive.name, "directive name"))
            {
                return false;
            }
            if (at(Token::Kind::LParen))
            {
                if (!parseArguments(directive.arguments, 1))
                {
                    return false;
                }
            }
            out.push_back(std::move(directive));
        }
        return !hasError();
    }

    bool parseArguments(std::vector<ArgumentNode> &out, std::size_t depth)
    {
        advance();
        if (hasError())
        {
            return false;
        }
        if (at(Token::Kind::RParen))
        {
            return failAtCurrent("argument");
        }
        while (!at(Token::Kind::RParen))
        {
            if (at(Token::Kind::End))
            {
                return failAtCurrent("argument or ')'");
            }
            ArgumentNode argument;
            if (!expectName(argument.name, "argument name"))
            {
                return false;
            }
            if (!consume(Token::Kind::Colon))
            {
                return false;
            }
            if (!parseValue(argument.value, depth + 1, true))
            {
                return false;
            }
            out.push_back(std::move(argument));
        }
        advance();
        return !hasError();
    }

    bool parseSelectionSet(std::vector<SelectionNode> &out, std::size_t depth)
    {
        if (depth > maxDepth_)
        {
            return fail("Selection nesting exceeds the maximum depth",
                        current_.pos);
        }
        if (!consume(Token::Kind::LBrace))
        {
            return false;
        }
        if (at(Token::Kind::RBrace))
        {
            return fail("Selection set must not be empty", current_.pos);
        }
        while (!at(Token::Kind::RBrace))
        {
            if (at(Token::Kind::End))
            {
                return failAtCurrent("selection or '}'");
            }
            SelectionNode selection;
            if (!parseSelection(selection, depth))
            {
                return false;
            }
            out.push_back(std::move(selection));
        }
        advance();
        return !hasError();
    }

    bool parseSelection(SelectionNode &out, std::size_t depth)
    {
        out.pos = current_.pos;
        if (at(Token::Kind::Ellipsis))
        {
            advance();
            if (hasError())
            {
                return false;
            }
            if (at(Token::Kind::Name) && current_.text != "on")
            {
                out.kind = SelectionNode::Kind::FragmentSpread;
                out.fragmentName = current_.text;
                advance();
                if (hasError())
                {
                    return false;
                }
                if (!parseDirectives(out.directives))
                {
                    return false;
                }
                return true;
            }
            out.kind = SelectionNode::Kind::InlineFragment;
            if (at(Token::Kind::Name) && current_.text == "on")
            {
                advance();
                if (hasError())
                {
                    return false;
                }
                out.hasTypeCondition = true;
                if (!expectName(out.typeCondition, "type condition name"))
                {
                    return false;
                }
            }
            if (!parseDirectives(out.directives))
            {
                return false;
            }
            return parseSelectionSet(out.selectionSet, depth + 1);
        }
        std::string_view firstName;
        if (!expectName(firstName, "field name"))
        {
            return false;
        }
        out.kind = SelectionNode::Kind::Field;
        if (at(Token::Kind::Colon))
        {
            advance();
            if (hasError())
            {
                return false;
            }
            out.alias = firstName;
            if (!expectName(out.name, "field name after alias"))
            {
                return false;
            }
        }
        else
        {
            out.name = firstName;
        }
        if (at(Token::Kind::LParen))
        {
            if (!parseArguments(out.arguments, depth))
            {
                return false;
            }
        }
        if (!parseDirectives(out.directives))
        {
            return false;
        }
        if (at(Token::Kind::LBrace))
        {
            if (!parseSelectionSet(out.selectionSet, depth + 1))
            {
                return false;
            }
        }
        return true;
    }

    bool parseValue(ValueNode &out, std::size_t depth, bool allowVariables)
    {
        if (depth > maxDepth_)
        {
            return fail("Value nesting exceeds the maximum depth",
                        current_.pos);
        }
        out.pos = current_.pos;
        switch (current_.kind)
        {
            case Token::Kind::Dollar:
            {
                if (!allowVariables)
                {
                    return fail("Variable is not allowed in a constant "
                                "value",
                                current_.pos);
                }
                advance();
                if (hasError())
                {
                    return false;
                }
                out.kind = ValueNode::Kind::Variable;
                return expectName(out.text, "variable name");
            }
            case Token::Kind::Int:
                out.kind = ValueNode::Kind::Int;
                out.text = current_.text;
                advance();
                return !hasError();
            case Token::Kind::Float:
                out.kind = ValueNode::Kind::Float;
                out.text = current_.text;
                advance();
                return !hasError();
            case Token::Kind::String:
                out.kind = ValueNode::Kind::String;
                out.text = current_.text;
                out.blockString = false;
                advance();
                return !hasError();
            case Token::Kind::BlockString:
                out.kind = ValueNode::Kind::String;
                out.text = current_.text;
                out.blockString = true;
                advance();
                return !hasError();
            case Token::Kind::Name:
            {
                const std::string_view word = current_.text;
                advance();
                if (hasError())
                {
                    return false;
                }
                if (word == "true")
                {
                    out.kind = ValueNode::Kind::Bool;
                    out.boolValue = true;
                }
                else if (word == "false")
                {
                    out.kind = ValueNode::Kind::Bool;
                    out.boolValue = false;
                }
                else if (word == "null")
                {
                    out.kind = ValueNode::Kind::NullValue;
                }
                else
                {
                    out.kind = ValueNode::Kind::Enum;
                    out.text = word;
                }
                return true;
            }
            case Token::Kind::LBracket:
            {
                out.kind = ValueNode::Kind::List;
                advance();
                if (hasError())
                {
                    return false;
                }
                while (!at(Token::Kind::RBracket))
                {
                    if (at(Token::Kind::End))
                    {
                        return failAtCurrent("value or ']'");
                    }
                    ValueNode item;
                    if (!parseValue(item, depth + 1, allowVariables))
                    {
                        return false;
                    }
                    out.items.push_back(std::move(item));
                }
                advance();
                return !hasError();
            }
            case Token::Kind::LBrace:
            {
                out.kind = ValueNode::Kind::Object;
                advance();
                if (hasError())
                {
                    return false;
                }
                while (!at(Token::Kind::RBrace))
                {
                    if (at(Token::Kind::End))
                    {
                        return failAtCurrent("object field or '}'");
                    }
                    std::string_view key;
                    const std::size_t keyPos = current_.pos;
                    if (!expectName(key, "object field name"))
                    {
                        return false;
                    }
                    if (!consume(Token::Kind::Colon))
                    {
                        return false;
                    }
                    ValueNode fieldValue;
                    if (!parseValue(fieldValue, depth + 1, allowVariables))
                    {
                        return false;
                    }
                    out.fields.push_back(
                        ValueField{key, std::move(fieldValue)});
                    (void)keyPos;
                }
                advance();
                return !hasError();
            }
            default:
                return failAtCurrent("value");
        }
    }

    Lexer lexer_;
    Token current_;
    ParseErrorInfo error_;
    std::size_t maxDepth_;
};
bool decodeHex4(std::string_view text, std::size_t at, std::uint32_t &out)
{
    if (at + 4 > text.size())
    {
        return false;
    }
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i)
    {
        const char c = text[at + i];
        if (!isHexDigit(c))
        {
            return false;
        }
        value = (value << 4) | static_cast<std::uint32_t>(hexValue(c));
    }
    out = value;
    return true;
}

bool appendUtf8(std::string &out, std::uint32_t cp)
{
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
    {
        return false;
    }
    if (cp < 0x80)
    {
        out += static_cast<char>(cp);
    }
    else if (cp < 0x800)
    {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else if (cp < 0x10000)
    {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    else
    {
        out += static_cast<char>(0xF0 | (cp >> 18));
        out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
    return true;
}

bool decodeRegularString(std::string_view raw, std::string &out)
{
    const std::size_t firstEscape = raw.find('\\');
    if (firstEscape == std::string_view::npos)
    {
        out.assign(raw.data(), raw.size());
        return true;
    }
    out.reserve(raw.size());
    std::size_t i = 0;
    std::size_t runStart = 0;
    auto flushRun = [&](std::size_t until) {
        if (until > runStart)
        {
            out.append(raw.data() + runStart, until - runStart);
        }
    };
    while (i < raw.size())
    {
        if (raw[i] != '\\')
        {
            ++i;
            continue;
        }
        flushRun(i);
        if (i + 1 >= raw.size())
        {
            return false;
        }
        const char esc = raw[i + 1];
        switch (esc)
        {
            case '"':
                out += '"';
                i += 2;
                break;
            case '/':
                out += '/';
                i += 2;
                break;
            case '\\':
                out += '\\';
                i += 2;
                break;
            case 'b':
                out += '\b';
                i += 2;
                break;
            case 'f':
                out += '\f';
                i += 2;
                break;
            case 'n':
                out += '\n';
                i += 2;
                break;
            case 'r':
                out += '\r';
                i += 2;
                break;
            case 't':
                out += '\t';
                i += 2;
                break;
            case 'u':
            {
                std::uint32_t cp = 0;
                if (!decodeHex4(raw, i + 2, cp))
                {
                    return false;
                }
                i += 6;
                if (cp >= 0xD800 && cp <= 0xDBFF)
                {
                    if (i + 1 >= raw.size() || raw[i] != '\\' ||
                        raw[i + 1] != 'u')
                    {
                        return false;
                    }
                    std::uint32_t low = 0;
                    if (!decodeHex4(raw, i + 2, low))
                    {
                        return false;
                    }
                    if (low < 0xDC00 || low > 0xDFFF)
                    {
                        return false;
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    i += 6;
                }
                if (!appendUtf8(out, cp))
                {
                    return false;
                }
                break;
            }
            default:
                return false;
        }
        runStart = i;
    }
    flushRun(raw.size());
    return true;
}
struct BlockLine
{
    std::size_t begin{0};
    std::size_t end{0};
    std::size_t next{0};
};

bool nextBlockLine(std::string_view raw, std::size_t at, BlockLine &line)
{
    if (at > raw.size())
    {
        return false;
    }
    if (at == raw.size())
    {
        line.begin = at;
        line.end = at;
        line.next = at + 1;
        return false;
    }
    std::size_t i = at;
    while (i < raw.size() && raw[i] != '\n' && raw[i] != '\r')
    {
        ++i;
    }
    line.begin = at;
    line.end = i;
    if (i < raw.size() && raw[i] == '\r' && i + 1 < raw.size() &&
        raw[i + 1] == '\n')
    {
        line.next = i + 2;
    }
    else if (i < raw.size())
    {
        line.next = i + 1;
    }
    else
    {
        line.next = i;
    }
    return true;
}

std::size_t leadingIndent(std::string_view raw, const BlockLine &line)
{
    std::size_t count = 0;
    while (line.begin + count < line.end &&
           (raw[line.begin + count] == ' ' || raw[line.begin + count] == '\t'))
    {
        ++count;
    }
    return count;
}

bool isBlankLine(std::string_view raw, const BlockLine &line)
{
    return leadingIndent(raw, line) >= line.end - line.begin;
}

bool decodeBlockString(std::string_view raw, std::string &out)
{
    std::size_t commonIndent =
        (std::numeric_limits<std::size_t>::max)();
    {
        BlockLine line;
        std::size_t at = 0;
        bool first = true;
        while (at < raw.size() && nextBlockLine(raw, at, line))
        {
            if (!first && !isBlankLine(raw, line))
            {
                commonIndent =
                    (std::min)(commonIndent, leadingIndent(raw, line));
            }
            first = false;
            at = line.next;
        }
        if (commonIndent == (std::numeric_limits<std::size_t>::max)())
        {
            commonIndent = 0;
        }
    }
    std::size_t firstKept = 0;
    std::size_t lastKept = 0;
    std::size_t lineCount = 0;
    {
        BlockLine line;
        std::size_t at = 0;
        std::size_t index = 0;
        bool seenContent = false;
        while (at < raw.size() && nextBlockLine(raw, at, line))
        {
            if (!isBlankLine(raw, line))
            {
                if (!seenContent)
                {
                    firstKept = index;
                    seenContent = true;
                }
                lastKept = index;
            }
            ++index;
            at = line.next;
        }
        lineCount = index;
        if (!seenContent)
        {
            out.clear();
            return true;
        }
    }
    out.reserve(raw.size());
    {
        BlockLine line;
        std::size_t at = 0;
        std::size_t index = 0;
        bool firstWritten = true;
        while (at < raw.size() && nextBlockLine(raw, at, line))
        {
            if (index >= firstKept && index <= lastKept)
            {
                if (!firstWritten)
                {
                    out += '\n';
                }
                firstWritten = false;
                std::size_t begin = line.begin;
                if (index > 0)
                {
                    const std::size_t strip =
                        (std::min)(commonIndent, leadingIndent(raw, line));
                    begin += strip;
                }
                if (line.end > begin)
                {
                    out.append(raw.data() + begin, line.end - begin);
                }
            }
            ++index;
            at = line.next;
        }
        (void)lineCount;
    }
    const std::size_t found = out.find("\\\"\"\"");
    if (found != std::string::npos)
    {
        std::string replaced;
        replaced.reserve(out.size());
        std::size_t i = 0;
        while (i < out.size())
        {
            if (out.compare(i, 4, "\\\"\"\"") == 0)
            {
                replaced.append("\"\"\"");
                i += 4;
            }
            else
            {
                replaced += out[i];
                ++i;
            }
        }
        out = std::move(replaced);
    }
    return true;
}

bool decodeStringLiteral(std::string_view raw,
                         bool blockString,
                         std::string &out)
{
    return blockString ? decodeBlockString(raw, out)
                       : decodeRegularString(raw, out);
}
bool intTokenToJson(std::string_view raw, JsonValue &out)
{
    std::size_t i = 0;
    bool negative = false;
    if (i < raw.size() && raw[i] == '-')
    {
        negative = true;
        ++i;
    }
    if (i >= raw.size())
    {
        return false;
    }
    std::uint64_t magnitude = 0;
    for (; i < raw.size(); ++i)
    {
        const char c = raw[i];
        if (!isDigit(c))
        {
            return false;
        }
        const auto digit = static_cast<std::uint64_t>(c - '0');
        if (magnitude >
            ((std::numeric_limits<std::uint64_t>::max)() - digit) / 10)
        {
            return false;
        }
        magnitude = magnitude * 10 + digit;
    }
    if (negative)
    {
        constexpr std::uint64_t kInt64MinMagnitude =
            static_cast<std::uint64_t>(
                (std::numeric_limits<int64_t>::max)()) +
            1;
        if (magnitude > kInt64MinMagnitude)
        {
            return false;
        }
        if (magnitude == kInt64MinMagnitude)
        {
            out = JsonValue((std::numeric_limits<int64_t>::min)());
        }
        else
        {
            out = JsonValue(-static_cast<int64_t>(magnitude));
        }
        return true;
    }
    if (magnitude >
        static_cast<std::uint64_t>((std::numeric_limits<int64_t>::max)()))
    {
        out = JsonValue(magnitude);
        return true;
    }
    out = JsonValue(static_cast<int64_t>(magnitude));
    return true;
}

bool floatTokenToJson(std::string_view raw, JsonValue &out)
{
    char stackBuffer[64];
    std::string heapBuffer;
    const char *text = nullptr;
    if (raw.size() < sizeof(stackBuffer))
    {
        std::copy(raw.begin(), raw.end(), stackBuffer);
        stackBuffer[raw.size()] = '\0';
        text = stackBuffer;
    }
    else
    {
        heapBuffer.assign(raw.data(), raw.size());
        text = heapBuffer.c_str();
    }
    errno = 0;
    char *end = nullptr;
    const double value = std::strtod(text, &end);
    if (end == text || end != text + raw.size() || errno == ERANGE ||
        !std::isfinite(value))
    {
        return false;
    }
    out = JsonValue(value);
    return true;
}
struct TypeRefTextParser
{
    std::string_view text;
    std::size_t pos{0};

    void skipSpaces()
    {
        while (pos < text.size() &&
               (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\n' ||
                text[pos] == '\r'))
        {
            ++pos;
        }
    }
    bool parse(GraphQLTypeRef &out, std::size_t depth)
    {
        if (depth > 100)
        {
            return false;
        }
        skipSpaces();
        GraphQLTypeRef base;
        if (pos < text.size() && text[pos] == '[')
        {
            ++pos;
            GraphQLTypeRef inner;
            if (!parse(inner, depth + 1))
            {
                return false;
            }
            skipSpaces();
            if (pos >= text.size() || text[pos] != ']')
            {
                return false;
            }
            ++pos;
            base = GraphQLTypeRef::listOf(std::move(inner));
        }
        else
        {
            if (pos >= text.size() || !isNameStart(text[pos]))
            {
                return false;
            }
            const std::size_t start = pos;
            while (pos < text.size() && isNameContinue(text[pos]))
            {
                ++pos;
            }
            base = GraphQLTypeRef::named(
                std::string(text.substr(start, pos - start)));
        }
        skipSpaces();
        if (pos < text.size() && text[pos] == '!')
        {
            ++pos;
            base = GraphQLTypeRef::nonNullOf(std::move(base));
        }
        out = std::move(base);
        return true;
    }
};
bool scalarKindMatches(std::string_view typeName, const JsonValue &value)
{
    if (typeName == "String")
    {
        return value.isString();
    }
    if (typeName == "ID")
    {
        return value.isString() || value.isIntegral();
    }
    if (typeName == "Int")
    {
        if (!value.isIntegral())
        {
            return false;
        }
        if (value.isUInt64() || value.isUInt())
        {
            return value.asUInt64() <=
                   static_cast<std::uint64_t>(
                       (std::numeric_limits<int32_t>::max)());
        }
        const int64_t wide = value.asInt64();
        return wide >= (std::numeric_limits<int32_t>::min)() &&
               wide <= (std::numeric_limits<int32_t>::max)();
    }
    if (typeName == "Float")
    {
        return value.isDouble() || value.isIntegral();
    }
    if (typeName == "Boolean")
    {
        return value.isBool();
    }
    return false;
}

bool isBuiltinScalar(std::string_view typeName)
{
    return typeName == "String" || typeName == "Int" || typeName == "Float" ||
           typeName == "Boolean" || typeName == "ID";
}

std::string quotedName(std::string_view name)
{
    std::string out = "\"";
    out.append(name.data(), name.size());
    out += "\"";
    return out;
}

}

std::optional<GraphQLTypeRef> parseGraphQLTypeRef(std::string_view text)
{
    TypeRefTextParser parser{text, 0};
    GraphQLTypeRef ref;
    if (!parser.parse(ref, 1))
    {
        return std::nullopt;
    }
    parser.skipSpaces();
    if (parser.pos != text.size())
    {
        return std::nullopt;
    }
    return ref;
}
namespace
{

GraphQLTypeRef resolveFieldType(const std::string &typeName,
                                const GraphQLField &field)
{
    const GraphQLTypeRef *named = field.typeRef.namedType();
    if (named != nullptr && !named->name.empty())
    {
        return field.typeRef;
    }
    if (field.type.empty())
    {
        throw std::invalid_argument("GraphQL field \"" + field.name +
                                    "\" on type \"" + typeName +
                                    "\" has no type");
    }
    auto parsed = parseGraphQLTypeRef(field.type);
    if (!parsed)
    {
        throw std::invalid_argument("GraphQL field \"" + field.name +
                                    "\" on type \"" + typeName +
                                    "\" has malformed type \"" + field.type +
                                    "\"");
    }
    return std::move(*parsed);
}

}

void GraphQLSchema::addType(std::string name,
                            std::vector<GraphQLField> fields)
{
    if (name.empty())
    {
        throw std::invalid_argument("GraphQL type name must not be empty");
    }
    for (GraphQLField &field : fields)
    {
        if (field.name.empty())
        {
            throw std::invalid_argument("GraphQL field name on type \"" +
                                        name + "\" must not be empty");
        }
        field.typeRef = resolveFieldType(name, field);
        if (field.type.empty())
        {
            field.type = field.typeRef.toString();
        }
    }
    GraphQLObjectType objectType;
    objectType.name = name;
    objectType.fields = std::move(fields);
    objectType.buildFieldIndex();
    types_[name] = std::move(objectType);
}

void GraphQLSchema::addEnum(std::string name,
                            std::vector<std::string> values)
{
    if (name.empty())
    {
        throw std::invalid_argument("GraphQL enum name must not be empty");
    }
    enums_[name] = std::move(values);
}

void GraphQLSchema::addField(std::string_view typeName,
                             GraphQLField field)
{
    if (typeName.empty())
    {
        throw std::invalid_argument("GraphQL type name must not be empty");
    }
    if (field.name.empty())
    {
        throw std::invalid_argument("GraphQL field name must not be empty");
    }
    field.typeRef =
        resolveFieldType(std::string(typeName), field);
    if (field.type.empty())
    {
        field.type = field.typeRef.toString();
    }
    auto it = types_.find(typeName);
    if (it == types_.end())
    {
        GraphQLObjectType objectType;
        objectType.name = std::string(typeName);
        objectType.fields.push_back(std::move(field));
        objectType.buildFieldIndex();
        types_[objectType.name] = std::move(objectType);
        return;
    }
    for (GraphQLField &existing : it->second.fields)
    {
        if (existing.name == field.name)
        {
            existing = std::move(field);
            return;
        }
    }
    it->second.fields.push_back(std::move(field));
    const GraphQLField &stored = it->second.fields.back();
    it->second.fieldIndex_[stored.name] = it->second.fields.size() - 1;
}

const GraphQLObjectType *GraphQLSchema::findType(
    std::string_view name) const noexcept
{
    auto it = types_.find(name);
    return it == types_.end() ? nullptr : &it->second;
}

const std::vector<std::string> *GraphQLSchema::findEnum(
    std::string_view name) const noexcept
{
    auto it = enums_.find(name);
    return it == enums_.end() ? nullptr : &it->second;
}
namespace
{

class Executor
{
  public:
    Executor(const GraphQLSchema &schema,
             const Document &document,
             const GraphQLExecuteParams &params)
        : schema_(schema), params_(params), gqlContext_(params.context)
    {
        for (const FragmentDefinition &fragment : document.fragments)
        {
            fragments_.emplace(fragment.name, &fragment);
        }
    }

    void setOperation(const OperationDefinition &op)
    {
        gqlContext_.operationKind = op.kind;
        gqlContext_.operationName = op.name;
        selectedOperation_ = &op;
    }
    const GraphQLContext &context() const
    {
        return gqlContext_;
    }
    const JsonValue &nullSource() const
    {
        return nullValue_;
    }
    std::size_t errorCount() const
    {
        return errors_.size();
    }
    bool hasErrors() const
    {
        return !errors_.empty() || truncatedErrors_;
    }
    JsonValue takeErrors()
    {
        if (truncatedErrors_)
        {
            JsonValue note(JsonValue::Type::Object);
            note["message"] =
                JsonValue("Additional errors were truncated");
            errors_.append(std::move(note));
        }
        return std::move(errors_);
    }
    void addError(std::string message)
    {
        JsonValue error(JsonValue::Type::Object);
        error["message"] = JsonValue(std::move(message));
        if (!path_.empty())
        {
            JsonValue pathArray(JsonValue::Type::Array);
            for (const PathElement &element : path_)
            {
                if (const auto *name =
                        std::get_if<std::string_view>(&element))
                {
                    pathArray.append(JsonValue(*name));
                }
                else
                {
                    pathArray.append(
                        JsonValue(std::get<int64_t>(element)));
                }
            }
            error["path"] = std::move(pathArray);
        }
        appendErrorObject(std::move(error));
    }
    bool coerceVariables()
    {
        const std::size_t errorsBefore = errors_.size();
        const bool truncatedBefore = truncatedErrors_;
        const JsonValue *provided = params_.variables;
        const bool hasProvidedObject =
            provided != nullptr && provided->isObject();
        for (const VariableDefinition &def : selectedOperation_->variables)
        {
            const bool supplied = hasProvidedObject &&
                                  provided->isMember(def.name);
            if (supplied)
            {
                const JsonValue &value = (*provided)[def.name];
                if (value.isNull())
                {
                    if (def.type.isNonNull())
                    {
                        addError("Variable " + quotedName(def.name) +
                                 " of non-null type " +
                                 quotedName(def.type.toString()) +
                                 " must not be null");
                    }
                    else
                    {
                        variables_[def.name] =
                            std::shared_ptr<const JsonValue>(
                                &value, [](const JsonValue *) {});
                    }
                    continue;
                }
                if (!valueMatchesType(def.type, value))
                {
                    addError("Variable " + quotedName(def.name) +
                             " expected value of type " +
                             def.type.toString());
                    continue;
                }
                const GraphQLTypeRef *effective =
                    def.type.isNonNull() ? def.type.inner.get() : &def.type;
                if (effective != nullptr &&
                    effective->kind == GraphQLTypeKind::List &&
                    !value.isArray())
                {
                    JsonValue wrapped(JsonValue::Type::Array);
                    wrapped.append(value);
                    variables_[def.name] =
                        std::make_shared<const JsonValue>(
                            std::move(wrapped));
                }
                else
                {
                    variables_[def.name] =
                        std::shared_ptr<const JsonValue>(
                            &value, [](const JsonValue *) {});
                }
                continue;
            }
            if (def.hasDefault)
            {
                JsonValue converted = valueToJson(def.defaultValue);
                if (!converted.isNull() || !def.type.isNonNull())
                {
                    if (!valueMatchesType(def.type, converted))
                    {
                        addError("Variable " + quotedName(def.name) +
                                 " has default value of wrong type " +
                                 def.type.toString());
                        continue;
                    }
                    variables_[def.name] =
                        std::make_shared<const JsonValue>(
                            std::move(converted));
                    continue;
                }
                addError("Variable " + quotedName(def.name) +
                         " of non-null type " +
                         quotedName(def.type.toString()) +
                         " has a null default value");
                continue;
            }
            if (def.type.isNonNull())
            {
                addError("Variable " + quotedName(def.name) +
                         " of required type " +
                         quotedName(def.type.toString()) +
                         " was not provided");
            }
            else
            {
                variables_[def.name] = std::shared_ptr<const JsonValue>(
                    &nullValue_, [](const JsonValue *) {});
            }
        }
        return errors_.size() != errorsBefore ||
               truncatedErrors_ != truncatedBefore;
    }
    struct CompleteResult
    {
        JsonValue value{nullptr};
        bool bubble{false};
        bool nullErrorReported{false};
    };

    CompleteResult executeOperation(const GraphQLObjectType &rootType)
    {
        std::vector<const SelectionNode *> rootSelections;
        rootSelections.reserve(selectedOperation_->selectionSet.size());
        for (const SelectionNode &selection :
             selectedOperation_->selectionSet)
        {
            rootSelections.push_back(&selection);
        }
        return executeSelectionSet(rootType, nullValue_, rootSelections, 1);
    }

  private:
    using PathElement = std::variant<std::string_view, int64_t>;

    struct PathGuard
    {
        explicit PathGuard(Executor &self) : self_(self)
        {
        }
        ~PathGuard()
        {
            self_.path_.pop_back();
        }
        PathGuard(const PathGuard &) = delete;
        PathGuard &operator=(const PathGuard &) = delete;
        Executor &self_;
    };

    void appendErrorObject(JsonValue &&error)
    {
        if (errors_.size() < params_.options.maxErrors)
        {
            errors_.append(std::move(error));
        }
        else
        {
            truncatedErrors_ = true;
        }
    }

    bool valueMatchesType(const GraphQLTypeRef &type,
                          const JsonValue &value) const
    {
        switch (type.kind)
        {
            case GraphQLTypeKind::NonNull:
                return !value.isNull() && type.inner &&
                       valueMatchesType(*type.inner, value);
            case GraphQLTypeKind::List:
            {
                if (!type.inner)
                {
                    return false;
                }
                if (!value.isArray())
                {
                    return valueMatchesType(*type.inner, value);
                }
                for (const JsonValue &element : value.elements())
                {
                    if (!valueMatchesType(*type.inner, element))
                    {
                        return false;
                    }
                }
                return true;
            }
            case GraphQLTypeKind::Named:
            {
                if (value.isNull())
                {
                    return true;
                }
                if (isBuiltinScalar(type.name))
                {
                    return scalarKindMatches(type.name, value);
                }
                if (const auto *enumValues = schema_.findEnum(type.name))
                {
                    if (!value.isString() || enumValues->empty())
                    {
                        return value.isString();
                    }
                    const std::string text = value.asString();
                    return std::find(enumValues->begin(),
                                     enumValues->end(),
                                     text) != enumValues->end();
                }
                return value.isObject();
            }
        }
        return false;
    }
    JsonValue valueToJson(const ValueNode &node)
    {
        return valueToJson(node, 1);
    }
    JsonValue valueToJson(const ValueNode &node, std::size_t depth)
    {
        if (depth > params_.options.maxDepth)
        {
            addError("Value nesting exceeds the maximum depth");
            return JsonValue{nullptr};
        }
        switch (node.kind)
        {
            case ValueNode::Kind::Variable:
            {
                auto it = variables_.find(node.text);
                if (it == variables_.end())
                {
                    addError("Variable " + quotedName(node.text) +
                             " is not defined by this operation");
                    return JsonValue{nullptr};
                }
                return *it->second;
            }
            case ValueNode::Kind::Int:
            {
                JsonValue out{nullptr};
                if (!intTokenToJson(node.text, out))
                {
                    addError("Invalid Int value");
                    return JsonValue{nullptr};
                }
                return out;
            }
            case ValueNode::Kind::Float:
            {
                JsonValue out{nullptr};
                if (!floatTokenToJson(node.text, out))
                {
                    addError("Invalid Float value");
                    return JsonValue{nullptr};
                }
                return out;
            }
            case ValueNode::Kind::String:
            {
                std::string decoded;
                if (!decodeStringLiteral(node.text, node.blockString,
                                         decoded))
                {
                    addError("Invalid string value");
                    return JsonValue{nullptr};
                }
                return JsonValue(std::move(decoded));
            }
            case ValueNode::Kind::Bool:
                return JsonValue(node.boolValue);
            case ValueNode::Kind::NullValue:
                return JsonValue{nullptr};
            case ValueNode::Kind::Enum:
                return JsonValue(std::string(node.text));
            case ValueNode::Kind::List:
            {
                JsonValue out(JsonValue::Type::Array);
                for (const ValueNode &item : node.items)
                {
                    out.append(valueToJson(item, depth + 1));
                }
                return out;
            }
            case ValueNode::Kind::Object:
            {
                JsonValue out(JsonValue::Type::Object);
                for (const auto &field : node.fields)
                {
                    out[field.name] = valueToJson(field.value, depth + 1);
                }
                return out;
            }
        }
        return JsonValue{nullptr};
    }

    JsonValue buildArguments(const std::vector<ArgumentNode> &arguments)
    {
        JsonValue args(JsonValue::Type::Object);
        for (const ArgumentNode &argument : arguments)
        {
            args[argument.name] = valueToJson(argument.value);
        }
        return args;
    }
    void directiveCondition(
        const std::vector<DirectiveNode> &directives,
        bool *hidden)
    {
        *hidden = false;
        for (const DirectiveNode &directive : directives)
        {
            if (directive.name == "skip" || directive.name == "include")
            {
                const ArgumentNode *ifArg = nullptr;
                for (const ArgumentNode &argument : directive.arguments)
                {
                    if (argument.name == "if")
                    {
                        ifArg = &argument;
                        break;
                    }
                }
                if (ifArg == nullptr)
                {
                    addError("Directive @" + std::string(directive.name) +
                             " requires argument \"if\"");
                    continue;
                }
                JsonValue flag = valueToJson(ifArg->value);
                if (!flag.isBool())
                {
                    addError("Directive @" + std::string(directive.name) +
                             " argument \"if\" must be Boolean");
                    continue;
                }
                const bool condition = flag.asBool();
                if (directive.name == "skip" && condition)
                {
                    *hidden = true;
                }
                if (directive.name == "include" && !condition)
                {
                    *hidden = true;
                }
            }
            else
            {
                addError("Unknown directive @" +
                         std::string(directive.name));
                *hidden = true;
            }
        }
    }
    template <typename Iterator>
    void flattenRange(Iterator begin,
                      Iterator end,
                      std::string_view runtimeType,
                      std::vector<const SelectionNode *> &outFields)
    {
        for (Iterator it = begin; it != end; ++it)
        {
            if (outFields.size() >= params_.options.maxExecutedFields)
            {
                if (!budgetReported_)
                {
                    budgetReported_ = true;
                    addError("Maximum executed fields exceeded");
                }
                return;
            }
            const SelectionNode *node = nodePointer(*it);
            bool hidden = false;
            directiveCondition(node->directives, &hidden);
            if (hidden)
            {
                continue;
            }
            switch (node->kind)
            {
                case SelectionNode::Kind::Field:
                    outFields.push_back(node);
                    break;
                case SelectionNode::Kind::FragmentSpread:
                {
                    auto found = fragments_.find(node->fragmentName);
                    if (found == fragments_.end())
                    {
                        addError("Unknown fragment " +
                                 quotedName(node->fragmentName));
                        break;
                    }
                    const FragmentDefinition &fragment = *found->second;
                    if (std::find(fragmentStack_.begin(),
                                  fragmentStack_.end(),
                                  node->fragmentName) !=
                        fragmentStack_.end())
                    {
                        addError("Fragment cycle detected via " +
                                 quotedName(node->fragmentName));
                        break;
                    }
                    if (fragment.hasTypeCondition &&
                        fragment.typeCondition != runtimeType)
                    {
                        break;
                    }
                    if (fragmentStack_.size() >=
                        params_.options.maxDepth)
                    {
                        addError("Fragment expansion exceeds the maximum "
                                 "depth via " +
                                 quotedName(node->fragmentName));
                        break;
                    }
                    fragmentStack_.push_back(node->fragmentName);
                    flattenRange(fragment.selectionSet.begin(),
                                 fragment.selectionSet.end(),
                                 runtimeType,
                                 outFields);
                    fragmentStack_.pop_back();
                    break;
                }
                case SelectionNode::Kind::InlineFragment:
                    if (node->hasTypeCondition &&
                        node->typeCondition != runtimeType)
                    {
                        break;
                    }
                    flattenRange(node->selectionSet.begin(),
                                 node->selectionSet.end(),
                                 runtimeType,
                                 outFields);
                    break;
            }
        }
    }
    static const SelectionNode *nodePointer(const SelectionNode &node)
    {
        return &node;
    }
    static const SelectionNode *nodePointer(
        const SelectionNode *const &node)
    {
        return node;
    }
    CompleteResult executeSelectionSet(
        const GraphQLObjectType &objectType,
        const JsonValue &source,
        const std::vector<const SelectionNode *> &selections,
        std::size_t depth)
    {
        if (depth > params_.options.maxDepth)
        {
            addError("Execution depth exceeds the maximum depth");
            return CompleteResult{JsonValue{nullptr}, false, false};
        }
        std::vector<const SelectionNode *> flatFields;
        flattenRange(selections.begin(),
                     selections.end(),
                     objectType.name,
                     flatFields);
        struct MergedField
        {
            std::string_view responseName;
            std::string_view fieldName;
            const SelectionNode *first{nullptr};
            std::vector<const SelectionNode *> subSelections;
        };
        std::vector<MergedField> merged;
        std::unordered_map<std::string_view, std::size_t> mergedIndex;
        mergedIndex.reserve(flatFields.size());
        for (const SelectionNode *field : flatFields)
        {
            const std::string_view responseName =
                field->alias.empty() ? field->name : field->alias;
            auto found = mergedIndex.find(responseName);
            if (found != mergedIndex.end())
            {
                MergedField &existing = merged[found->second];
                if (existing.fieldName != field->name)
                {
                    addError("Conflicting fields " +
                             quotedName(responseName) +
                             " with different field names " +
                             quotedName(existing.fieldName) + " and " +
                             quotedName(field->name));
                    continue;
                }
                for (const SelectionNode &sub : field->selectionSet)
                {
                    existing.subSelections.push_back(&sub);
                }
                continue;
            }
            MergedField entry;
            entry.responseName = responseName;
            entry.fieldName = field->name;
            entry.first = field;
            for (const SelectionNode &sub : field->selectionSet)
            {
                entry.subSelections.push_back(&sub);
            }
            mergedIndex.emplace(responseName, merged.size());
            merged.push_back(std::move(entry));
        }

        JsonValue result(JsonValue::Type::Object);
        for (const MergedField &field : merged)
        {
            ++executedFields_;
            const bool overBudget =
                executedFields_ > params_.options.maxExecutedFields;
            if (overBudget && !budgetReported_)
            {
                budgetReported_ = true;
                path_.push_back(field.responseName);
                addError("Maximum executed fields exceeded");
                path_.pop_back();
            }
            const GraphQLField *fieldDef =
                (field.fieldName == "__typename" ||
                 field.fieldName == "__schema" || field.fieldName == "__type")
                    ? nullptr
                    : objectType.findField(field.fieldName);
            if (overBudget)
            {
                if (fieldDef != nullptr && fieldDef->typeRef.isNonNull())
                {
                    return CompleteResult{JsonValue{nullptr}, true, true};
                }
                result[field.responseName] = JsonValue{nullptr};
                continue;
            }
            path_.push_back(field.responseName);
            PathGuard guard(*this);

            if (field.fieldName == "__typename")
            {
                if (!field.subSelections.empty())
                {
                    addError("__typename must not have a selection of "
                             "subfields");
                }
                result[field.responseName] = JsonValue(objectType.name);
                continue;
            }
            if (field.fieldName == "__schema" ||
                field.fieldName == "__type")
            {
                addError("Introspection field " +
                         quotedName(field.fieldName) + " is not supported");
                result[field.responseName] = JsonValue{nullptr};
                continue;
            }
            if (fieldDef == nullptr)
            {
                addError("Cannot query field " +
                         quotedName(field.fieldName) + " on type " +
                         quotedName(objectType.name));
                result[field.responseName] = JsonValue{nullptr};
                continue;
            }

            JsonValue args =
                buildArguments(field.first->arguments);
            JsonValue ownedRaw{nullptr};
            const JsonValue *raw = nullptr;
            if (fieldDef->resolver)
            {
                try
                {
                    ownedRaw = fieldDef->resolver(source, args, gqlContext_);
                }
                catch (const std::exception &e)
                {
                    addError(e.what() != nullptr && e.what()[0] != '\0'
                                 ? std::string(e.what())
                                 : std::string("Resolver error"));
                    ownedRaw = JsonValue{nullptr};
                }
                catch (...)
                {
                    addError("Resolver error");
                    ownedRaw = JsonValue{nullptr};
                }
                raw = &ownedRaw;
            }
            else if (source.isObject() && source.isMember(field.fieldName))
            {
                raw = &source[field.fieldName];
            }
            else
            {
                raw = &nullValue_;
            }

            CompleteResult completed = completeValue(
                fieldDef->typeRef, *raw, field.subSelections, depth + 1,
                field.fieldName);
            if (completed.bubble && !fieldDef->typeRef.isNonNull())
            {
                completed.value = JsonValue{nullptr};
                completed.bubble = false;
            }
            if (completed.bubble)
            {
                return CompleteResult{JsonValue{nullptr},
                                      true,
                                      completed.nullErrorReported};
            }
            result[field.responseName] = std::move(completed.value);
        }
        return CompleteResult{std::move(result), false, false};
    }

    CompleteResult completeValue(
        const GraphQLTypeRef &type,
        const JsonValue &source,
        const std::vector<const SelectionNode *> &subSelections,
        std::size_t depth,
        std::string_view fieldName)
    {
        switch (type.kind)
        {
            case GraphQLTypeKind::NonNull:
            {
                if (!type.inner)
                {
                    addError("Invalid non-null type for field " +
                             quotedName(fieldName));
                    return CompleteResult{JsonValue{nullptr}, true, true};
                }
                CompleteResult inner = completeValue(
                    *type.inner, source, subSelections, depth, fieldName);
                if (inner.bubble)
                {
                    return CompleteResult{JsonValue{nullptr},
                                          true,
                                          inner.nullErrorReported};
                }
                if (inner.value.isNull())
                {
                    if (!inner.nullErrorReported)
                    {
                        addError("Cannot return null for non-nullable "
                                 "field " +
                                 quotedName(fieldName));
                    }
                    return CompleteResult{JsonValue{nullptr}, true, true};
                }
                return CompleteResult{std::move(inner.value), false, false};
            }
            case GraphQLTypeKind::List:
            {
                if (depth > params_.options.maxDepth)
                {
                    addError("Execution depth exceeds the maximum depth");
                    return CompleteResult{JsonValue{nullptr}, false, false};
                }
                if (!type.inner)
                {
                    addError("Invalid list type for field " +
                             quotedName(fieldName));
                    return CompleteResult{JsonValue{nullptr}, false, false};
                }
                if (source.isNull())
                {
                    return CompleteResult{JsonValue{nullptr}, false, false};
                }
                if (!source.isArray())
                {
                    addError("Expected a list value for field " +
                             quotedName(fieldName));
                    return CompleteResult{JsonValue{nullptr}, false, false};
                }
                JsonValue out(JsonValue::Type::Array);
                const JsonValue::Array &elements = source.elements();
                for (std::size_t i = 0; i < elements.size(); ++i)
                {
                    const int64_t pathIndex =
                        i <= static_cast<std::size_t>(
                                 (std::numeric_limits<int>::max)())
                            ? static_cast<int64_t>(i)
                            : static_cast<int64_t>(
                                  (std::numeric_limits<int>::max)());
                    path_.push_back(pathIndex);
                    PathGuard guard(*this);
                    CompleteResult element = completeValue(
                        *type.inner, elements[i], subSelections, depth + 1,
                        fieldName);
                    if (element.bubble)
                    {
                        return CompleteResult{
                            JsonValue{nullptr}, false,
                            element.nullErrorReported};
                    }
                    out.append(std::move(element.value));
                }
                return CompleteResult{std::move(out), false, false};
            }
            case GraphQLTypeKind::Named:
                return completeNamedValue(type.name,
                                          source,
                                          subSelections,
                                          depth,
                                          fieldName);
        }
        return CompleteResult{JsonValue{nullptr}, false, false};
    }

    CompleteResult completeNamedValue(
        const std::string &typeName,
        const JsonValue &source,
        const std::vector<const SelectionNode *> &subSelections,
        std::size_t depth,
        std::string_view fieldName)
    {
        if (source.isNull())
        {
            return CompleteResult{JsonValue{nullptr}, false, false};
        }
        if (isBuiltinScalar(typeName))
        {
            if (!subSelections.empty())
            {
                addError("Field " + quotedName(fieldName) + " of type " +
                         quotedName(typeName) +
                         " must not have a selection of subfields");
            }
            if (!scalarKindMatches(typeName, source))
            {
                addError("Expected type " + quotedName(typeName) +
                         " for field " + quotedName(fieldName));
                return CompleteResult{JsonValue{nullptr}, false, false};
            }
            if (typeName == "Float" && source.isIntegral())
            {
                return CompleteResult{JsonValue(source.asDouble()),
                                      false,
                                      false};
            }
            if (typeName == "Int" && !source.isUInt64() && !source.isUInt())
            {
                return CompleteResult{JsonValue(source.asInt64()),
                                      false,
                                      false};
            }
            return CompleteResult{JsonValue(source), false, false};
        }
        if (const auto *enumValues = schema_.findEnum(typeName))
        {
            if (!source.isString())
            {
                addError("Expected enum type " + quotedName(typeName) +
                         " for field " + quotedName(fieldName));
                return CompleteResult{JsonValue{nullptr}, false, false};
            }
            if (!enumValues->empty())
            {
                const std::string text = source.asString();
                if (std::find(enumValues->begin(),
                              enumValues->end(),
                              text) == enumValues->end())
                {
                    addError("Enum " + quotedName(typeName) +
                             " does not include value " + quotedName(text));
                    return CompleteResult{JsonValue{nullptr}, false, false};
                }
            }
            return CompleteResult{JsonValue(source), false, false};
        }
        const GraphQLObjectType *objectType = schema_.findType(typeName);
        if (objectType == nullptr)
        {
            addError("Unknown type " + quotedName(typeName) + " for field " +
                     quotedName(fieldName));
            return CompleteResult{JsonValue{nullptr}, false, false};
        }
        if (!source.isObject())
        {
            addError("Expected object of type " + quotedName(typeName) +
                     " for field " + quotedName(fieldName));
            return CompleteResult{JsonValue{nullptr}, false, false};
        }
        if (subSelections.empty())
        {
            addError("Field " + quotedName(fieldName) + " of type " +
                     quotedName(typeName) +
                     " must have a selection of subfields");
            return CompleteResult{JsonValue{nullptr}, false, false};
        }
        return executeSelectionSet(*objectType, source, subSelections,
                                   depth);
    }

    const GraphQLSchema &schema_;
    const GraphQLExecuteParams &params_;
    GraphQLContext gqlContext_;
    const OperationDefinition *selectedOperation_{nullptr};
    std::map<std::string_view,
             const FragmentDefinition *,
             std::less<>>
        fragments_;
    std::map<std::string_view,
             std::shared_ptr<const JsonValue>,
             std::less<>>
        variables_;
    JsonValue errors_{JsonValue::Type::Array};
    bool truncatedErrors_{false};
    bool budgetReported_{false};
    std::size_t executedFields_{0};
    std::vector<PathElement> path_;
    std::vector<std::string_view> fragmentStack_;
    JsonValue nullValue_{nullptr};
};

JsonValue makeErrorObject(std::string message)
{
    JsonValue error(JsonValue::Type::Object);
    error["message"] = JsonValue(std::move(message));
    return error;
}
void lineAndColumn(std::string_view source,
                   std::size_t pos,
                   std::size_t &line,
                   std::size_t &column)
{
    line = 1;
    std::size_t lineStart = 0;
    const std::size_t limit = (std::min)(pos, source.size());
    for (std::size_t i = 0; i < limit; ++i)
    {
        if (source[i] == '\n')
        {
            ++line;
            lineStart = i + 1;
        }
    }
    column = pos - lineStart + 1;
}

}

GraphQLSchema::ExecuteOutcome GraphQLSchema::executeDetailed(
    std::string_view query, const GraphQLExecuteParams &params) const
{
    ExecuteOutcome outcome;
    if (query.size() > params.options.maxQueryBytes)
    {
        JsonValue response(JsonValue::Type::Object);
        response["data"] = JsonValue{nullptr};
        JsonValue errors(JsonValue::Type::Array);
        errors.append(makeErrorObject(
            "Query exceeds the maximum size of " +
            std::to_string(params.options.maxQueryBytes) + " bytes"));
        response["errors"] = std::move(errors);
        outcome.response = std::move(response);
        outcome.requestError = true;
        return outcome;
    }

    Document document;
    Parser parser(query, params.options.maxDepth);
    if (!parser.parseDocument(document))
    {
        const ParseErrorInfo &info = parser.errorInfo();
        std::size_t line = 1;
        std::size_t column = 1;
        lineAndColumn(query, info.pos, line, column);
        JsonValue error(JsonValue::Type::Object);
        error["message"] =
            JsonValue(info.message + " (line " + std::to_string(line) +
                      ", column " + std::to_string(column) + ")");
        JsonValue locations(JsonValue::Type::Array);
        JsonValue location(JsonValue::Type::Object);
        location["line"] = JsonValue(line);
        location["column"] = JsonValue(column);
        locations.append(std::move(location));
        error["locations"] = std::move(locations);
        JsonValue response(JsonValue::Type::Object);
        response["data"] = JsonValue{nullptr};
        JsonValue errors(JsonValue::Type::Array);
        errors.append(std::move(error));
        response["errors"] = std::move(errors);
        outcome.response = std::move(response);
        outcome.requestError = true;
        return outcome;
    }
    const OperationDefinition *operation = nullptr;
    std::string selectionError;
    if (!params.operationName.empty())
    {
        for (const OperationDefinition &candidate : document.operations)
        {
            if (candidate.name == params.operationName)
            {
                operation = &candidate;
                break;
            }
        }
        if (operation == nullptr)
        {
            selectionError = "Unknown operation named " +
                             quotedName(params.operationName);
        }
    }
    else if (document.operations.size() == 1)
    {
        operation = &document.operations[0];
    }
    else
    {
        selectionError =
            "Must provide operation name if query contains multiple "
            "operations";
    }
    if (operation == nullptr)
    {
        JsonValue response(JsonValue::Type::Object);
        response["data"] = JsonValue{nullptr};
        JsonValue errors(JsonValue::Type::Array);
        errors.append(makeErrorObject(std::move(selectionError)));
        response["errors"] = std::move(errors);
        outcome.response = std::move(response);
        outcome.requestError = true;
        return outcome;
    }
    if (operation->isSubscription)
    {
        JsonValue response(JsonValue::Type::Object);
        response["data"] = JsonValue{nullptr};
        JsonValue errors(JsonValue::Type::Array);
        errors.append(makeErrorObject(
            "Subscriptions are not supported by this GraphQL executor"));
        response["errors"] = std::move(errors);
        outcome.response = std::move(response);
        outcome.requestError = true;
        return outcome;
    }

    const std::string &rootTypeName =
        operation->kind == GraphQLOperationKind::Mutation ? mutationType_
                                                          : queryType_;
    const GraphQLObjectType *rootType = findType(rootTypeName);
    if (rootType == nullptr)
    {
        JsonValue response(JsonValue::Type::Object);
        response["data"] = JsonValue{nullptr};
        JsonValue errors(JsonValue::Type::Array);
        errors.append(makeErrorObject("Schema has no root type " +
                                      quotedName(rootTypeName) +
                                      " for this operation"));
        response["errors"] = std::move(errors);
        outcome.response = std::move(response);
        outcome.requestError = true;
        return outcome;
    }

    Executor executor(*this, document, params);
    executor.setOperation(*operation);
    if (executor.coerceVariables())
    {
        JsonValue response(JsonValue::Type::Object);
        response["data"] = JsonValue{nullptr};
        response["errors"] = executor.takeErrors();
        outcome.response = std::move(response);
        outcome.requestError = true;
        return outcome;
    }

    Executor::CompleteResult completed = executor.executeOperation(*rootType);
    JsonValue response(JsonValue::Type::Object);
    response["data"] = completed.bubble
                           ? JsonValue{nullptr}
                           : std::move(completed.value);
    if (executor.hasErrors())
    {
        response["errors"] = executor.takeErrors();
    }
    outcome.response = std::move(response);
    outcome.requestError = false;
    return outcome;
}

JsonValue GraphQLSchema::execute(std::string_view query,
                                 const GraphQLExecuteParams &params) const
{
    return executeDetailed(query, params).response;
}

JsonValue GraphQLSchema::execute(std::string_view query,
                                 const JsonValue &variables,
                                 std::string_view operationName) const
{
    GraphQLExecuteParams params;
    params.variables = variables.isNull() ? nullptr : &variables;
    params.operationName = operationName;
    return executeDetailed(query, params).response;
}
namespace
{

std::string_view trimLeftView(std::string_view text)
{
    while (!text.empty() &&
           (text.front() == ' ' || text.front() == '\t' ||
            text.front() == '\n' || text.front() == '\r'))
    {
        text.remove_prefix(1);
    }
    return text;
}

// Determines the kind of operation a query would execute, mirroring
// the operation-selection logic of GraphQLSchema::executeDetailed.
// Returns nullopt when the document does not parse or no operation
// matches; executeDetailed() then reports the precise error itself.
// Used by the HTTP handler for CSRF hardening: callers only need the
// answer for texts that contain the "mutation" keyword, so the extra
// parse is never paid for query-only traffic.
std::optional<GraphQLOperationKind> preCheckOperationKind(
    std::string_view query,
    std::string_view operationName,
    std::size_t maxDepth)
{
    Parser parser(query, maxDepth);
    Document document;
    if (!parser.parseDocument(document))
        return std::nullopt;
    const OperationDefinition *operation = nullptr;
    if (!operationName.empty())
    {
        for (const OperationDefinition &candidate : document.operations)
        {
            if (candidate.name == operationName)
            {
                operation = &candidate;
                break;
            }
        }
    }
    else if (document.operations.size() == 1)
    {
        operation = &document.operations[0];
    }
    if (operation == nullptr)
        return std::nullopt;
    return operation->kind;
}

GraphQLHttpHandler makeHandlerWithSchema(
    std::shared_ptr<const GraphQLSchema> schema,
    GraphQLExecutionOptions options)
{
    return [schema, options](const HttpRequestPtr &req,
                             std::function<void(const HttpResponsePtr &)> &&
                                 callback) {
        auto respond = [&callback](JsonValue body, HttpStatusCode status) {
            auto response =
                HttpResponse::newHttpJsonResponse(std::move(body));
            response->setStatusCode(status);
            callback(response);
        };
        auto respondError = [&respond](const std::string &message,
                                       HttpStatusCode status) {
            JsonValue body(JsonValue::Type::Object);
            body["data"] = JsonValue{nullptr};
            JsonValue errors(JsonValue::Type::Array);
            errors.append(makeErrorObject(message));
            body["errors"] = std::move(errors);
            respond(std::move(body), status);
        };

        if (!schema)
        {
            respondError("GraphQL schema is not configured",
                         k500InternalServerError);
            return;
        }

        GraphQLExecuteParams params;
        params.options = options;
        params.context.request = req;
        std::string queryStorage;
        std::string operationNameStorage;
        std::string_view query;
        JsonValue variablesStorage{nullptr};
        bool haveVariablesStorage = false;
        std::shared_ptr<JsonValue> envelopeHolder;

        auto parseVariablesText = [&](std::string_view variablesText,
                                      bool present) -> bool {
            if (!present || variablesText.empty())
            {
                return true;
            }
            JsonValue parsed{nullptr};
            std::string parseError;
            if (!JsonValue::tryParse(variablesText, parsed, &parseError) ||
                !parsed.isObject())
            {
                respondError("Invalid \"variables\": expected a JSON "
                             "object",
                             k400BadRequest);
                return false;
            }
            variablesStorage = std::move(parsed);
            haveVariablesStorage = true;
            return true;
        };

        if (req->method() == HttpMethod::Get)
        {
            const std::string &queryParameter = req->getParameter("query");
            if (queryParameter.empty())
            {
                respondError("Missing \"query\" parameter", k400BadRequest);
                return;
            }
            query = std::string_view(queryParameter.data(),
                                     queryParameter.size());
            const std::string &operationNameParameter =
                req->getParameter("operationName");
            params.operationName =
                std::string_view(operationNameParameter.data(),
                                 operationNameParameter.size());
            const std::string &variablesParameter =
                req->getParameter("variables");
            if (!variablesParameter.empty() &&
                !parseVariablesText(
                    std::string_view(variablesParameter.data(),
                                     variablesParameter.size()),
                    true))
            {
                return;
            }
            if (haveVariablesStorage)
            {
                params.variables = &variablesStorage;
            }
        }
        else
        {
            std::shared_ptr<JsonValue> envelope = req->getJsonObject();
            if (!envelope)
            {
                const std::string_view body = req->body();
                JsonValue parsed{nullptr};
                std::string parseError;
                if (!body.empty() &&
                    JsonValue::tryParse(body, parsed, &parseError) &&
                    parsed.isObject())
                {
                    envelope = std::make_shared<JsonValue>(std::move(parsed));
                    envelopeHolder = envelope;
                }
                else if (!trimLeftView(body).empty())
                {
                    query = body;
                    const std::string &variablesParameter =
                        req->getParameter("variables");
                    if (!variablesParameter.empty() &&
                        !parseVariablesText(
                            std::string_view(variablesParameter.data(),
                                             variablesParameter.size()),
                            true))
                    {
                        return;
                    }
                    if (haveVariablesStorage)
                    {
                        params.variables = &variablesStorage;
                    }
                    const std::string &operationNameParameter =
                        req->getParameter("operationName");
                    params.operationName =
                        std::string_view(operationNameParameter.data(),
                                         operationNameParameter.size());
                }
            }
            if (!envelope && query.empty())
            {
                respondError("Request body must be a GraphQL JSON object "
                             "with a \"query\" string",
                             k400BadRequest);
                return;
            }
            if (envelope)
            {
                envelopeHolder = envelope;
                if (!envelope->isObject() || !envelope->isMember("query") ||
                    !(*envelope)["query"].isString())
                {
                    respondError("Request body must be a GraphQL JSON "
                                 "object with a \"query\" string",
                                 k400BadRequest);
                    return;
                }
                queryStorage = (*envelope)["query"].asString();
                query = std::string_view(queryStorage.data(),
                                         queryStorage.size());
                if (envelope->isMember("variables"))
                {
                    const JsonValue &variables = (*envelope)["variables"];
                    if (variables.isObject())
                    {
                        params.variables = &variables;
                    }
                    else if (!variables.isNull())
                    {
                        respondError("Request \"variables\" must be a JSON "
                                     "object",
                                     k400BadRequest);
                        return;
                    }
                }
                if (envelope->isMember("operationName"))
                {
                    const JsonValue &operationName =
                        (*envelope)["operationName"];
                    if (operationName.isString())
                    {
                        operationNameStorage = operationName.asString();
                        params.operationName = std::string_view(
                            operationNameStorage.data(),
                            operationNameStorage.size());
                    }
                    else if (!operationName.isNull())
                    {
                        respondError("Request \"operationName\" must be a "
                                     "string",
                                     k400BadRequest);
                        return;
                    }
                }
            }
        }

        if (query.empty())
        {
            respondError("Missing GraphQL query", k400BadRequest);
            return;
        }

        // CSRF hardening: a browser can issue GET requests and "simple"
        // POSTs (text/plain, form-encoded, or no Content-Type) to this
        // endpoint cross-site without a preflight, so mutations must
        // not run there. Mutations are only accepted over POST with
        // Content-Type: application/json, which forces a preflight.
        // The keyword pre-filter keeps query-only traffic free of the
        // extra parse; preCheckOperationKind() returns nullopt for
        // unparsable documents and lets executeDetailed() report the
        // real parse error.
        if (query.find("mutation") != std::string_view::npos)
        {
            const auto operationKind = preCheckOperationKind(
                query, params.operationName, options.maxDepth);
            if (operationKind &&
                *operationKind == GraphQLOperationKind::Mutation)
            {
                const bool isPost = req->method() == HttpMethod::Post;
                const bool jsonPost =
                    isPost &&
                    req->getContentType() == CT_APPLICATION_JSON;
                if (!jsonPost)
                {
                    respondError(
                        isPost
                            ? "Mutations require "
                              "Content-Type: application/json"
                            : "Mutations are not allowed over GET",
                        isPost ? k415UnsupportedMediaType
                               : k405MethodNotAllowed);
                    return;
                }
            }
        }

        GraphQLSchema::ExecuteOutcome outcome =
            schema->executeDetailed(query, params);
        respond(std::move(outcome.response),
                outcome.requestError ? k400BadRequest : k200OK);
    };
}

}

GraphQLHttpHandler makeGraphQLHandler(
    std::shared_ptr<const GraphQLSchema> schema,
    GraphQLExecutionOptions options)
{
    if (!schema)
    {
        throw std::invalid_argument(
            "makeGraphQLHandler requires a non-null schema");
    }
    return makeHandlerWithSchema(std::move(schema), options);
}

GraphQLHttpHandler makeGraphQLHandler(GraphQLSchema schema,
                                      GraphQLExecutionOptions options)
{
    return makeGraphQLHandler(
        std::make_shared<const GraphQLSchema>(std::move(schema)),
        options);
}
GraphQLClient::GraphQLClient(HttpClientPtr client)
    : GraphQLClient(std::move(client), std::string("/graphql"))
{
}

GraphQLClient::GraphQLClient(HttpClientPtr client, std::string path)
    : client_(std::move(client)),
      path_(path.empty() ? std::string("/graphql") : std::move(path))
{
    if (!client_)
    {
        throw std::invalid_argument("GraphQLClient requires a non-null "
                                    "HttpClient");
    }
}

HttpRequestPtr GraphQLClient::buildRequest(
    std::string query,
    const JsonValue &variables,
    std::string_view operationName) const
{
    JsonValue body(JsonValue::Type::Object);
    body["query"] = JsonValue(std::move(query));
    if (!variables.isNull())
    {
        body["variables"] = variables;
    }
    if (!operationName.empty())
    {
        body["operationName"] = JsonValue(std::string(operationName));
    }
    HttpRequestPtr request = HttpRequest::newHttpJsonRequest(body);
    request->setPath(path_);
    return request;
}

void GraphQLClient::execute(std::string query,
                            JsonValue variables,
                            Callback callback,
                            double timeout)
{
    execute(std::move(query),
            std::move(variables),
            std::string_view{},
            std::move(callback),
            timeout);
}

void GraphQLClient::execute(std::string query,
                            JsonValue variables,
                            std::string_view operationName,
                            Callback callback,
                            double timeout)
{
    if (!callback)
    {
        return;
    }
    HttpRequestPtr request =
        buildRequest(std::move(query), variables, operationName);
    client_->sendRequest(
        request,
        [callback = std::move(callback)](ReqResult result,
                                         const HttpResponsePtr &response) {
            if (result == ReqResult::Ok && response &&
                response->getJsonObject())
            {
                callback(result, *response->getJsonObject());
            }
            else
            {
                callback(result, JsonValue{nullptr});
            }
        },
        timeout);
}

void GraphQLClient::execute(std::string query,
                            Callback callback,
                            double timeout)
{
    execute(std::move(query),
            JsonValue{nullptr},
            std::string_view{},
            std::move(callback),
            timeout);
}

#ifdef __cpp_impl_coroutine
Task<JsonValue> GraphQLClient::executeCoro(std::string query,
                                           JsonValue variables,
                                           double timeout)
{
    return executeCoro(std::move(query),
                       std::move(variables),
                       std::string_view{},
                       timeout);
}

Task<JsonValue> GraphQLClient::executeCoro(std::string query,
                                           JsonValue variables,
                                           std::string_view operationName,
                                           double timeout)
{
    HttpRequestPtr request =
        buildRequest(std::move(query), variables, operationName);
    HttpResponsePtr response =
        co_await client_->sendRequestCoro(request, timeout);
    if (!response || !response->getJsonObject())
    {
        throw std::runtime_error(
            "GraphQL response body is not a JSON object");
    }
    co_return *response->getJsonObject();
}
#endif

}
}
