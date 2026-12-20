#pragma once

#include "../ResultImpl.h"
#include <ultrantor/utils/Logger.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mysql.h>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace drogon
{
namespace orm
{

inline SqlType mysqlTypeToSql(enum enum_field_types type,
                              unsigned int flags,
                              unsigned int length)
{
    switch (type)
    {
        case MYSQL_TYPE_TINY:
            return length == 1 ? SqlType::Bool : SqlType::Int;

        case MYSQL_TYPE_SHORT:
        case MYSQL_TYPE_INT24:
        case MYSQL_TYPE_LONG:
        case MYSQL_TYPE_LONGLONG:
            return SqlType::Int;

        case MYSQL_TYPE_BIT:
            return length == 1 ? SqlType::Bool : SqlType::Bit;

        case MYSQL_TYPE_FLOAT:
            return SqlType::Float;

        case MYSQL_TYPE_DOUBLE:
            return SqlType::Double;

        case MYSQL_TYPE_DECIMAL:
        case MYSQL_TYPE_NEWDECIMAL:
            return SqlType::Decimal;

        case MYSQL_TYPE_VARCHAR:
        case MYSQL_TYPE_VAR_STRING:
        case MYSQL_TYPE_STRING:
            return (flags & BINARY_FLAG) ? SqlType::Binary : SqlType::String;

        case MYSQL_TYPE_TINY_BLOB:
        case MYSQL_TYPE_BLOB:
        case MYSQL_TYPE_MEDIUM_BLOB:
        case MYSQL_TYPE_LONG_BLOB:
            return (flags & BINARY_FLAG) ? SqlType::Binary : SqlType::String;

        case MYSQL_TYPE_DATE:
            return SqlType::Date;

        case MYSQL_TYPE_TIME:
#ifdef MYSQL_TYPE_TIME2
        case MYSQL_TYPE_TIME2:
#endif
            return SqlType::Time;

        case MYSQL_TYPE_YEAR:
            return SqlType::Year;

        case MYSQL_TYPE_DATETIME:
#ifdef MYSQL_TYPE_DATETIME2
        case MYSQL_TYPE_DATETIME2:
#endif
            return SqlType::DateTime;

        case MYSQL_TYPE_TIMESTAMP:
#ifdef MYSQL_TYPE_TIMESTAMP2
        case MYSQL_TYPE_TIMESTAMP2:
#endif
            return SqlType::Timestamp;

        case MYSQL_TYPE_JSON:
            return SqlType::Json;

        case MYSQL_TYPE_ENUM:
        case MYSQL_TYPE_SET:
            return SqlType::String;

        case MYSQL_TYPE_GEOMETRY:
            return SqlType::Geometry;

        default:
            return SqlType::Unknown;
    }
}

inline const char *mysqlFieldTypeToName(enum enum_field_types type,
                                        unsigned int flags)
{
    switch (type)
    {
        case MYSQL_TYPE_TINY:
            return "TINYINT";

        case MYSQL_TYPE_SHORT:
            return "SMALLINT";

        case MYSQL_TYPE_INT24:
            return "MEDIUMINT";

        case MYSQL_TYPE_LONG:
            return "INT";

        case MYSQL_TYPE_LONGLONG:
            return "BIGINT";

        case MYSQL_TYPE_BIT:
            return "BIT";

        case MYSQL_TYPE_FLOAT:
            return "FLOAT";

        case MYSQL_TYPE_DOUBLE:
            return "DOUBLE";

        case MYSQL_TYPE_DECIMAL:
        case MYSQL_TYPE_NEWDECIMAL:
            return "DECIMAL";

        case MYSQL_TYPE_VAR_STRING:
        case MYSQL_TYPE_VARCHAR:
            return (flags & BINARY_FLAG) ? "VARBINARY" : "VARCHAR";

        case MYSQL_TYPE_STRING:
            return (flags & BINARY_FLAG) ? "BINARY" : "CHAR";

        case MYSQL_TYPE_TINY_BLOB:
            return (flags & BINARY_FLAG) ? "TINYBLOB" : "TINYTEXT";

        case MYSQL_TYPE_BLOB:
            return (flags & BINARY_FLAG) ? "BLOB" : "TEXT";

        case MYSQL_TYPE_MEDIUM_BLOB:
            return (flags & BINARY_FLAG) ? "MEDIUMBLOB" : "MEDIUMTEXT";

        case MYSQL_TYPE_LONG_BLOB:
            return (flags & BINARY_FLAG) ? "LONGBLOB" : "LONGTEXT";

        case MYSQL_TYPE_DATE:
            return "DATE";

        case MYSQL_TYPE_TIME:
#ifdef MYSQL_TYPE_TIME2
        case MYSQL_TYPE_TIME2:
#endif
            return "TIME";

        case MYSQL_TYPE_YEAR:
            return "YEAR";

        case MYSQL_TYPE_DATETIME:
#ifdef MYSQL_TYPE_DATETIME2
        case MYSQL_TYPE_DATETIME2:
#endif
            return "DATETIME";

        case MYSQL_TYPE_TIMESTAMP:
#ifdef MYSQL_TYPE_TIMESTAMP2
        case MYSQL_TYPE_TIMESTAMP2:
#endif
            return "TIMESTAMP";

        case MYSQL_TYPE_JSON:
            return "JSON";

        case MYSQL_TYPE_ENUM:
            return "ENUM";

        case MYSQL_TYPE_SET:
            return "SET";

        case MYSQL_TYPE_GEOMETRY:
            return "GEOMETRY";

        case MYSQL_TYPE_NULL:
            return "NULL";

        default:
            return "UNKNOWN";
    }
}

class MysqlResultImpl : public ResultImpl
{
  public:
    struct FieldInfo
    {
        std::string name;
        enum enum_field_types type{MYSQL_TYPE_NULL};
        unsigned int flags{0};
        unsigned long length{0};
        unsigned int decimals{0};
    };
    struct OwnedData
    {
        struct Cell
        {
            size_t offset{0};
            uint32_t length{0};
            bool isNull{true};
        };
        std::string arena;
        std::vector<Cell> cells;
        void appendNull()
        {
            cells.push_back(Cell{});
        }
        void appendBytes(const char *data, size_t len)
        {
            const size_t offset = arena.size();
            if (len > 0)
            {
                arena.append(data, len);
            }
            arena.push_back('\0');
            cells.push_back(Cell{offset, static_cast<uint32_t>(len), false});
        }
    };

    MysqlResultImpl(std::shared_ptr<MYSQL_RES> r,
                    SizeType affectedRows,
                    unsigned long long insertId) noexcept
        : result_(std::move(r)),
          rowsNumber_(result_ ? mysql_num_rows(result_.get()) : 0),
          fieldsNumber_(result_ ? mysql_num_fields(result_.get()) : 0),
          affectedRows_(affectedRows),
          insertId_(insertId)
    {
        const MYSQL_FIELD *fieldArray =
            result_ ? mysql_fetch_fields(result_.get()) : nullptr;
        if (fieldArray && fieldsNumber_ > 0)
        {
            std::vector<FieldInfo> fields;
            fields.reserve(fieldsNumber_);
            for (RowSizeType i = 0; i < fieldsNumber_; ++i)
            {
                const MYSQL_FIELD &f = fieldArray[i];
                fields.push_back(FieldInfo{f.name ? f.name : "",
                                           f.type,
                                           f.flags,
                                           f.length,
                                           f.decimals});
            }
            meta_ = buildMeta(std::move(fields));
        }

        if (size() > 0)
        {
            rowPtrs_.reserve(rowsNumber_);
            if (fieldsNumber_ > 0 &&
                rowsNumber_ <=
                    static_cast<SizeType>(-1) / fieldsNumber_)
            {
                rowLengths_.reserve(
                    static_cast<size_t>(rowsNumber_) * fieldsNumber_);
            }
            MYSQL_ROW row;
            while ((row = mysql_fetch_row(result_.get())) != NULL)
            {
                rowPtrs_.push_back(row);
                const unsigned long *lengths =
                    mysql_fetch_lengths(result_.get());
                rowLengths_.insert(rowLengths_.end(),
                                   lengths,
                                   lengths + fieldsNumber_);
            }
        }
    }
    struct PreparedMeta
    {
        std::vector<FieldInfo> fields;
        std::vector<std::string> fieldNames;
        std::vector<ColumnMeta> columnMetas;
        std::shared_ptr<detail::ColumnIndexMap> fieldsMap;
    };
    static std::shared_ptr<const PreparedMeta> buildMeta(
        std::vector<FieldInfo> fields);

    MysqlResultImpl(
        std::shared_ptr<const PreparedMeta> meta,
        OwnedData rows,
        SizeType affectedRows,
        unsigned long long insertId) noexcept
        : rowsNumber_(!meta || meta->fields.empty()
                          ? 0
                          : rows.cells.size() / meta->fields.size()),
          meta_(std::move(meta)),
          fieldsNumber_(meta_ ? meta_->fields.size() : 0),
          affectedRows_(affectedRows),
          insertId_(insertId),
          ownedData_(std::move(rows)),
          owned_(true)
    {
    }

    SizeType size() const noexcept override;
    RowSizeType columns() const noexcept override;
    const char *columnName(RowSizeType number) const override;
    SizeType affectedRows() const noexcept override;
    RowSizeType columnNumber(const char colName[]) const override;
    const char *getValue(SizeType row, RowSizeType column) const override;
    bool isNull(SizeType row, RowSizeType column) const override;
    FieldSizeType getLength(SizeType row, RowSizeType column) const override;
    unsigned long long insertId() const noexcept override;
    const ColumnMeta &columnMeta(SizeType column) const override;

  private:
    const std::shared_ptr<MYSQL_RES> result_;
    const Result::SizeType rowsNumber_;
    std::shared_ptr<const PreparedMeta> meta_;
    const Result::RowSizeType fieldsNumber_;
    const SizeType affectedRows_;
    const unsigned long long insertId_;
    std::vector<char **> rowPtrs_;
    std::vector<unsigned long> rowLengths_;
    OwnedData ownedData_;
    bool owned_{false};
};

inline std::shared_ptr<const MysqlResultImpl::PreparedMeta>
MysqlResultImpl::buildMeta(std::vector<FieldInfo> fields)
{
    auto meta = std::make_shared<PreparedMeta>();
    meta->fields = fields;
    meta->fieldNames.reserve(fields.size());
    for (const auto &f : fields)
    {
        meta->fieldNames.push_back(f.name);
    }
    if (!fields.empty())
    {
        meta->columnMetas.resize(fields.size());
        meta->fieldsMap = std::make_shared<detail::ColumnIndexMap>();
        meta->fieldsMap->reserve(fields.size() * 2);
        for (size_t i = 0; i < fields.size(); ++i)
        {
            const FieldInfo &f = fields[i];
            auto &columnMeta = meta->columnMetas[i];
            columnMeta.type = mysqlTypeToSql(f.type, f.flags, f.length);
            const char *typeName = mysqlFieldTypeToName(f.type, f.flags);
            columnMeta.nativeType = typeName ? typeName : "UNKNOWN";
            columnMeta.nullable = !(f.flags & NOT_NULL_FLAG);
            columnMeta.unsigned_ = (f.flags & UNSIGNED_FLAG) != 0;
            if (f.type == MYSQL_TYPE_VARCHAR ||
                f.type == MYSQL_TYPE_VAR_STRING ||
                f.type == MYSQL_TYPE_STRING || f.type == MYSQL_TYPE_BLOB ||
                f.type == MYSQL_TYPE_TINY_BLOB ||
                f.type == MYSQL_TYPE_MEDIUM_BLOB ||
                f.type == MYSQL_TYPE_LONG_BLOB || f.type == MYSQL_TYPE_BIT)
            {
                columnMeta.length = static_cast<int64_t>(f.length);
            }
            if (f.type == MYSQL_TYPE_DECIMAL ||
                f.type == MYSQL_TYPE_NEWDECIMAL)
            {
                columnMeta.scale = static_cast<int>(f.decimals);
                const unsigned int displayWidth = f.length;
                const unsigned int signWidth =
                    (f.flags & UNSIGNED_FLAG) ? 0U : 1U;
                const unsigned int decimalPointWidth =
                    f.decimals > 0 ? 1U : 0U;
                const unsigned int overhead = signWidth + decimalPointWidth;
                if (displayWidth >= overhead + f.decimals)
                {
                    columnMeta.precision =
                        static_cast<int>(displayWidth - overhead);
                }
            }

            meta->fieldsMap->emplace(f.name, i);
        }
    }
    return meta;
}

}
}
