#include "linvx/win32.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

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

// --- DER / PKCS#7 / X.509 parsing --------------------------------------------

struct DerView {
    const unsigned char* data = nullptr;
    std::size_t size = 0;
};

struct DerTlv {
    unsigned char tag = 0;
    DerView value;
    DerView raw;
};

class DerReader {
  public:
    explicit DerReader(DerView view)
        : current_(view.data), end_(view.data != nullptr ? view.data + view.size : nullptr) {}

    [[nodiscard]] bool empty() const { return current_ == end_; }

    bool read(DerTlv& out) {
        if (current_ == nullptr || end_ == nullptr || current_ >= end_) {
            return false;
        }
        const unsigned char* const start = current_;
        const unsigned char tag = *current_++;
        if (current_ >= end_) {
            return false;
        }
        const unsigned char lenByte = *current_++;
        std::size_t length = 0;
        if ((lenByte & 0x80u) == 0) {
            length = lenByte;
        } else {
            const std::size_t count = lenByte & 0x7fu;
            if (count == 0 || count > sizeof(std::size_t) ||
                static_cast<std::size_t>(end_ - current_) < count) {
                return false;
            }
            for (std::size_t i = 0; i < count; ++i) {
                if (length > (std::numeric_limits<std::size_t>::max() >> 8)) {
                    return false;
                }
                length = (length << 8) | *current_++;
            }
        }
        if (length > static_cast<std::size_t>(end_ - current_)) {
            return false;
        }
        out.tag = tag;
        out.value = {current_, length};
        out.raw = {start, static_cast<std::size_t>(current_ - start) + length};
        current_ += length;
        return true;
    }

  private:
    const unsigned char* current_ = nullptr;
    const unsigned char* end_ = nullptr;
};

bool oidEquals(DerView oid, std::initializer_list<unsigned char> expected) {
    if (oid.size != expected.size()) {
        return false;
    }
    std::size_t index = 0;
    for (const unsigned char byte : expected) {
        if (oid.data[index++] != byte) {
            return false;
        }
    }
    return true;
}

