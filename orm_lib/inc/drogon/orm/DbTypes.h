#pragma once

namespace drogon
{
namespace orm
{
class DefaultValue
{
};

namespace internal
{
enum FieldType
{
    MySqlTiny,
    MySqlShort,
    MySqlLong,
    MySqlLongLong,
    MySqlNull,
    MySqlString,
    DrogonDefaultValue,
    MySqlUTiny,
    MySqlUShort,
    MySqlULong,
    MySqlULongLong,
};

}
}
}
