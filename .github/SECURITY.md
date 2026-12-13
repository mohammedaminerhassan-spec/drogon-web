# Security Policy

**drogon-web** is engineered by **Ghassan & the Ghassan AI Team** for high-stakes, security-critical workloads including financial systems, enterprise APIs, and large-scale media/AI infrastructure.

## Security Architecture Highlights

- **Memory & Compiler Hardening:** Supports `DROGON_HARDENED_BUILD` (`-fstack-protector-strong`, `-D_FORTIFY_SOURCE=3`, `-fPIE`, `RELRO`, `BIND_NOW`) as well as ASan, UBSan, and TSan sanitizer profiles.
- **HTTP & Parser Hardening:** Strict rejection of HTTP request smuggling (`Content-Length` + `Transfer-Encoding` ambiguity, duplicate headers, bare-LF, malformed chunk sizes), configurable URI/header/body caps, JSON nesting/element limits, and canonical path-traversal + NUL-byte rejection.
- **SSRF Protection:** Built-in `SsrfGuard` in `HttpClient` and `S3Client` with post-DNS, pre-connect IP validation (anti-DNS-rebinding).
- **Modern Cryptography & Auth:** Native OpenSSL 3 EVP JWT (`EdDSA`, `ES256`, `RS256`, `HS256` with `alg:none` and `crit` rejection), `Argon2id` password hashing, `BLAKE3` / `BLAKE2b`, `mTLS` certificate pinning, `Oidc`, `CsrfFilter`, `RbacFilter`, and `IdempotencyFilter`.

## Supported Versions

Only the latest `main` branch and current release tags receive active security updates.

## Reporting a Vulnerability

**Please do NOT open a public GitHub issue for security vulnerabilities.**

If you discover a security vulnerability (memory safety issue, parser bypass, authentication flaw, SSRF bypass, or cryptographic weakness):

1. Use **GitHub Private Vulnerability Reporting** (Security tab -> *Report a vulnerability*) or contact the maintainers directly.
2. Include:
   - Affected component/file and version/commit.
   - Step-by-step reproduction or minimal proof-of-concept.
   - Impact assessment (RCE, DoS, auth bypass, information disclosure).
3. We aim to acknowledge reports within **48 hours** and provide a coordinated fix and advisory as quickly as possible.
