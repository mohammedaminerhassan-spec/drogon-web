# Examples

Small, buildable programs that use only the public framework API.
Examples are **not** built by default and have no CI job (documented
cost choice: the default and benchmark builds stay lean). Build them
explicitly:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_STANDARD=20 \
      -DDROGON_BUILD_EXAMPLES=ON
cmake --build build --parallel --target crud_smoke
```

## crud_smoke

Minimal JSON CRUD over an in-memory store (`crud_smoke/main.cc`).
Handlers use only `registerHandler`, `HttpRequest::getJsonObject()` /
`getParameter()`, and `HttpResponse::newHttpJsonResponse()` /
`setStatusCode()`.

```bash
./build/examples/crud_smoke 8080 &

curl -s -X POST localhost:8080/items -H 'Content-Type: application/json' \
     -d '{"name":"apple","qty":3}'        # 201 {"id":1,"name":"apple","qty":3}
curl -s localhost:8080/items               # 200 [{...}]
curl -s 'localhost:8080/item?id=1'         # 200 {...}
curl -s -X PUT localhost:8080/item -H 'Content-Type: application/json' \
     -d '{"id":1,"qty":5}'                 # 200 {"id":1,"name":"apple","qty":5}
curl -s -o /dev/null -w '%{http_code}\n' -X DELETE 'localhost:8080/item?id=1'
                                           # 204
kill %1
```

The store is process-local (no database) and mutex-guarded, since
handlers may run on IO threads. This is a starting point for your own
service, not a production data layer: swap the `Store` struct for the
ORM (`orm_lib`) when you need persistence.