void appendUtf8(std::string& out, std::uint32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    } else {
        out.push_back(static_cast<char>(0xf0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
    }
}

std::string decodeDerString(unsigned char tag, DerView value) {
    if (tag == 0x1e) { // BMPString (UTF-16BE)
        std::string out;
        for (std::size_t i = 0; i + 1 < value.size; i += 2) {
            std::uint32_t unit = (static_cast<std::uint32_t>(value.data[i]) << 8) |
                                 value.data[i + 1];
            if (unit >= 0xd800 && unit <= 0xdbff && i + 3 < value.size) {
                const std::uint32_t low =
                    (static_cast<std::uint32_t>(value.data[i + 2]) << 8) |
                    value.data[i + 3];
                if (low >= 0xdc00 && low <= 0xdfff) {
                    unit = 0x10000 + ((unit - 0xd800) << 10) + (low - 0xdc00);
                    i += 2;
                }
            }
            appendUtf8(out, unit);
        }
        return out;
    }
    if (tag == 0x1c) { // UniversalString (UTF-32BE)
        std::string out;
        for (std::size_t i = 0; i + 3 < value.size; i += 4) {
            const std::uint32_t cp = (static_cast<std::uint32_t>(value.data[i]) << 24) |
                                     (static_cast<std::uint32_t>(value.data[i + 1]) << 16) |
                                     (static_cast<std::uint32_t>(value.data[i + 2]) << 8) |
                                     value.data[i + 3];
            appendUtf8(out, cp);
        }
        return out;
    }
    if (value.data == nullptr || value.size == 0) {
        return {};
    }
    return std::string(reinterpret_cast<const char*>(value.data), value.size);
}

bool extractCommonName(DerView nameContent, std::string& out) {
    DerReader name{nameContent};
    DerTlv rdnSet;
    while (name.read(rdnSet)) {
        if (rdnSet.tag != 0x31) {
            continue;
        }
        DerReader rdns{rdnSet.value};
        DerTlv atvTlv;
        while (rdns.read(atvTlv)) {
            if (atvTlv.tag != 0x30) {
                continue;
            }
            DerReader atv{atvTlv.value};
            DerTlv oidTlv;
            DerTlv valueTlv;
            if (!atv.read(oidTlv) || oidTlv.tag != 0x06 || !atv.read(valueTlv)) {
                continue;
            }
            if (oidEquals(oidTlv.value, {0x55, 0x04, 0x03})) { // 2.5.4.3 commonName
                out = decodeDerString(valueTlv.tag, valueTlv.value);
                return !out.empty();
            }
        }
    }
    return false;
}

std::vector<unsigned char> normalizeInteger(DerView value) {
    std::size_t start = 0;
    while (start + 1 < value.size && value.data[start] == 0) {
        ++start;
    }
    return {value.data + start, value.data + value.size};
}

struct ParsedCert {
    bool parsed = false;
    std::vector<unsigned char> serialKey; // trimmed big-endian DER integer
    std::vector<unsigned char> serialLe;  // CryptoAPI SerialNumber blob
    std::vector<unsigned char> issuerDer;
    std::vector<unsigned char> subjectDer;
    std::string issuer;
    std::string subject;
};

bool parseCertificate(DerView certificateContent, ParsedCert& out) {
    DerReader certReader{certificateContent};
    DerTlv tbsTlv;
    if (!certReader.read(tbsTlv) || tbsTlv.tag != 0x30) {
        return false;
    }
    DerReader tbs{tbsTlv.value};
    DerTlv first;
    if (!tbs.read(first)) {
        return false;
    }
    DerTlv serialTlv;
    if (first.tag == 0xa0) { // explicit version
        if (!tbs.read(serialTlv)) {
            return false;
        }
    } else {
        serialTlv = first;
    }
    if (serialTlv.tag != 0x02 || serialTlv.value.size == 0) {
        return false;
    }
    DerTlv signatureAlgorithm;
    DerTlv issuerTlv;
    DerTlv validityTlv;
    DerTlv subjectTlv;
    if (!tbs.read(signatureAlgorithm) || signatureAlgorithm.tag != 0x30) {
        return false;
    }
    if (!tbs.read(issuerTlv) || issuerTlv.tag != 0x30) {
        return false;
    }
    if (!tbs.read(validityTlv) || validityTlv.tag != 0x30) {
        return false;
    }
    if (!tbs.read(subjectTlv) || subjectTlv.tag != 0x30) {
        return false;
    }

    out.serialKey = normalizeInteger(serialTlv.value);
    out.serialLe.assign(out.serialKey.rbegin(), out.serialKey.rend());
    out.issuerDer.assign(issuerTlv.raw.data, issuerTlv.raw.data + issuerTlv.raw.size);
    out.subjectDer.assign(subjectTlv.raw.data, subjectTlv.raw.data + subjectTlv.raw.size);
    out.issuer.clear();
    out.subject.clear();
    (void)extractCommonName(issuerTlv.value, out.issuer);
    (void)extractCommonName(subjectTlv.value, out.subject);
    return !out.serialLe.empty();
}

bool parsePkcs7(DerView der, ParsedCert& out) {
    DerReader top{der};
    DerTlv contentInfoTlv;
    if (!top.read(contentInfoTlv) || contentInfoTlv.tag != 0x30) {
        return false;
    }
    DerReader contentInfo{contentInfoTlv.value};
    DerTlv oidTlv;
    DerTlv signedDataContext;
    if (!contentInfo.read(oidTlv) || oidTlv.tag != 0x06 ||
        !oidEquals(oidTlv.value, {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07, 0x02}) ||
        !contentInfo.read(signedDataContext) || signedDataContext.tag != 0xa0) {
        return false;
    }
    DerReader signedContext{signedDataContext.value};
    DerTlv signedDataTlv;
    if (!signedContext.read(signedDataTlv) || signedDataTlv.tag != 0x30) {
        return false;
    }
    DerReader signedData{signedDataTlv.value};
    DerTlv versionTlv;
    DerTlv digestAlgsTlv;
    DerTlv encapTlv;
    if (!signedData.read(versionTlv) || versionTlv.tag != 0x02 ||
        !signedData.read(digestAlgsTlv) || digestAlgsTlv.tag != 0x31 ||
        !signedData.read(encapTlv) || encapTlv.tag != 0x30) {
        return false;
    }
    std::optional<DerView> certificates;
    std::optional<DerView> signerInfos;
    DerTlv field;
    while (signedData.read(field)) {
        if (field.tag == 0xa0) {
            certificates = field.value;
        } else if (field.tag == 0xa1) {
            continue; // CRLs
        } else if (field.tag == 0x31) {
            signerInfos = field.value;
            break;
        } else {
            return false;
        }
    }
    if (!certificates || !signerInfos) {
        return false;
    }

    std::vector<ParsedCert> certs;
    DerReader certSet{*certificates};
    while (!certSet.empty()) {
        DerTlv certTlv;
        if (!certSet.read(certTlv) || certTlv.tag != 0x30) {
            return false;
        }
        ParsedCert cert;
        if (!parseCertificate(certTlv.value, cert)) {
            return false;
        }
        certs.push_back(std::move(cert));
    }

    DerReader signerSet{*signerInfos};
    DerTlv signerInfoTlv;
    if (!signerSet.read(signerInfoTlv) || signerInfoTlv.tag != 0x30) {
        return false;
    }
    DerReader signerInfo{signerInfoTlv.value};
    DerTlv signerVersion;
    DerTlv sidTlv;
    if (!signerInfo.read(signerVersion) || signerVersion.tag != 0x02 ||
        !signerInfo.read(sidTlv)) {
        return false;
    }
    std::vector<unsigned char> signerSerialKey;
    std::vector<unsigned char> signerIssuerDer;
    if (sidTlv.tag == 0x30) { // IssuerAndSerialNumber
        DerReader sid{sidTlv.value};
        DerTlv issuerTlv;
        DerTlv serialTlv;
        if (!sid.read(issuerTlv) || issuerTlv.tag != 0x30 ||
            !sid.read(serialTlv) || serialTlv.tag != 0x02) {
            return false;
        }
        signerSerialKey = normalizeInteger(serialTlv.value);
        signerIssuerDer.assign(issuerTlv.raw.data, issuerTlv.raw.data + issuerTlv.raw.size);
    }

    const ParsedCert* chosen = nullptr;
    if (!signerSerialKey.empty()) {
        for (const auto& cert : certs) {
            if (cert.serialKey == signerSerialKey &&
                (signerIssuerDer.empty() || cert.issuerDer == signerIssuerDer)) {
                chosen = &cert;
                break;
            }
        }
        if (chosen == nullptr) {
            for (const auto& cert : certs) {
                if (cert.serialKey == signerSerialKey) {
                    chosen = &cert;
                    break;
                }
            }
        }
    }
    if (chosen == nullptr) {
        // SubjectKeyIdentifier-style sid or unusual encoding: choose the leaf
        // certificate that is not the issuer of another certificate in the set.
        for (std::size_t i = 0; i < certs.size(); ++i) {
            bool issuesAnother = false;
            for (std::size_t j = 0; j < certs.size(); ++j) {
                if (i != j && certs[i].subjectDer == certs[j].issuerDer) {
                    issuesAnother = true;
                    break;
                }
            }
            if (!issuesAnother) {
                chosen = &certs[i];
                break;
            }
        }
    }
    if (chosen == nullptr && !certs.empty()) {
        chosen = &certs[0];
    }
    if (chosen == nullptr || chosen->issuer.empty() || chosen->subject.empty()) {
        return false;
    }
    out = *chosen;
    out.parsed = true;
    return true;
}

bool parsePkcs7Bytes(const unsigned char* data, std::size_t size, ParsedCert& out) {
    if (data == nullptr || size < 2) {
        return false;
    }
    return parsePkcs7(DerView{data, size}, out);
}

std::uint16_t readLe16(const unsigned char* p) {
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t readLe32(const unsigned char* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

bool readFileAt(std::ifstream& file, std::uint64_t offset, void* dst, std::size_t size) {
    if (offset > static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max())) {
        return false;
    }
    file.clear();
    file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!file) {
        return false;
    }
    file.read(static_cast<char*>(dst), static_cast<std::streamsize>(size));
    return static_cast<std::size_t>(file.gcount()) == size;
}

bool extractPkcs7FromSecurityDirectory(const std::vector<unsigned char>& directory,
                                       std::vector<unsigned char>& out) {
    std::size_t pos = 0;
    while (pos + 8 <= directory.size()) {
        const std::uint32_t length = readLe32(directory.data() + pos);
        const std::uint16_t type = readLe16(directory.data() + pos + 6);
        if (length < 8 || length > directory.size() - pos) {
            break;
        }
        if (type == 0x0002) { // WIN_CERT_TYPE_PKCS_SIGNED_DATA
            out.assign(directory.begin() + static_cast<std::ptrdiff_t>(pos + 8),
                       directory.begin() + static_cast<std::ptrdiff_t>(pos + length));
            return !out.empty();
        }
        const std::size_t step = (static_cast<std::size_t>(length) + 7u) & ~std::size_t{7u};
        if (step < 8 || step > directory.size() - pos) {
            break;
        }
        pos += step;
    }
    return false;
}

bool extractPkcs7FromFile(const std::string& path, std::vector<unsigned char>& out) {
    if (path.empty()) {
        return false;
    }
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) {
        return false;
    }
    const std::streamoff end = file.tellg();
    if (end <= 0) {
        return false;
    }
    const std::uint64_t fileSize = static_cast<std::uint64_t>(end);

    unsigned char dosHeader[0x40]{};
    if (readFileAt(file, 0, dosHeader, sizeof(dosHeader)) &&
        dosHeader[0] == 'M' && dosHeader[1] == 'Z') {
        const std::uint32_t peOffset = readLe32(dosHeader + 0x3c);
        unsigned char peSignature[4]{};
        if (readFileAt(file, peOffset, peSignature, sizeof(peSignature)) &&
            peSignature[0] == 'P' && peSignature[1] == 'E' &&
            peSignature[2] == 0 && peSignature[3] == 0) {
            const std::uint64_t coffOffset = static_cast<std::uint64_t>(peOffset) + 4;
            unsigned char coffHeader[20]{};
            if (readFileAt(file, coffOffset, coffHeader, sizeof(coffHeader))) {
                const std::uint16_t optionalSize = readLe16(coffHeader + 16);
                const std::uint64_t optionalOffset = coffOffset + 20;
                unsigned char magicBytes[2]{};
                if (optionalSize >= 2 &&
                    readFileAt(file, optionalOffset, magicBytes, sizeof(magicBytes))) {
                    const std::uint16_t magic = readLe16(magicBytes);
                    std::uint64_t dataDirectoryOffset = 0;
                    std::uint64_t directoryCountOffset = 0;
                    if (magic == 0x10b) { // PE32
                        dataDirectoryOffset = optionalOffset + 96;
                        directoryCountOffset = optionalOffset + 92;
                    } else if (magic == 0x20b) { // PE32+
                        dataDirectoryOffset = optionalOffset + 112;
                        directoryCountOffset = optionalOffset + 108;
                    }
                    if (dataDirectoryOffset != 0) {
                        unsigned char countBytes[4]{};
                        if (readFileAt(file, directoryCountOffset, countBytes, sizeof(countBytes)) &&
                            readLe32(countBytes) > 4) {
                            unsigned char securityEntry[8]{};
                            if (readFileAt(file, dataDirectoryOffset + 4 * 8, securityEntry,
                                           sizeof(securityEntry))) {
                                const std::uint32_t certOffset = readLe32(securityEntry);
                                const std::uint32_t certSize = readLe32(securityEntry + 4);
                                if (certOffset != 0 && certSize >= 8 &&
                                    static_cast<std::uint64_t>(certOffset) + certSize <= fileSize) {
                                    std::vector<unsigned char> directory(certSize);
                                    if (readFileAt(file, certOffset, directory.data(), certSize) &&
                                        extractPkcs7FromSecurityDirectory(directory, out)) {
                                        return true;
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Raw PKCS#7 file (.cat, exported signature blob, ...).
    constexpr std::uint64_t kMaxRawPkcs7 = 16ull * 1024 * 1024;
    if (fileSize > kMaxRawPkcs7) {
        return false;
    }
    std::vector<unsigned char> raw(static_cast<std::size_t>(fileSize));
    if (!readFileAt(file, 0, raw.data(), raw.size()) || raw.size() < 2 ||
        raw[0] != 0x30) {
        return false;
    }
    out = std::move(raw);
    return true;
}

std::string widePathToUtf8(const std::uint16_t* text) {
    std::string out;
    if (text == nullptr) {
        return out;
    }
    for (std::size_t i = 0;; ++i) {
        std::uint32_t unit = text[i];
        if (unit == 0) {
            break;
        }
        if (unit >= 0xd800 && unit <= 0xdbff) {
            const std::uint32_t low = text[i + 1];
            if (low >= 0xdc00 && low <= 0xdfff) {
                unit = 0x10000 + ((unit - 0xd800) << 10) + (low - 0xdc00);
                ++i;
            }
        }
        appendUtf8(out, unit);
    }
    return out;
}

std::string queryObjectFilePath(const void* pvObject) {
    if (pvObject == nullptr) {
        return {};
    }
    const auto* bytes = static_cast<const unsigned char*>(pvObject);
    const bool looksWide = bytes[0] != 0 && bytes[1] == 0;
    const std::string winPath =
        looksWide ? widePathToUtf8(static_cast<const std::uint16_t*>(pvObject))
                  : std::string(static_cast<const char*>(pvObject));
    if (winPath.empty()) {
        return {};
    }
    return hostPathForWindows(winPath);
}

bool parseBlobObject(const void* pvObject, ParsedCert& out) {
    if (pvObject == nullptr) {
        return false;
    }
    const auto* bytes = static_cast<const unsigned char*>(pvObject);
    DWORD dataSize = 0;
    std::uintptr_t dataAddress = 0;
    std::memcpy(&dataSize, bytes, sizeof(dataSize));
    std::memcpy(&dataAddress, bytes + sizeof(dataSize), sizeof(dataAddress));
    if (dataSize == 0 || dataAddress == 0) {
        return false;
    }
    const auto* data = reinterpret_cast<const unsigned char*>(dataAddress);
    return parsePkcs7Bytes(data, dataSize, out);
}

std::string hexBytes(const std::vector<unsigned char>& bytes) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const unsigned char byte : bytes) {
        out.push_back(kDigits[byte >> 4]);
        out.push_back(kDigits[byte & 0x0f]);
    }
    return out;
}

// --- DPAPI and CryptQueryObject state ----------------------------------------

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

struct QueryResult {
    ParsedCert cert;
};

struct FakeMsg {
    std::uint32_t magic = 0x4d534746; // "MSGf"
    std::shared_ptr<const QueryResult> result;
};

std::mutex g_tokenMu;
std::unordered_set<FakeMsg*> g_liveTokens;

FakeMsg* makeToken(std::shared_ptr<const QueryResult> result) {
    auto* token = new FakeMsg();
    token->result = std::move(result);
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

std::shared_ptr<const QueryResult> tokenResult(void* handle) {
    if (handle == nullptr) {
        return {};
    }
    auto* token = static_cast<FakeMsg*>(handle);
    std::lock_guard lock(g_tokenMu);
    if (!g_liveTokens.contains(token)) {
        return {};
    }
    return token->result;
}

// Full 11-parameter Win32 signature (see Wine's crypt32.spec:
// CryptQueryObject(long ptr long long long ptr ptr ptr ptr ptr ptr)).
extern "C" BOOL WINAPI CryptQueryObject(DWORD objectType, const void* object, DWORD, DWORD, DWORD,
                                        DWORD* encodingType, DWORD* contentType, DWORD* formatType,
                                        void** certStore, void** message, const void** context) {
    std::shared_ptr<QueryResult> result = std::make_shared<QueryResult>();
    bool parsed = false;
    if (objectType == 1) { // CERT_QUERY_OBJECT_FILE
        const std::string path = queryObjectFilePath(object);
        std::vector<unsigned char> pkcs7;
        if (!path.empty() && extractPkcs7FromFile(path, pkcs7)) {
            parsed = parsePkcs7Bytes(pkcs7.data(), pkcs7.size(), result->cert);
        }
    } else if (objectType == 2) { // CERT_QUERY_OBJECT_BLOB
        parsed = parseBlobObject(object, result->cert);
    }
    if (!parsed) {
        if (traceEnabled()) {
            std::fprintf(stderr, "linvx: CryptQueryObject failed to parse objectType=%u\n",
                         static_cast<unsigned int>(objectType));
        }
        return kFalse;
    }
    if (traceEnabled()) {
        std::fprintf(stderr,
                     "linvx: CryptQueryObject parsed serial=%s issuer=%s subject=%s\n",
                     hexBytes(result->cert.serialLe).c_str(), result->cert.issuer.c_str(),
                     result->cert.subject.c_str());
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
        *certStore = makeToken(result);
    }
    if (message != nullptr) {
        *message = makeToken(result);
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
    struct SignerInfoView {
        std::uint32_t version = 0;
        std::uint32_t issuerSize = 0;
        unsigned char* issuerData = nullptr;
        std::uint32_t serialSize = 0;
        unsigned char* serialData = nullptr;
    };
    const std::shared_ptr<const QueryResult> result = tokenResult(message);
    if (!result || !result->cert.parsed) {
        *dataSize = 0;
        return kFalse;
    }
    SignerInfoView view;
    view.issuerSize = static_cast<std::uint32_t>(result->cert.issuerDer.size());
    view.issuerData = const_cast<unsigned char*>(result->cert.issuerDer.data());
    view.serialSize = static_cast<std::uint32_t>(result->cert.serialLe.size());
    view.serialData = const_cast<unsigned char*>(result->cert.serialLe.data());
    if (data == nullptr) {
        *dataSize = sizeof(SignerInfoView);
        return kTrue;
    }
    const DWORD copy = *dataSize < sizeof(SignerInfoView) ? *dataSize
                                                          : static_cast<DWORD>(sizeof(SignerInfoView));
    std::memcpy(data, &view, copy);
    *dataSize = static_cast<DWORD>(sizeof(SignerInfoView));
    return kTrue;
}

extern "C" BOOL WINAPI CryptMsgClose(void* message) {
    return releaseToken(message) ? kTrue : kFalse;
}

// Certificate context returned by CertFindCertificateInStore. The first
// fields match the CERT_CONTEXT prefix used by the title; the rest is private.
struct FakeCertInfo {
    std::uint32_t unknown0 = 0; // +0
    std::uint32_t cbData = 0;   // +4
    const unsigned char* pbData = nullptr; // +8
};
constexpr std::uint32_t kCertContextMagic = 0x43455254u; // "CERT"

struct FakeCertContext {
    std::uint32_t words[3] = {0, 0, 0}; // +0..+8
    FakeCertInfo* info = nullptr;       // +0xc
    void* store = nullptr;              // +0x10
    std::uint32_t magic = kCertContextMagic; // +0x14
    FakeCertInfo infoStorage{};
    std::vector<unsigned char> serial;
    std::string issuer;
    std::string subject;

    explicit FakeCertContext(const ParsedCert& cert)
        : serial(cert.serialLe), issuer(cert.issuer), subject(cert.subject) {
        infoStorage.unknown0 = 0;
        infoStorage.cbData = static_cast<std::uint32_t>(serial.size());
        infoStorage.pbData = serial.data();
        info = &infoStorage;
    }
};

std::mutex g_certContextMu;
std::unordered_set<FakeCertContext*> g_liveCertContexts;

FakeCertContext* makeCertContext(const ParsedCert& cert) {
    auto* context = new FakeCertContext(cert);
    std::lock_guard lock(g_certContextMu);
    g_liveCertContexts.insert(context);
    return context;
}

extern "C" void* WINAPI CertFindCertificateInStore(void* store, DWORD, DWORD, DWORD, const void*,
                                                   const void*) {
    std::shared_ptr<const QueryResult> result = tokenResult(store);
    if (!result || !result->cert.parsed) {
        return nullptr;
    }
    return makeCertContext(result->cert);
}

extern "C" DWORD WINAPI CertGetNameStringA(const void* certContext, DWORD, DWORD flags, void*,
                                           char* name, DWORD cch) {
    const auto* context = static_cast<const FakeCertContext*>(certContext);
    if (context == nullptr || context->magic != kCertContextMagic ||
        context->info != &context->infoStorage) {
        return 0;
    }
    const char* const source = (flags & 0x1) != 0 // CERT_NAME_ISSUER_FLAG
                                   ? context->issuer.c_str()
                                   : context->subject.c_str();
    const DWORD needed = static_cast<DWORD>(std::strlen(source)) + 1;
    if (name == nullptr || cch == 0) {
        return needed;
    }
    const DWORD copy = cch - 1 < needed - 1 ? cch - 1 : needed - 1;
    std::memcpy(name, source, copy);
    name[copy] = '\0';
    return needed;
}

extern "C" BOOL WINAPI CertFreeCertificateContext(const void* certContext) {
    auto* context = const_cast<FakeCertContext*>(
        static_cast<const FakeCertContext*>(certContext));
    if (context != nullptr) {
        std::lock_guard lock(g_certContextMu);
        if (g_liveCertContexts.erase(context) > 0) {
            delete context;
        }
    }
    return kTrue;
}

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
