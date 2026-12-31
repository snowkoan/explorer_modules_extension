#pragma once

#include <string>

// Authenticode signatures of module files.
namespace Signature {
enum class Status {
    Signed,
    NotSigned,
    // Signed, but the file changed since, or the certificate isn't trusted.
    Invalid,
};

struct Result {
    Status status;
    // Who signed the file, from the signing certificate.
    std::wstring signer;
};

// Checks the file's own signature, and for files without one, the security catalogs that Windows files are usually
// signed through. Slow: hashes the whole file. Revocation isn't checked, so this never goes to the network.
Result Check(const std::wstring& path);
} // namespace Signature
