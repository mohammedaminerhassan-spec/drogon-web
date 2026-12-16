#include <drogon/orm/Field.h>
#include <drogon/utils/Utilities.h>
#include <ultrantor/utils/Logger.h>
#include <stdlib.h>

using namespace drogon::orm;

namespace
{

// Decodes a PostgreSQL bytea value in "escape" output format
// (bytea_output=escape, the non-default): printable bytes verbatim, \'
// and \\ as escapes, non-printable bytes as a backslash followed by up
// to three octal digits. Lenient: a backslash that does not introduce a
// valid escape is passed through verbatim. Without this, escape-format
// values (which do not start with the "\x" hex prefix) decoded to an
// empty string.
std::string decodeByteaEscaped(std::string_view sv)
{
    std::string out;
    out.reserve(sv.size());
    for (size_t i = 0; i < sv.size(); ++i)
    {
        if (sv[i] != '\\')
        {
            out.push_back(sv[i]);
            continue;
        }
        if (i + 1 >= sv.size())
        {
            out.push_back('\\');
            break;
        }
        const char next = sv[i + 1];
        if (next == '\'' || next == '\\')
        {
            out.push_back(next);
            i += 1;
            continue;
        }
        if (next >= '0' && next <= '7')
        {
            unsigned value = static_cast<unsigned>(next - '0');
            size_t digits = 1;
            while (digits < 3 && i + 1 + digits < sv.size() &&
                   sv[i + 1 + digits] >= '0' && sv[i + 1 + digits] <= '7')
            {
                value = value * 8 +
                        static_cast<unsigned>(sv[i + 1 + digits] - '0');
                ++digits;
            }
            out.push_back(static_cast<char>(value & 0xFF));
            i += digits;
            continue;
        }
        // Not a valid escape sequence: keep the backslash verbatim.
        out.push_back('\\');
    }
    return out;
}

}  // namespace

Field::Field(const Row &row, Row::SizeType columnNum) noexcept
    : row_(Result::SizeType(row.index_)),
      column_((long)columnNum),
      result_(row.result_)
{
}

const char *Field::name() const
{
    return result_.columnName(column_);
}

bool Field::isNull() const
{
    return result_.isNull(row_, column_);
}

template <>
std::string Field::as<std::string>() const
{
    if (result_.oid(column_) != 17)
    {
        auto data_ = result_.getValue(row_, column_);
        auto dataLength_ = result_.getLength(row_, column_);
        return data_ != nullptr ? std::string(data_, dataLength_)
                                 : std::string{};
    }
    else
    {
        auto sv = as<std::string_view>();
        if (sv.length() >= 2 && sv[0] == '\\' && sv[1] == 'x')
            return utils::hexToBinaryString(sv.data() + 2, sv.length() - 2);
        // bytea_output=escape: the value is the escaped text itself.
        return decodeByteaEscaped(sv);
    }
}

template <>
const char *Field::as<const char *>() const
{
    auto data_ = result_.getValue(row_, column_);
    return data_;
}

template <>
char *Field::as<char *>() const
{
    auto data_ = result_.getValue(row_, column_);
    return (char *)data_;
}

template <>
std::vector<char> Field::as<std::vector<char>>() const
{
    if (result_.oid(column_) != 17)
    {
        char *first = (char *)result_.getValue(row_, column_);
        if (first == nullptr)
        {
            return std::vector<char>();
        }
        char *last = first + result_.getLength(row_, column_);
        return std::vector<char>(first, last);
    }
    else
    {
        auto sv = as<std::string_view>();
        if (sv.length() >= 2 && sv[0] == '\\' && sv[1] == 'x')
            return utils::hexToBinaryVector(sv.data() + 2, sv.length() - 2);
        // bytea_output=escape: the value is the escaped text itself.
        const std::string decoded = decodeByteaEscaped(sv);
        return std::vector<char>(decoded.begin(), decoded.end());
    }
}

const char *Field::c_str() const
{
    return as<const char *>();
}
