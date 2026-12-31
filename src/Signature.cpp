#include "Signature.h"

#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#include <mscat.h>
#include <softpub.h>
#include <strsafe.h>
#include <wintrust.h>
#include <wil/resource.h>
#include <initializer_list>
#include <vector>

namespace Signature {
namespace {
std::wstring SignerOf(HANDLE stateData) {
    CRYPT_PROVIDER_DATA* provider = WTHelperProvDataFromStateData(stateData);
    CRYPT_PROVIDER_SGNR* signer = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
    if (!signer || signer->csCertChain == 0 || !signer->pasCertChain || !signer->pasCertChain[0].pCert) {
        return {};
    }
    const PCCERT_CONTEXT certificate = signer->pasCertChain[0].pCert;
    // The length includes the terminating NUL.
    const DWORD length = CertGetNameStringW(certificate, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, nullptr, 0);
    std::wstring name(length, L'\0');
    CertGetNameStringW(certificate, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, name.data(), length);
    name.resize(length > 0 ? length - 1 : 0);
    return name;
}

// Checks an Authenticode signature, of a file or of a catalog entry, and reads its signer.
Result Verify(WINTRUST_DATA& data) {
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    // Never ask the user anything.
    const HWND noUser = static_cast<HWND>(INVALID_HANDLE_VALUE);
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwProvFlags = WTD_REVOCATION_CHECK_NONE | WTD_CACHE_ONLY_URL_RETRIEVAL;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    const LONG status = WinVerifyTrust(noUser, &action, &data);

    Result result = { status == TRUST_E_NOSIGNATURE ? Status::NotSigned : Status::Invalid };
    if (status == ERROR_SUCCESS) {
        result = { Status::Signed, SignerOf(data.hWVTStateData) };
    }
    // WTD_STATEACTION_VERIFY kept the signer's data for SignerOf; this frees it.
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(noUser, &action, &data);
    return result;
}

Result CheckEmbedded(const std::wstring& path) {
    WINTRUST_FILE_INFO file = { sizeof(file) };
    file.pcwszFilePath = path.c_str();
    WINTRUST_DATA data = {};
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &file;
    return Verify(data);
}

std::wstring ToHex(const std::vector<BYTE>& bytes) {
    std::wstring text(bytes.size() * 2 + 1, L'\0');
    for (size_t i = 0; i < bytes.size(); ++i) {
        StringCchPrintfW(&text[i * 2], 3, L"%02X", bytes[i]);
    }
    text.pop_back();
    return text;
}

// A catalog is a signed list of file hashes. Windows signs most of its files this way rather than one by one.
Result CheckCatalogs(const std::wstring& path) {
    wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, 0, nullptr));
    if (!file) {
        return { Status::NotSigned };
    }
    // Catalogs list SHA-256 hashes, or SHA-1 hashes in older ones.
    for (const wchar_t* algorithm : { BCRYPT_SHA256_ALGORITHM, BCRYPT_SHA1_ALGORITHM }) {
        HCATADMIN admin = nullptr;
        if (!CryptCATAdminAcquireContext2(&admin, nullptr, algorithm, nullptr, 0)) {
            continue;
        }
        auto releaseAdmin = wil::scope_exit([&] { CryptCATAdminReleaseContext(admin, 0); });
        DWORD hashSize = 0;
        CryptCATAdminCalcHashFromFileHandle2(admin, file.get(), &hashSize, nullptr, 0);
        std::vector<BYTE> hash(hashSize);
        if (hash.empty() || !CryptCATAdminCalcHashFromFileHandle2(admin, file.get(), &hashSize, hash.data(), 0)) {
            continue;
        }
        HCATINFO catalog = CryptCATAdminEnumCatalogFromHash(admin, hash.data(), hashSize, 0, nullptr);
        if (!catalog) {
            continue;
        }
        auto releaseCatalog = wil::scope_exit([&] { CryptCATAdminReleaseCatalogContext(admin, catalog, 0); });
        CATALOG_INFO catalogInfo = { sizeof(catalogInfo) };
        if (!CryptCATCatalogInfoFromContext(catalog, &catalogInfo, 0)) {
            continue;
        }
        // A catalog names its entries by the hash, in hex.
        const std::wstring memberTag = ToHex(hash);
        WINTRUST_CATALOG_INFO member = { sizeof(member) };
        member.pcwszCatalogFilePath = catalogInfo.wszCatalogFile;
        member.pcwszMemberFilePath = path.c_str();
        member.pcwszMemberTag = memberTag.c_str();
        member.hMemberFile = file.get();
        member.pbCalculatedFileHash = hash.data();
        member.cbCalculatedFileHash = hashSize;
        member.hCatAdmin = admin;
        WINTRUST_DATA data = {};
        data.dwUnionChoice = WTD_CHOICE_CATALOG;
        data.pCatalog = &member;
        return Verify(data);
    }
    return { Status::NotSigned };
}
} // namespace

Result Check(const std::wstring& path) {
    Result result = CheckEmbedded(path);
    return result.status == Status::NotSigned ? CheckCatalogs(path) : result;
}
} // namespace Signature
