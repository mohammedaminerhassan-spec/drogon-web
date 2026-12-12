#!/usr/bin/env bash
CLANG_FORMAT=${CLANG_FORMAT:-clang-format}
$CLANG_FORMAT --version
if [[ ! $($CLANG_FORMAT --version) =~ "version 17" ]]; then
    echo "Error: clang-format version must be 17"
    exit 1
fi

find lib orm_lib nosql_lib drogon_ctl trantor -name *.h -o -name *.cc -exec dos2unix {} \;
find lib orm_lib nosql_lib drogon_ctl trantor -name *.h -o -name *.cc|xargs $CLANG_FORMAT -i -style=file
