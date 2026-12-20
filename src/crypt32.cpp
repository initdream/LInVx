#include "linvx/win32.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace linvx::win32 {
namespace {

#define WINAPI __attribute__((stdcall))

using BOOL = int;
using DWORD = std::uint32_t;
constexpr BOOL kTrue = 1;
constexpr BOOL kFalse = 0;

bool traceEnabled() {
    static const bool enabled = std::getenv("LINVX_TRACE") != nullptr;
    return enabled;
}

struct DataBlob {
    DWORD cbData = 0;
    unsigned char* pbData = nullptr;
};

// DPAPI as identity transform: Protect/Unprotect round-trips within the
// process, which is all title code can observe here.
BOOL copyBlob(const DataBlob* in, DataBlob* out) {
    if (in == nullptr || out == nullptr) {
        return kFalse;
    }
    unsigned char* copy = nullptr;
    if (in->cbData > 0) {
        copy = static_cast<unsigned char*>(trackTitleAlloc(std::malloc(in->cbData)));
        if (copy == nullptr) {
            return kFalse;
        }
        if (in->pbData != nullptr) {
            std::memcpy(copy, in->pbData, in->cbData);
        } else {
            std::memset(copy, 0, in->cbData);
        }
    }
    out->cbData = in->cbData;
    out->pbData = copy;
    return kTrue;
}

extern "C" BOOL WINAPI CryptProtectData(const DataBlob* input, const char*, const DataBlob*,
                                        void*, void*, DWORD, DataBlob* output) {
    return copyBlob(input, output);
}

extern "C" BOOL WINAPI CryptUnprotectData(const DataBlob* input, char**, const DataBlob*,
                                          void*, void*, DWORD, DataBlob* output) {
    return copyBlob(input, output);
}

// Message/store token pairing for CryptQueryObject. Signer-info queries return
// a zeroed CMSG_SIGNER_INFO-shaped blob.
struct FakeMsg {
    std::uint32_t magic = 0x4d534746; // "MSGf"
};

std::mutex g_tokenMu;
std::unordered_set<FakeMsg*> g_liveTokens;

FakeMsg* makeToken() {
    auto* token = new FakeMsg();
    std::lock_guard lock(g_tokenMu);
    g_liveTokens.insert(token);
    return token;
}

bool releaseToken(void* candidate) {
    auto* token = static_cast<FakeMsg*>(candidate);
    std::lock_guard lock(g_tokenMu);
    if (!g_liveTokens.contains(token)) {
        return false;
    }
    g_liveTokens.erase(token);
    delete token;
    return true;
}

// Full 11-parameter Win32 signature (see Wine's crypt32.spec:
// CryptQueryObject(long ptr long long long ptr ptr ptr ptr ptr ptr)).
extern "C" BOOL WINAPI CryptQueryObject(DWORD, const void*, DWORD, DWORD, DWORD,
                                        DWORD* encodingType, DWORD* contentType, DWORD* formatType,
                                        void** certStore, void** message, const void** context) {
    if (traceEnabled()) {
        std::fprintf(stderr, "linvx: CryptQueryObject -> success\n");
    }
    if (encodingType != nullptr) {
        *encodingType = 0x00010001; // X509_ASN_ENCODING | PKCS_7_ASN_ENCODING
    }
    if (contentType != nullptr) {
        *contentType = 6; // CERT_QUERY_CONTENT_PKCS7_SIGNED_EMBED
    }
    if (formatType != nullptr) {
        *formatType = 2; // CERT_QUERY_FORMAT_BINARY
    }
    if (certStore != nullptr) {
        *certStore = makeToken();
    }
    if (message != nullptr) {
        *message = makeToken();
    }
    if (context != nullptr) {
        *context = nullptr;
    }
    return kTrue;
}

extern "C" BOOL WINAPI CryptMsgGetParam(void* message, DWORD paramType, DWORD, void* data,
                                        DWORD* dataSize) {
    if (message == nullptr || dataSize == nullptr) {
        return kFalse;
    }
    if (paramType != 6) { // CMSG_SIGNER_INFO_PARAM
        *dataSize = 0;
        return kFalse;
    }
    // Zeroed signer-info: version, Issuer{cb,pb}, SerialNumber{cb,pb},
    // pointing at a static zero byte.
    static unsigned char zeroByte = 0;
    struct SignerInfoView {
        std::uint32_t version = 0;
        std::uint32_t issuerSize = 0;
        unsigned char* issuerData = &zeroByte;
        std::uint32_t serialSize = 0;
        unsigned char* serialData = &zeroByte;
    };
    if (data == nullptr) {
        *dataSize = sizeof(SignerInfoView);
        return kTrue;
    }
    const DWORD copy = *dataSize < sizeof(SignerInfoView) ? *dataSize
                                                          : static_cast<DWORD>(sizeof(SignerInfoView));
    SignerInfoView view;
    std::memcpy(data, &view, copy);
    *dataSize = static_cast<DWORD>(sizeof(SignerInfoView));
    return kTrue;
}

extern "C" BOOL WINAPI CryptMsgClose(void* message) {
    return releaseToken(message) ? kTrue : kFalse;
}

// Certificate context returned by CertFindCertificateInStore. Its info block
// at +0xc exposes a 16-byte thumbprint at {+4: cbData, +8: pbData}, and
// CertGetNameStringA returns the issuer/subject names.
struct FakeCertInfo {
    std::uint32_t unknown0 = 0; // +0
    std::uint32_t cbData = 0x10; // +4
    const unsigned char* pbData = nullptr; // +8
};
struct FakeCert {
    std::uint32_t words[3] = {0, 0, 0}; // +0..+8
    const FakeCertInfo* info = nullptr; // +0xc
};

constexpr unsigned char kFakeCertHash[16] = {
    0xcc, 0x70, 0xe6, 0xfc, 0x6f, 0x30, 0x1f, 0x7f,
    0x6e, 0xf2, 0x8c, 0x7a, 0x0e, 0x41, 0x56, 0x0c,
};
// Issuer (CERT_NAME_ISSUER_FLAG=1) and subject (flags=0) simple names.
constexpr char kFakeCertIssuer[] = "VeriSign Class 3 Code Signing 2004 CA";
constexpr char kFakeCertSubject[] = "Take-Two Interactive Software, Inc.";

FakeCert* fakeCert() {
    static FakeCertInfo info{0, 0x10, kFakeCertHash};
    static FakeCert cert{{0, 0, 0}, &info};
    return &cert;
}

extern "C" void* WINAPI CertFindCertificateInStore(void*, DWORD, DWORD, DWORD, const void*,
                                                   const void*) {
    return fakeCert();
}

extern "C" DWORD WINAPI CertGetNameStringA(const void*, DWORD, DWORD flags, void*, char* name,
                                           DWORD cch) {
    const char* const source =
        (flags & 0x1) != 0 // CERT_NAME_ISSUER_FLAG
            ? kFakeCertIssuer
            : kFakeCertSubject;
    const DWORD needed = static_cast<DWORD>(std::strlen(source)) + 1;
    if (name == nullptr || cch == 0) {
        return needed;
    }
    const DWORD copy = cch - 1 < needed - 1 ? cch - 1 : needed - 1;
    std::memcpy(name, source, copy);
    name[copy] = '\0';
    return needed;
}

extern "C" BOOL WINAPI CertFreeCertificateContext(const void*) { return kTrue; }

extern "C" BOOL WINAPI CertCloseStore(void* store, DWORD) {
    return releaseToken(store) ? kTrue : kFalse;
}

template <typename F>
void* fnPtr(F fn) {
    return reinterpret_cast<void*>(reinterpret_cast<std::uintptr_t>(fn));
}

} // namespace

void* resolveCrypt32(const ImportFunction& function) {
    if (!function.name) {
        return nullptr;
    }
    static const std::unordered_map<std::string, void*> table = {
        {"CertCloseStore", fnPtr(&CertCloseStore)},
        {"CertFindCertificateInStore", fnPtr(&CertFindCertificateInStore)},
        {"CertFreeCertificateContext", fnPtr(&CertFreeCertificateContext)},
        {"CertGetNameStringA", fnPtr(&CertGetNameStringA)},
        {"CryptMsgClose", fnPtr(&CryptMsgClose)},
        {"CryptMsgGetParam", fnPtr(&CryptMsgGetParam)},
        {"CryptProtectData", fnPtr(&CryptProtectData)},
        {"CryptQueryObject", fnPtr(&CryptQueryObject)},
        {"CryptUnprotectData", fnPtr(&CryptUnprotectData)},
    };
    const auto it = table.find(*function.name);
    return it == table.end() ? nullptr : it->second;
}

} // namespace linvx::win32
