# ci_bench_summary.awk — render drogon_bench FULL-run output as a
# Markdown table for $GITHUB_STEP_SUMMARY.
#
# Input: the FULL-benchmark job's captured log. Each workload is
# preceded by an "=== <name> ===" marker line (echoed by the job
# script) followed by drogon_bench's key=value statistics lines:
#   http.client.requests_per_second / .latency_us.p50 / .p99 / .errors
#   websocket.client.*               (same keys)
#   ultrantor_client.*               (same keys as http.client)
#   db.sqlite.insert_sync.per_second / select_by_id / tx_batch1000 / errors
#   redis.set.per_second / redis.get.per_second / errors
#
# Usage: awk -f benchmarks/ci_bench_summary.awk bench_full.log

function val(w, k) { return data[w SUBSEP k] }

function orNA(x) { return (x == "") ? "n/a" : x }

function row(name, throughput, p50, p99, errs) {
    printf "| %s | %s | %s | %s | %s |\n", name, throughput, p50, p99, errs
}

BEGIN {
    print "| Workload | Throughput | p50 | p99 | Errors |"
    print "|---|---|---|---|---|"
}

# Workload marker lines ("=== name ==="); the name itself may contain
# '=' (e.g. "concurrency=50"), so match the marker before parsing keys.
/^=== / {
    wl = $0
    sub(/^=== /, "", wl)
    sub(/ ===$/, "", wl)
    next
}

{
    idx = index($0, "=")
    if (idx < 2 || wl == "")
        next
    k = substr($0, 1, idx - 1)
    v = substr($0, idx + 1)
    data[wl SUBSEP k] = v
    if (!(wl in seen)) {
        seen[wl] = 1
        order[++n] = wl
    }
}

END {
    for (i = 1; i <= n; i++) {
        w = order[i]
        # Only workload markers produce rows; skip trailing sections
        # (e.g. "server process memory/cpu after load").
        if (w !~ /^(HTTP|WebSocket|SQLite|Redis|ultrantor)/)
            continue
        if (w ~ /^SQLite/) {
            # Run-level error signal (drogon_bench db.sqlite.errors);
            # "n/a" for logs produced before the key existed.
            db_errs = orNA(val(w, "db.sqlite.errors"))
            row(w " insert-sync",
                orNA(val(w, "db.sqlite.insert_sync.per_second")) " ops/s",
                "-", "-", db_errs)
            row(w " select by id",
                orNA(val(w, "db.sqlite.select_by_id.per_second")) " ops/s",
                "-", "-", db_errs)
            tx = orNA(val(w, "db.sqlite.insert_tx_batch1000.per_second")) " ops/s"
            row(w " tx-batch (1000)", tx, "-", "-", db_errs)
        } else if (w ~ /^Redis/) {
            redis_errs = orNA(val(w, "redis.errors"))
            row(w " SET (sync)",
                orNA(val(w, "redis.set.per_second")) " ops/s", "-", "-", redis_errs)
            row(w " GET (sync)",
                orNA(val(w, "redis.get.per_second")) " ops/s", "-", "-", redis_errs)
        } else if (w ~ /^ultrantor/) {
            # Server-side markers emit no key=value lines; only client
            # workloads produce rows.
            if (val(w, "ultrantor_client.requests_per_second") != "")
                row(w,
                    orNA(val(w, "ultrantor_client.requests_per_second")) " rps",
                    orNA(val(w, "ultrantor_client.latency_us.p50")) " us",
                    orNA(val(w, "ultrantor_client.latency_us.p99")) " us",
                    orNA(val(w, "ultrantor_client.errors")))
        } else {
            pre = (val(w, "http.client.requests_per_second") != "") \
                      ? "http.client" : "websocket.client"
            row(w,
                orNA(val(w, pre ".requests_per_second")) " rps",
                orNA(val(w, pre ".latency_us.p50")) " us",
                orNA(val(w, pre ".latency_us.p99")) " us",
                orNA(val(w, pre ".errors")))
        }
    }
}
